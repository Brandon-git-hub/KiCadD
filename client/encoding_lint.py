"""Every text read / write in KiCadD's Python names its encoding (static, no build needed).

usage: python3 -I encoding_lint.py [--root DIR]

Without encoding=, Python decodes with the locale's code page: UTF-8 on Linux and macOS, cp1252
on an English Windows (which decodes any byte, so a wrong guess passes silently) and cp950 on a
Traditional Chinese one, where kicad-cli's UTF-8 output stopped smoke.py with a
UnicodeDecodeError (2026-12-21, the zh-TW CI VM). Flags, when encoding= is missing:
  open(...) / io.open(...) in text mode, gzip.open(..., "rt"/"wt"/"at")
  Path.read_text() / Path.write_text()
  subprocess.run / Popen / check_output / check_call / call with text=True or universal_newlines=True
    (use encoding="utf-8", errors="replace": a child's output is not always valid UTF-8)
A line that really wants the locale's encoding says so with "# encoding: locale".
"""

import argparse
import ast
import os
import sys

SKIP_DIRS = {".git", ".venv", "venv", "__pycache__", "node_modules", "run", "build"}
SUBPROCESS = {"run", "Popen", "check_output", "check_call", "call"}


def kwarg(call, name):
    return next((k.value for k in call.keywords if k.arg == name), None)


def is_true(node):
    return isinstance(node, ast.Constant) and bool(node.value)


def mode_of(call, default="r"):
    mode = call.args[1] if len(call.args) > 1 else kwarg(call, "mode")
    if mode is None:
        return default
    return mode.value if isinstance(mode, ast.Constant) and isinstance(mode.value, str) else None


def problems(tree):
    for n in ast.walk(tree):
        if not isinstance(n, ast.Call) or kwarg(n, "encoding") is not None:
            continue
        f = n.func
        name = f.attr if isinstance(f, ast.Attribute) else getattr(f, "id", "")
        owner = f.value.id if isinstance(f, ast.Attribute) and isinstance(f.value, ast.Name) else None
        if name == "open" and (isinstance(f, ast.Name) or owner == "io"):
            m = mode_of(n)
            if m is not None and "b" not in m:
                yield n.lineno, 'open() in text mode without encoding= (encoding="utf-8")'
        elif name == "open" and owner == "gzip":
            m = mode_of(n, "rb")
            if m is not None and "t" in m:
                yield n.lineno, 'gzip.open() in text mode without encoding= (encoding="utf-8")'
        elif name in ("read_text", "write_text") and isinstance(f, ast.Attribute):
            yield n.lineno, name + '() without encoding= (encoding="utf-8")'
        elif name in SUBPROCESS and owner in ("subprocess", None) \
                and (is_true(kwarg(n, "text")) or is_true(kwarg(n, "universal_newlines"))):
            yield n.lineno, 'subprocess text pipe without encoding= (encoding="utf-8", errors="replace")'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    args = ap.parse_args()
    root = os.path.abspath(args.root)
    files = bad = 0
    for d, dirs, names in os.walk(root):
        dirs[:] = sorted(x for x in dirs if x not in SKIP_DIRS and not x.startswith("build"))
        for fn in sorted(names):
            if not fn.endswith(".py"):
                continue
            path = os.path.join(d, fn)
            src = open(path, encoding="utf-8").read()
            try:
                tree = ast.parse(src, path)
            except SyntaxError as e:
                print(f"  FAIL {os.path.relpath(path, root)}: does not parse ({e})")
                bad += 1
                continue
            files += 1
            lines = src.splitlines()
            for line, why in problems(tree):
                if "# encoding: locale" in lines[line - 1]:
                    continue
                print(f"  FAIL {os.path.relpath(path, root)}:{line}: {why}")
                bad += 1
    print(f"{files} file(s) checked; RESULT:", "PASS" if not bad else f"FAIL ({bad})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

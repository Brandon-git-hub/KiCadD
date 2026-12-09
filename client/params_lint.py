"""Every argument a tool reads is in its parameter table (static, no build needed).

usage: python3 -I params_lint.py [--src MCP_DIR]

The table (params.h) rejects keys it does not list ("unknown argument"), so a key the handler
reads but the table lacks can never be given: beta.19's cleanup_tracks overlaps was documented,
read with a default, and refused. Reads found: a.value("k", ...), a.contains("k"), a["k"],
a.at("k"), helper(a, "k"). Declared: params::Kind("k", ...) anywhere in the tool's block.
"""

import argparse
import glob
import os
import re
import sys

READ = [re.compile(r'\ba\s*\.\s*(?:value|contains|at|find|count)\(\s*"(\w+)"'),
        re.compile(r'\ba\s*\[\s*"(\w+)"\s*\]'),
        re.compile(r'\b\w+\(\s*a\s*,\s*"(\w+)"')]
DECL = re.compile(r'params::\w+\(\s*"(\w+)"')
TOOL = re.compile(r'push_back\(\s*\{\s*"(\w+)"')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "mcp"))
    args = ap.parse_args()
    bad = 0
    tools = 0
    for path in sorted(glob.glob(os.path.join(args.src, "*.cpp"))):
        text = open(path, encoding="utf-8").read()
        starts = [(m.start(), m.group(1)) for m in TOOL.finditer(text)]
        for i, (at, name) in enumerate(starts):
            block = text[at:starts[i + 1][0] if i + 1 < len(starts) else len(text)]
            if "params::" not in block:
                continue
            tools += 1
            read = {k for r in READ for k in r.findall(block)}
            missing = sorted(read - set(DECL.findall(block)))
            if missing:
                bad += 1
                print(f"{os.path.basename(path)}: {name} reads {', '.join(missing)} but its table lacks them")
    print(f"{tools} tool(s) checked; RESULT:", "PASS" if not bad else f"FAIL ({bad})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

"""Non-ASCII paths: a project in a Chinese-named folder, with the temp folder Chinese-named too.

usage: python3 -I unicode_e2e.py --build BUILD --kicad KICAD_SRC --work DIR [--ngspice NGSPICE]

What a user with a Chinese Windows account name and project folder meets (C:\\Users\\王小明\\
文件\\專案\\...): TMP / TEMP / TMPDIR point at <work>/暫存 한, so the default socket (<temp>/kicad/
api.sock), launch_kicad's log and every temp file live under a non-ASCII path, and the project sits
in <work>/測試 專案 (a space as well). kicadd-mcp runs without --socket, as an agent starts it.
  launch      launch_kicad on the folder: server up on the default socket under the temp folder,
              board and schematic named; the path comes back intact in the answer
  read        board_summary, sch_summary
  save        an edit, save_board: the board file in the Chinese folder changes
  export      fab output into 製造/ (Gerbers zip), board_render to 圖/板子.png, the schematic PDF
              into 文件/; pdf_open + pdf_find read that PDF back
  board_diff  git in the Chinese folder: as committed, then an edit shows (temp files, git -C)
  new         project {new} at 電源板/: 電源板.kicad_pro / .kicad_pcb / .kicad_sch written and
              opened; a symbol made in the project (sym-lib-table under the Chinese path), placed,
              saved
  simulate    KiCad's demos/simulation/rectifier copied into 測試 專案/模擬 (its diode model
              .include'd from there): a transient through ngspice, whose run folder is under the
              temp folder; ngspice is a program of its own with the system code page
              (with --ngspice, or the one beside kicadd-mcp; skipped when there is none)
  close       close_kicad, the server gone
The temp folder's name mixes Chinese and Korean, so no single-byte or East Asian code page holds
it: cp1252 (English Windows, the GitHub runner) lacks both, cp950 (the zh-TW VM) lacks the Korean.
On Windows the paths cross every narrow / wide boundary: getenv, GetTempPath, fs::path::string()
(the ANSI code page), argv to kicad-cli, NNG's named pipe, PDFium, git.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, binaries, check, make_project  # noqa: E402

TEMP_NAME = "暫存 한"   # neither cp1252 nor cp950 holds all of it
PROJ_NAME = "測試 專案"


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--ngspice", help="ngspice program for simulate (default: the one beside kicadd-mcp, if any)")
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    tmp = os.path.join(work, TEMP_NAME)
    root = os.path.join(work, PROJ_NAME)
    pic = os.path.join(root, "pic")
    os.makedirs(tmp)
    shutil.copytree(os.path.join(a.kicad, "demos", "pic_programmer"), pic)
    board = os.path.join(pic, "pic_programmer.kicad_pcb")

    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    env = dict(env, TMP=tmp, TEMP=tmp, TMPDIR=tmp)
    env.pop("KICADD_SOCK", None)
    if a.ngspice:
        env["KICADD_NGSPICE"] = os.path.abspath(a.ngspice)
    ngspice = a.ngspice or next((p for p in (os.path.join(os.path.dirname(kicadd_mcp), "ngspice", "bin", "ngspice_con.exe"),)
                                 if os.path.isfile(p)), None)
    m = Mcp([kicadd_mcp, "--stdio", "--timeout-ms", "60000"], env)
    try:
        print("[launch]")
        err, t = m.tool("launch_kicad", {"path": pic})
        print("      ", "\n       ".join(t.splitlines()))
        check(not err and "started the server" in t and "board pic_programmer.kicad_pcb" in t,
              "launch_kicad: the server up on the project in " + PROJ_NAME)
        check(TEMP_NAME in t, "the default socket is under the temp folder " + TEMP_NAME + ", its path intact in the answer")
        if os.name != "nt":
            check(os.path.exists(os.path.join(tmp, "kicad", "api.sock")), "the socket file is " + TEMP_NAME + "/kicad/api.sock")
        if err:
            return

        print("[read]")
        err, t = m.tool("board_summary")
        check(not err and "file=pic_programmer.kicad_pcb" in t, "board_summary")
        err, t = m.tool("sch_summary")
        check(not err and "pic_programmer.kicad_sch" in t, "sch_summary" + ("" if not err else ": " + t[:120]))

        print("[save]")
        before = open(board, encoding="utf-8").read()
        err, t = m.tool("move_footprints", {"refs": ["R1"], "dx": 1})
        check(not err, "R1 moved")
        err, t = m.tool("save_board")
        after = open(board, encoding="utf-8").read()
        check(not err and after != before, "save_board wrote the board in " + PROJ_NAME + ("" if not err else ": " + t[:120]))

        print("[export]")
        fab = os.path.join(root, "製造")
        err, t = m.tool("export", {"fab": {"dir": fab, "drc": False, "refill": False}})
        zips = glob.glob(os.path.join(fab, "*.zip"))
        check(not err and len(zips) == 1, "fab output in 製造/: " + (os.path.basename(zips[0]) if zips else t.strip()[:160]))
        png = os.path.join(root, "圖", "板子.png")
        os.makedirs(os.path.dirname(png))
        err, t = m.tool("board_render", {"size": 200, "path": png})
        ok = os.path.isfile(png) and open(png, "rb").read(8) == b"\x89PNG\r\n\x1a\n"
        check(not err and ok, "board_render wrote 圖/板子.png" + ("" if not err else ": " + t[:120]))
        err, t = m.tool("export", {"schematic_pdf": {"path": "文件"}})
        pdfs = glob.glob(os.path.join(pic, "文件", "*.pdf")) or glob.glob(os.path.join(pic, "文件*.pdf"))
        check(not err and len(pdfs) == 1, "the schematic PDF in 文件/" + ("" if not err else ": " + t[:160]))
        if pdfs:
            err, t = m.tool("pdf_open", {"path": pdfs[0]})
            check(not err, "pdf_open reads it back" + ("" if not err else ": " + t[:160]))
            err, t = m.tool("pdf_find", {"path": pdfs[0], "text": "VPP", "exact": True})
            check(not err and "VPP" in t, "pdf_find finds VPP in it" + ("" if not err else ": " + t[:120]))

        print("[board_diff]")
        git = shutil.which("git")
        if not git:
            print("       (no git: skipped)")
        else:
            g = lambda *args: subprocess.run([git, "-C", pic, "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],  # noqa: E731
                                             capture_output=True, text=True, encoding="utf-8", errors="replace")
            g("init", "-q")
            g("add", "pic_programmer.kicad_pcb")
            g("commit", "-qm", "board")
            err, t = m.tool("board_diff", {"git": "HEAD"})
            check(not err and t.startswith("no changes against HEAD:pic_programmer.kicad_pcb"),
                  "as committed: " + t.splitlines()[0][:120] if t else "no answer")
            m.tool("move_footprints", {"refs": ["R4"], "dx": 2})
            err, t = m.tool("board_diff", {"git": "HEAD"})
            check(not err and re.search(r"R4: moved \+2, \+0 mm", t) is not None, "an edit shows against HEAD: " + t.strip()[:120])

        print("[new]")
        new = os.path.join(root, "電源板")
        err, t = m.tool("project", {"new": {"path": new, "copper_layers": 2, "outline": [50, 30]}, "discard": True})
        print("      ", "\n       ".join(t.splitlines()[:4]))
        files = {e: os.path.join(new, "電源板" + e) for e in (".kicad_pro", ".kicad_pcb", ".kicad_sch")}
        check(not err and all(os.path.isfile(f) for f in files.values()), "電源板.kicad_pro / .kicad_pcb / .kicad_sch written")
        check("file=電源板.kicad_pcb" in t, "opened, board_summary names it")
        if not err:
            err, t = m.tool("lib_create_symbol", {"name": "BUF1", "value": "BUF1", "pins": [
                {"number": "1", "name": "A", "type": "input"}, {"number": "2", "name": "Y", "type": "output"}]})
            check(not err and os.path.isfile(os.path.join(new, "sym-lib-table")), "a symbol made in the project (sym-lib-table)"
                  + ("" if not err else ": " + t[:120]))
            err, t = m.tool("sch_add_part", {"lib_id": "kicadd:BUF1", "value": "BUF1", "x": 50.8, "y": 50.8})
            err2, t2 = m.tool("sch_save")
            check(not err and not err2 and "kicadd:BUF1" in open(files[".kicad_sch"], encoding="utf-8").read(),
                  "placed and saved in 電源板.kicad_sch" + ("" if not err else ": " + t[:120]))

        print("[simulate]")
        if not ngspice:
            print("       (no ngspice: skipped)")
        else:
            rect = os.path.join(root, "模擬")
            shutil.copytree(os.path.join(a.kicad, "demos", "simulation", "rectifier"), rect)
            blank = make_project(a.kicad, os.path.join(work, "blank"))
            shutil.copy(os.path.join(blank, "blank.kicad_pcb"), os.path.join(rect, "rectifier.kicad_pcb"))
            err, t = m.tool("project", {"open": os.path.join(rect, "rectifier.kicad_pro"), "discard": True})
            check(not err, "the rectifier demo open from 模擬/" + ("" if not err else ": " + t[:160]))
            err, t = m.tool("simulate", {"sheet": "/", "tran": {"stop": "50m", "step": "10u"}, "netlist": True})
            print("      ", "\n       ".join(ln for ln in t.splitlines()
                                             if ln.startswith(("simulate", "  rect_out", ".include", "tool failed", "ngspice"))
                                             or "error" in ln.lower())[:1500])
            check(not err and "5 of 5 part(s) modelled" in t, "simulate ran: all five parts modelled" + ("" if not err else ": " + t[:200]))
            check(re.search(r'\.include ".*模擬.*diode\.mod"', t) is not None, "the diode model included from 模擬/")
            v = re.search(r"\n  rect_out: ([\d.]+) mV", t)
            v = float(v.group(1)) if v else None
            check(v is not None and 300 < v < 450, f"rect_out {v} mV (1 V peak through a 1N4148 into 100 nF || 100 k)")

        print("[close]")
        err, t = m.tool("close_kicad", {"discard": True})
        check(not err and "closed" in t, "close_kicad" + ("" if not err else ": " + t[:120]))
        m_pid = re.search(r"pid (\d+)", t)
        if m_pid and os.name != "nt":
            for _ in range(50):
                if not os.path.exists("/proc/" + m_pid.group(1)):
                    break
                time.sleep(0.1)
            check(not os.path.exists("/proc/" + m_pid.group(1)), "the server is gone")
    finally:
        m.tool("close_kicad", {"discard": True})
        m.close()
    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

"""Schematic notes without the file opened by hand (headless): beta.23 sch_text.

usage: python3 -I sch_text_e2e.py --build BUILD --demos DEMOS_DIR --work DIR

On a copy of KiCad's pic_programmer demo (a root sheet and pic_sockets):
  add       a block's box (rect) with its title (text) and a text box in one call, on the root;
            a text on pic_sockets; listed with ids and sheets
  edit      a text by match: new words, size, angle 270 (reads bottom to top, right justified);
            a rect by id: new corners, dashed; a bad value changes nothing
  move      area + move_by moves the box and its title together; undo target=schematic puts
            them back, redo again; remove_selected deletes them
  file      sch_save writes them (rectangle, text, text_box); sch_render draws the sheet
  refuse    a circle without a radius, width on a text, an unknown kind, a label is not a note
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def ids(t, kind):
    return re.findall(r"^  ([0-9a-f]{8}) " + kind + r" ", t, re.M)


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--demos", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    proj = os.path.join(work, "p")
    shutil.copytree(os.path.join(a.demos, "pic_programmer"), proj)

    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    sock = os.path.join(work, "s.sock")
    board = os.path.join(proj, "pic_programmer.kicad_pcb")
    server = Server(a.build, sock, board, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up on pic_programmer")
    m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        err, t = m.tool("sch_text", {})
        check(not err, "the list: " + t.splitlines()[0])
        before = len(re.findall(r"^  [0-9a-f]{8} ", t, re.M))

        print("[add]")
        err, t = m.tool("sch_text", {"add": [
            {"kind": "rect", "points": [[20, 20], [80, 60]], "width": 0.25},
            {"text": "POWER SUPPLY", "at": [22, 24], "size": 2, "bold": True},
            {"kind": "textbox", "points": [[30, 40], [70, 50]], "text": "5 V in, 3.3 V out"}]})
        check(not err and "3 added" in t, "rect + title + text box in one call: " + t.splitlines()[0])
        rect = (ids(t, "rect") or [""])[0]
        check(re.search(r"rect / 20,20 80,60 w0\.25", t), "the rect on the root, its corners and width")
        check('"POWER SUPPLY" 2mm' in t, "the title, 2 mm")
        err, t = m.tool("sch_text", {"sheet": "pic_sockets", "add": [{"text": "SOCKETS", "at": [30, 30]}]})
        check(not err and re.search(r"text /pic_sockets/ 30,30 \"SOCKETS\" 1.27mm$", t, re.M), "a text on pic_sockets: " + t.strip()[-70:])
        err, t = m.tool("sch_text", {})
        check(len(re.findall(r"^  [0-9a-f]{8} ", t, re.M)) == before + 4, "listed: 4 more than before")
        err, t = m.tool("sch_text", {"area": [19, 19, 81, 61]})
        check(len(re.findall(r"^  [0-9a-f]{8} ", t, re.M)) == 3, "area (on the root: not the text at 30,30 on pic_sockets): the three inside")

        print("[edit]")
        err, t = m.tool("sch_text", {"edit": [{"match": "POWER SUPPLY", "text": "POWER", "size": 2.5, "angle": 270}]})
        check(not err and re.search(r'"POWER" 2\.5mm 90deg right', t), "match: new words, size, 270 -> 90 right justified: " + t.strip()[-60:])
        err, t = m.tool("sch_text", {"edit": [{"match": "3.3 V out", "size": 1.5}]})
        check(not err and "1 changed" in t, "match: a part of the one text that has it: " + t.strip()[-60:])
        err, t = m.tool("sch_text", {"edit": [{"id": rect, "points": [[20, 20], [90, 60]], "style": "dash"}]})
        check(not err and "rect / 20,20 90,60" in t, "rect by id: new corners, dashed")
        err, t = m.tool("sch_text", {"edit": [{"id": rect, "points": [[20, 20], [90, 60]], "fill": True, "style": "zigzag"}]})
        check(err and "style is" in t, "a bad style: refused")
        err, t = m.tool("sch_text", {"area": [19, 19, 91, 61], "kinds": ["rect"]})
        check(" filled" not in t, "... and nothing of it was done (not filled)")

        print("[move]")
        err, t = m.tool("sch_text", {"area": [19, 19, 91, 61], "move_by": [10, 5]})
        check(not err and "moved 3 item(s)" in t, "area + move_by: box, title, text box: " + t.splitlines()[0])
        err, t = m.tool("sch_text", {"kinds": ["rect"], "area": [29, 24, 101, 66]})
        check("rect / 30,25 100,65" in t, "the box 10 right, 5 down")
        err, t = m.tool("undo", {"target": "schematic"})
        check(not err, "undo: " + t.strip()[:60])
        err, t = m.tool("sch_text", {"kinds": ["rect"], "area": [19, 19, 91, 61]})
        check("rect / 20,20 90,60" in t, "undo: the box back")
        err, t = m.tool("undo", {"target": "schematic", "redo": True})
        err, t = m.tool("sch_text", {"kinds": ["rect"], "area": [29, 24, 101, 66]})
        check("rect / 30,25 100,65" in t, "redo: moved again")

        print("[file]")
        err, t = m.tool("sch_save", {})
        check(not err, "sch_save: " + t.strip()[:60])
        root = open(os.path.join(proj, "pic_programmer.kicad_sch"), encoding="utf-8").read()
        check("(rectangle" in root and '"POWER"' in root and "(text_box \"5 V in, 3.3 V out\"" in root,
              "the file has the rectangle, the text and the text box")
        err, _, imgs = m.tool_images("sch_render", {})
        check(not err and imgs, "sch_render draws the sheet")

        print("[remove]")
        err, t = m.tool("sch_text", {"area": [29, 24, 101, 66], "remove_selected": True})
        check(not err and "3 removed" in t, "remove_selected: " + t.splitlines()[0])
        err, t = m.tool("sch_text", {"remove": [{"match": "SOCKETS"}]})
        check(not err and "1 removed" in t, "remove by match on another sheet")

        print("[refuse]")
        err, t = m.tool("sch_text", {"add": [{"kind": "circle", "points": [[10, 10]]}]})
        check(err and "radius" in t, "a circle without a radius: refused")
        err, t = m.tool("sch_text", {"add": [{"text": "X", "at": [10, 10], "width": 0.3}]})
        check(err and "width" in t, "width on a text: refused")
        err, t = m.tool("sch_text", {"add": [{"kind": "label", "points": [[10, 10]]}]})
        check(err and "kind is" in t, "kind label: refused (sch_connect makes labels)")
        err, t = m.tool("sch_text", {"move_by": [1, 1]})
        check(err and "which items" in t, "move_by with no selection: refused")
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

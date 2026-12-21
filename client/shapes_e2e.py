"""Board graphics without the file opened by hand (headless): beta.23 pcb_shapes.

usage: python3 -I shapes_e2e.py --build BUILD --demos DEMOS_DIR --work DIR

On a copy of KiCad's pic_programmer demo (outline 73.66..233.68 x 40.64..139.7, five lines):
  list        pcb_shapes lists Edge.Cuts lines by layer / kinds / area; pcb_text (the old name)
              still runs, texts only, says it is deprecated, and is not in tools/list
  longer      the board 5 mm longer: the right edge moved, the top and bottom lines' ends moved;
              the GND pour that was the old outline follows, a zone of its own shape is listed
              and left; one undo puts lines and zone back, redo again
  silk        a silkscreen group (rect, line, arc, poly, text) added in one call, moved together by
              area + move_by, removed by remove_selected; a copper layer is refused
  open        an Edge.Cuts line removed: the outline is reported open
  outline     board_outline polygon with rounded corners and a USB-C tab; the pour follows; a
              polygon that crosses itself is refused; zones outline "board"
"""

import argparse
import json
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def ids_of(t, kind):
    return re.findall(r"^  ([0-9a-f]{8}) " + kind + r" ", t, re.M)


def line_ids(m):
    """{(x0, y0, x1, y1): id} of the Edge.Cuts lines"""
    err, t = m.tool("pcb_shapes", {"layers": ["Edge.Cuts"], "detail": True})
    out = {}
    for g in re.finditer(r"^  ([0-9a-f]{8}) line \S+ (\S+),(\S+) (\S+),(\S+) ", t, re.M):
        out[tuple(float(g.group(i)) for i in range(2, 6))] = g.group(1)
    return out


def zone_list(m):
    err, t = m.tool("zones", {})
    return t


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
        print("[list]")
        lines = line_ids(m)
        check(len(lines) == 5, f"5 Edge.Cuts lines listed: {sorted(lines)}")
        err, t = m.tool("pcb_shapes", {"kinds": ["line"], "area": [70, 35, 180, 45]})
        check(not err and len(ids_of(t, "line")) == 1, "area + kinds: the one top line wholly inside: " + t.strip()[:120])
        names = [x["name"] for x in m.rpc("tools/list", {})["result"]["tools"]]
        check("pcb_shapes" in names and "pcb_text" not in names, "tools/list: pcb_shapes, no pcb_text")
        r = m.rpc("tools/call", {"name": "pcb_text", "arguments": {}})
        check("unknown tool" in json.dumps(r.get("error", {})), "pcb_text gone (beta.24; deprecated in beta.23): "
              + json.dumps(r.get("error", r))[:70])

        print("[longer]")
        err, t = m.tool("zones", {"create": {"net": "GND", "layers": ["B.Cu"]}})
        check(not err, "a GND pour over the board: " + t.strip()[:80])
        err, t = m.tool("zones", {"create": {"net": "VCC", "layers": ["F.Cu"], "rect": [80, 50, 100, 70]}})
        check(not err, "a VCC zone of its own shape")
        right = lines[(233.68, 40.64, 233.68, 139.7)]
        top = lines[(173.99, 40.64, 233.68, 40.64)]
        bottom = lines[(233.68, 139.7, 73.66, 139.7)]
        err, t = m.tool("pcb_shapes", {"edit": [{"id": right, "by": [5, 0]},
                                                {"id": top, "points": [[173.99, 40.64], [238.68, 40.64]]},
                                                {"id": bottom, "points": [[238.68, 139.7], [73.66, 139.7]]}]})
        check(not err and "3 changed" in t and "1 zone(s) to the new outline" in t, "edge moved 5 mm, one undo step with the zone: " + t.splitlines()[0])
        check("outline 165 x 99.06 mm" in t, "the outline now 165.02 x 99.06: " + next((ln for ln in t.splitlines() if "Edge.Cuts:" in ln), "")[:90])
        check(re.search(r"zone followed: \S+ GND on ", t) and re.search(r"zone left as it is \(its own outline\): \S+ VCC", t),
              "GND followed, VCC listed and left")
        check("refilled" in t.lower() or "fill" in t.lower(), "refilled after: " + t.strip()[-80:])
        err, t = m.tool("board_summary", {})
        check("..238.68,139.7" in t or "238.73,139.75" in t, "board_summary has the new size: " + next((ln for ln in t.splitlines() if "outline" in ln.lower()), t[:80]))
        err, t = m.tool("undo", {})
        check(not err, "undo: " + t.strip()[:80])
        check((233.68, 40.64, 233.68, 139.7) in line_ids(m), "undo: the right edge back at 233.68")
        check(zone_list(m).count(" GND ") == 2, "both GND zones still there")
        err, t = m.tool("undo", {"redo": True})
        check(not err and (238.68, 40.64, 238.68, 139.7) in line_ids(m), "redo: 238.68 again")
        m.tool("undo", {})
        err, t = m.tool("pcb_shapes", {"edit": [{"id": right, "width": 0.15}]})
        check(not err and "1 changed" in t and "zone" not in t, "a width change on Edge.Cuts: no zone follows (same outline)")
        m.tool("undo", {})

        print("[silk]")
        group = [{"kind": "rect", "points": [[100, 100], [120, 110]], "width": 0.15},
                 {"kind": "line", "points": [[102, 105], [118, 105]]},
                 {"kind": "arc", "points": [[104, 108], [106, 106], [108, 108]]},
                 {"kind": "poly", "points": [[110, 101], [112, 101], [111, 103]], "fill": True},
                 {"text": "TABLE", "at": [110, 103], "size": 1}]
        err, t = m.tool("pcb_shapes", {"add": group})
        check(not err and "5 added" in t and len(re.findall(r"^  [0-9a-f]{8} ", t, re.M)) == 5, "5 silk items in one call: " + t.splitlines()[0])
        err, t = m.tool("pcb_shapes", {"area": [99, 99, 121, 111], "move_by": [5, 0]})
        check(not err and "moved 5 item(s)" in t, "area + move_by moves all 5: " + t.splitlines()[0])
        err, t = m.tool("pcb_shapes", {"area": [104, 99, 126, 111]})
        check(re.search(r"rect F\.Silkscreen 105,100 125,110", t) and '"TABLE" @115,103' in t, "they are 5 mm right")
        err, t = m.tool("undo", {})
        err, t = m.tool("pcb_shapes", {"area": [99, 99, 121, 111]})
        check("rect F.Silkscreen 100,100 120,110" in t, "undo: back where they were")
        err, t = m.tool("pcb_shapes", {"area": [99, 99, 121, 111], "layers": ["F.SilkS"], "remove_selected": True})
        check(not err and "5 removed" in t, "remove_selected: " + t.splitlines()[0])
        err, t = m.tool("pcb_shapes", {"add": [{"kind": "line", "points": [[0, 0], [1, 1]], "layer": "F.Cu"}]})
        check(err and "copper" in t, "a graphic on F.Cu: refused")
        err, t = m.tool("pcb_shapes", {"add": [{"kind": "arc", "points": [[0, 0], [1, 1], [2, 2]]}]})
        check(err and "one line" in t, "an arc on one line: refused")
        err, t = m.tool("pcb_shapes", {"move_by": [1, 0]})
        check(err and "which items" in t, "move_by with no selection: refused")

        print("[open]")
        lines = line_ids(m)
        left = next(i for k, i in lines.items() if k[0] == k[2] == 73.66)
        err, t = m.tool("pcb_shapes", {"remove": [left]})
        check(not err and "not a closed outline" in t, "an edge removed: open outline said: "
              + next((ln for ln in t.splitlines() if "Edge.Cuts" in ln), t[:80])[:120])
        m.tool("undo", {})

        print("[outline]")
        err, t = m.tool("pcb_shapes", {"layers": ["Edge.Cuts"], "detail": True})
        w_old = set(re.findall(r"^  [0-9a-f]{8} \w+ .* w([\d.]+)", t, re.M))
        tab = [[80, 50, 2], [180, 50, 2], [180, 120, 2], [136, 120], [136, 126, 1], [124, 126, 1], [124, 120], [80, 120, 2]]
        err, t = m.tool("board_outline", {"polygon": tab})
        check(not err and "board 100 x 76 mm" in t, "polygon outline with a tab: " + t.splitlines()[0])
        check(re.search(r"zone followed: \S+ GND", t), "the GND pour follows the new outline")
        err, t = m.tool("pcb_shapes", {"layers": ["Edge.Cuts"], "detail": True})
        check(len(ids_of(t, "arc")) == 6 and len(ids_of(t, "line")) == 8, f"6 arcs and 8 lines: {len(ids_of(t, 'arc'))} / {len(ids_of(t, 'line'))}")
        w_new = set(re.findall(r"^  [0-9a-f]{8} \w+ .* w([\d.]+)", t, re.M))
        check(len(w_old) == 1 and w_new == w_old, f"the old outline's line width kept (beta.24): {sorted(w_old)} -> {sorted(w_new)}")
        err, t = m.tool("board_outline", {"polygon": [[0, 0], [10, 10], [10, 0], [0, 10]]})
        check(err and "crosses itself" in t, "a bow-tie polygon: refused")
        err, t = m.tool("board_outline", {"polygon": [[0, 0, 8], [10, 0], [10, 10]]})
        check(err and "more than half a side" in t, "a corner radius too big: refused")
        err, t = m.tool("zones", {"nets": ["VCC"], "outline": "board"})
        check(not err and "to the board outline" in t, "zones outline \"board\": " + t.splitlines()[0])
        check("0 copper zone(s)" not in t and re.search(r"^1 copper zone\(s\):\n  \S+ VCC ", t, re.M),
              "the zone it changed listed (beta.24): " + next((ln for ln in t.splitlines() if "copper zone" in ln), "(none)"))
        err, t = m.tool("board_outline", {"rect": [80, 50, 180, 120], "line_width": 0.15})
        err, t = m.tool("pcb_shapes", {"layers": ["Edge.Cuts"], "detail": True})
        check(set(re.findall(r"^  [0-9a-f]{8} \w+ .* w([\d.]+)", t, re.M)) == {"0.15"}, "line_width 0.15: the outline drawn so")
        err, t = m.tool("zones", {"nets": ["VCC"], "outline": "board"})
        check(not err and "already" in t, "again: already the board outline")
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

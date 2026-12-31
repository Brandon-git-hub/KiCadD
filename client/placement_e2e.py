"""Placements kept under a name (tool "placement", beta.30; headless).

usage: python3 -I placement_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

On KiCad's pic_programmer demo, its tracks taken off:
  numbers    the wire length is auto_place's own (measure_only); a crossing and an overlap made on purpose are counted
  restore    after moves, a flip and an auto_place: every part back at its place, angle and side, in one undo; redo
  parts      deleted since: named; added since: left; locked: left and named
  tracks     on the pads of a part it would move: refused, the net named; force goes ahead
  names      the same one replaced; unknown, two at once: refused; drop; kept over a reload
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    shutil.copytree(os.path.join(a.kicad, "demos", "pic_programmer"), os.path.join(work, "p"))
    pcb = os.path.join(work, "p", "pic_programmer.kicad_pcb")
    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    sock = os.path.join(work, "s.sock")
    server = Server(os.path.abspath(a.build), sock, pcb, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up")
    m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)

    def where():
        t = m.tool("query_area", {"x": 0, "y": 0, "radius": 2000, "kinds": ["footprint"], "limit": 2000})[1]
        return dict(re.findall(r"^FP (\S+) (.*)$", t, re.M))

    def row(t, name):
        g = re.search(rf'^{re.escape(name)}: wire (\d+) mm, (\d+) crossings, (\d+) courtyard overlap(.*)$', t, re.M)
        return (int(g.group(1)), int(g.group(2)), int(g.group(3)), g.group(4)) if g else None

    try:
        print("[nothing kept]")
        m.tool("delete_tracks", {"all": True})
        err, t = m.tool("placement")
        check(not err and row(t, "now") and "no placement kept" in t, "the board as it is: " + t.replace("\n", " | ")[:200])

        print("[numbers]")
        err, w = m.tool("auto_place", {"all": True, "measure_only": True})
        g = re.search(r"\(half-perimeter\) ([\d.]+)", w)
        check(g and abs(float(g.group(1)) - row(t, "now")[0]) < 1, f"the wire length is auto_place's: {g and g.group(1)} / {row(t, 'now')[0]}")
        start = where()
        err, t = m.tool("placement", {"save": "start"})
        check(not err and 'kept "start"' in t and "; as now" in t and row(t, '"start"')[:3] == row(t, "now")[:3], "kept, the same numbers as now")

        print("[a whole arrangement tried, and back]")
        two = [r for r in start if re.match(r"R\d", r)][:2]
        g = re.search(r"@([-\d.]+),([-\d.]+)", start[two[1]])
        m.tool("move_footprints", {"parts": {two[0]: {"x": float(g.group(1)), "y": float(g.group(2))}}})
        err, t = m.tool("placement")
        check(row(t, "now")[2] == row(t, '"start"')[2] + 1 and " x ".join(two) in t or " x ".join(two[::-1]) in t, "one on another: an overlap, named")
        check("1 part(s) elsewhere now" in t, "how many parts differ")
        m.tool("move_footprints", {"refs": two, "dx": 3, "rotate": 90})
        err, t = m.tool("move_footprints", {"refs": [two[1]], "flip": True})
        check(not err and "B.Cu" in t, "one to the bottom")
        err, t = m.tool("auto_place", {"all": True, "force": True, "time_limit": 2})
        check(not err and "placed" in t, "auto_place over it")
        tried = where()
        m.tool("placement", {"save": "auto"})
        err, t = m.tool("placement", {"restore": "start"})
        check(not err and "part(s) moved back" in t and "drc: not checked" not in t and where() == start, "every part back at its place, angle and side: " + t.splitlines()[0])
        check(row(t, '"start"')[3].endswith("; as now") and row(t, '"auto"')[0] != row(t, "now")[0], "both kept ones listed with their own numbers")
        err, t = m.tool("undo")
        check(not err and where() == tried, "one undo: the other arrangement again")
        err, t = m.tool("undo", {"redo": True})
        check(not err and where() == start, "and redo")
        err, t = m.tool("placement", {"restore": "start"})
        check(not err and "nothing moved" in t, "there already: said")

        print("[tracks]")
        err, t = m.tool("route_short", {"refs": [two[0]]})
        nets = re.findall(r"^  \S+ -> \S+ \[(.*?)\]", t, re.M)
        err, t = m.tool("placement", {"restore": "auto"})
        check(err and "not restored" in t and "would stay behind" in t and where() == start and any(n in t for n in nets),
              "tracks on a part's pads: refused, the nets named: " + t.splitlines()[0][:200])
        err, t = m.tool("placement", {"restore": "auto", "force": True})
        check(not err and "stayed behind" in t and where() == tried, "force: moved, the tracks named")
        m.tool("placement", {"restore": "start", "force": True})
        m.tool("delete_tracks", {"all": True})

        print("[parts gone, new and locked]")
        m.tool("delete_footprints", {"refs": [two[0]]})
        m.tool("move_footprints", {"refs": [two[1]], "dx": 2})
        err, t = m.tool("add_footprint", {"reference": "C99", "footprint": "Capacitor_SMD:C_0603_1608Metric", "x": 150, "y": 100})
        added = not err
        err, t = m.tool("placement", {"restore": "start"})
        check(not err and f"no longer on the board: {two[0]}" in t and (not added or "left where they are: C99" in t), "gone and new ones named: " + t.replace("\n", " | ")[:260])

        print("[names]")
        err, t = m.tool("placement", {"restore": "nope"})
        check(err and "kept: start, auto" in t, "an unknown name: the kept ones listed: " + t[:120])
        err, t = m.tool("placement", {"save": "a", "restore": "start"})
        check(err and "one of them" in t, "two at once: refused")
        err, t = m.tool("placement", {"save": "auto"})
        check(not err and 'replaced "auto"' in t and row(t, '"auto"')[3].endswith("; as now"), "the same name: replaced")
        m.tool("save_board")
        m.tool("move_footprints", {"refs": [two[1]], "dx": 5})
        err, t = m.tool("project", {"reload": True, "discard": True})
        err, t = m.tool("placement")
        check('"start"' in t and row(t, '"auto"')[3].endswith("; as now"), "kept over a reload: " + t.replace("\n", " | ")[:300])
        err, t = m.tool("placement", {"drop": "auto"})
        check(not err and '"start"' in t and row(t, '"auto"') is None, "dropped")
    finally:
        m.close()
        server.stop()
    print("RESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

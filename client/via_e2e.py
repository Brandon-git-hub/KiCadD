"""A via that does not fit says why, and where one would (beta.25; headless).

usage: python3 -I via_e2e.py --build BUILD --work DIR

A tiny board (2 layers): SIG from a pad on top to a pad on the bottom, so a route needs one via,
asked for at spots that are taken:
  route        on a pad of another net, too near it, too near the board edge, in a keepout: each
               named with its gap and the gap needed, on the failure's own line; the free spot
               said is then used, and works (no new DRC)
  route_short  no way at all: still a failure that names what is there
  fanout       a pad walled in: the blockers of the first spot tried
  batch        a failed step says all of it, a good one keeps to its first line; a long failure
               is cut and says how much
  query_area   the via spots it lists keep hole to hole too (a via of the same net next to them)
"""

import argparse
import math
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402
from route_e2e import drc_kinds, keepout_block, tracks  # noqa: E402

KEEPOUT = (103, 98, 107, 102)


def free_spots(text):
    m = re.search(r"nearest free: (.*)", text)
    return [(float(x), float(y), float(d)) for x, y, d in
            re.findall(r"([\d.]+),([\d.]+) \(([\d.]+) mm away\)", m.group(1))] if m else []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    a.build, work = os.path.abspath(a.build), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)

    pcb = os.path.join(work, "via.kicad_pcb")
    # GNDP: a GND pad between four walls, GND poured on the bottom: no room for its fanout via
    walls = [("1", (0, -1.1), (3.4, 0.6), "WALL"), ("2", (0, 1.1), (3.4, 0.6), "WALL"),
             ("3", (-1.4, 0), (0.6, 1.4), "WALL"), ("4", (1.4, 0), (0.6, 1.4), "WALL")]
    tiny_board.write(pcb, [
        ("R1", (88, 100), "F", [("1", (0, 0), (0.6, 0.6), "SIG")]),
        ("R2", (120, 100), "B", [("1", (0, 0), (0.6, 0.6), "SIG")]),
        ("W1", (96, 100), "F", [("1", (0, 0), (2, 1), "BLK")]),
        ("U7", (120, 118), "F", [("1", (0, 0), (0.6, 0.6), "GND")] + [(str(int(n) + 1), p, s, w) for n, p, s, w in walls]),
        ("R3", (130, 118), "F", [("1", (0, 0), (0.6, 0.6), "GND")]),
    ])
    text = open(pcb, encoding="utf-8").read()
    i = text.rindex("\n)")
    open(pcb, "w", encoding="utf-8").write(text[:i + 1] + keepout_block(*KEEPOUT) + text[i + 1:])

    _, kicadd_mcp, env = binaries(a.build)
    sock = os.path.join(work, "v.sock")
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        err, t = mcp.tool("run_drc")
        base = drc_kinds(t)

        def refused(name, at, want):
            err, t = mcp.tool("route", {"from": "R1.1", "to": "R2.1", "via": list(at)})
            line = t.splitlines()[0]
            print("      ", line[:330])
            check(err and "not routed" in line and re.search(want, line), f"{name}: said on the failure's line")
            spots = free_spots(line)
            check(spots and all(abs(math.dist(at, s[:2]) - s[2]) < 0.002 for s in spots)
                  and [s[2] for s in spots] == sorted(s[2] for s in spots), f"{name}: free spots, nearest first")
            if not spots:
                return
            n0 = tracks(mcp)
            err, t = mcp.tool("route", {"from": "R1.1", "to": "R2.1", "via": list(spots[0][:2])})
            check(not err and "1 via(s)" in t, f"{name}: the first free spot works: " + t.splitlines()[0][:110])
            err, t = mcp.tool("run_drc")
            more = {k: n for k, n in drc_kinds(t).items() if k != "unconnected_items" and n > base.get(k, 0)}
            check(not more, f"{name}: no new DRC with it ({more})")
            mcp.tool("undo")
            check(tracks(mcp) == n0, f"{name}: undone")

        print("[route: a via where there is no room]")
        refused("on a pad", (96, 100), r"mm via there: touches pad W1\.1 \[BLK\] on F\.Cu")
        refused("too near a pad", (96, 100.85), r"0\.0\d+ mm to pad W1\.1 \[BLK\] on F\.Cu \(needs 0\.\d+\)")
        refused("near the edge", (96, 80.35), r"mm to [^;]*(edge|Edge)[^;]*\(needs 0\.\d+\)")
        refused("in a keepout", (105, 100), r"in the way: keepout KO_TEST")

        print("[fanout]")
        mcp.tool("zones", {"create": {"net": "GND", "layers": ["B.Cu"]}})
        err, t = mcp.tool("fanout", {"nets": ["GND"], "refs": ["U7"]})
        line = next((ln for ln in t.splitlines() if "U7.1" in ln and "no room" in ln), "")
        print("      ", line.strip()[:330])
        check("the first spot tried" in line and re.search(r"U7\.\d \[WALL\]", line), "the pad's failure names the walls")

        print("[stitch_vias at given points]")
        # said as route says it (beta.26), not "would break 4 rule(s)"; in the pour, the free spots are too
        err, t = mcp.tool("stitch_vias", {"at": [[96, 100], [96, 100.95], [110, 110]], "net": "GND"})
        rows = [ln.strip() for ln in t.splitlines()[1:4]]
        print("\n".join("       " + r[:330] for r in rows))
        check("added 1 of 3" in t and "would break" not in t, "one placed, two not")
        check(re.match(r"@96,100: not placed: no room; a [\d./]+ mm via there: touches pad W1\.1 \[BLK\] on F\.Cu; nearest free: ", rows[0]), "on a pad: named, with free spots")
        check(re.search(r"@96,100\.95: not placed: .* 0\.\d+ mm to pad W1\.1 \[BLK\] on F\.Cu \(needs 0\.\d+\)", rows[1]), "too near: the gap and the gap needed")
        check(rows[2] == "@110,110: on zone B.Cu", "the good one as before")
        mcp.tool("undo")
        spots = [free_spots(r)[0][:2] for r in rows[:2] if free_spots(r)]
        err, t = mcp.tool("stitch_vias", {"at": [list(s) for s in spots], "net": "GND", "dry_run": True})
        check(len(spots) == 2 and "would add 2 of 2" in t, "the free spots work: " + t.splitlines()[0])
        err, t = mcp.tool("stitch_vias", {"at": [96, 100], "net": "WALL", "dry_run": True})
        check("nearest free: " in t, "a net with pads only, no pour: free spots all the same")

        print("[route_short]")
        err, t = mcp.tool("route_short", {"nets": ["SIG"]})
        check(not err, "round the pad and the keepout: " + t.splitlines()[0][:100])
        mcp.tool("undo")

        print("[batch]")
        bad = {"tool": "route", "args": {"from": "R1.1", "to": "R2.1", "via": [96, 100]}}
        good = {"tool": "run_drc", "args": {}}
        err, t = mcp.tool("batch", {"steps": [good, bad], "stop_on_error": False})
        rows = t.splitlines()
        check(re.search(r"\[2\] route ERROR: .*touches pad W1\.1.*nearest free: ", t), "a failed step names the blocker and a free spot")
        check(sum(ln.startswith("[1]") for ln in rows) == 1 and rows[2].startswith("[2]"), "a good step: its first line only")
        many = {"tool": "move_footprints", "args": {"refs": [f"X{n}" for n in range(40)], "dx": 1, "dy": 0}}
        err, t = mcp.tool("batch", {"steps": [many]})
        check(err and len(t.splitlines()) <= 15, f"a failed step stays short ({len(t.splitlines())} lines)")

        print("[query_area: via spots keep hole to hole]")
        err, t = mcp.tool("route", {"from": "R1.1", "to": "R2.1", "via": [92, 96]})
        check(not err, "a SIG via at 92,96")
        err, t = mcp.tool("query_area", {"x": 92, "y": 96, "radius": 1.5, "via_net": "SIG"})
        spots = [(float(x), float(y)) for x, y in re.findall(r"@([\d.]+),([\d.]+)~", t)]
        d = min((math.dist(s, (92, 96)) for s in spots), default=0)
        err, r = mcp.tool("board_summary")
        m = re.search(r"via[^\n]*?([\d.]+)/([\d.]+)", r)
        drill = float(m.group(2)) if m else 0.3
        print("       nearest to the via", d, "drill", drill)
        check(spots and d >= drill + 0.2, "the via spots stay clear of the net's own via hole")
    finally:
        mcp.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

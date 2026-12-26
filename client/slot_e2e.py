"""audit plane_slot: slots in the planes where the clearance holes of a row run together (headless).

usage: python3 -I slot_e2e.py --build BUILD --demos DEMOS_DIR --work DIR

A small 4-layer board, GND poured on In1.Cu and In2.Cu, rows of eight 0.6 mm holes:
  2.4 mm apart                copper between them: nothing
  0.9 mm apart                one slot, as long as the row and one clearance hole; both layers one row;
                              the track across it named, the ones leaving its holes not
  0.9 mm, a 2.4 mm corridor   two slots
  along the board's edge      no copper on the far side: the plane's edge, nothing
  GND's own holes, a row past the plane's outline      nothing
  a row over another net's pour in the plane          nothing (that is a split)
Rows with thin copper left between the holes (test points 2.54 mm apart, a tester's board: 33 and 41 mm
rows were missed): named by default, rows with plane_web; a GND pin in the row does not cut it in GND.
A row taken off takes its slot with it, undo brings it back. plane_slot limits: over and within, a glob that matches no plane.
A row in a BGA's field says so. Then the demo boards' counts (cm5_minima, vme-wren, video; an
independent script had the same GND slots by centre distance: 4, 29).
"""

import argparse
import os
import re
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402

ROW = re.compile(r"(?:info|warning): (\S+) \(([^)]*)\): ([\d.]+) mm long, ([\d.]+) mm wide, \(([\d.]+), ([\d.]+)\) to \(([\d.]+), ([\d.]+)\), (.*)")


def slots(mcp, **args):
    err, t = mcp.tool("audit", dict({"sections": ["plane_slot"], "plane_limit": 1000}, **args))
    return [{"net": m[0], "layers": m[1].split(", "), "len": float(m[2]), "wide": float(m[3]), "y": float(m[5]), "x": sorted((float(m[4]), float(m[6]))),
             "rest": m[8]} for m in ROW.findall(t)], t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--demos", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    a.build, a.demos, work = os.path.abspath(a.build), os.path.abspath(a.demos), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    _, kicadd_mcp, env = binaries(a.build)

    def session(board, name):
        sock = os.path.join(work, name + ".sock")
        server = Server(a.build, sock, board, env, os.path.join(work, name + ".log"))
        check(server.start(), f"{name}: api-server up")
        return server, Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)

    pcb = os.path.join(work, "slot.kicad_pcb")
    # a row of holes is a part with through-hole pads (KiCad gives a via on its own the net of the pour it is in)
    def row(ref, y, pitch, x0=90.0, net=None, corridor=0.0):
        return (ref, (x0, y), "F", [(str(i + 1), (round(i * pitch + (corridor if i >= 4 else 0), 4), 0), (0.6, 0.6), net or f"N{i + 1}", "", 0.3) for i in range(8)])
    tiny_board.write(pcb, [
        row("A1", 88, 2.4), row("A2", 95, 0.9), row("A3", 103, 0.9, corridor=1.5), row("A4", 81.0, 0.9, x0=110),
        row("A5", 108, 0.9, x0=126, net="GND"), row("A6", 124, 0.9, x0=112), row("A7", 114, 1.3, x0=110), row("BGA1", 99, 0.9, x0=118),
        ("U1", (90, 127), "F", [(str(i + 1), (i * 2, 0), (0.6, 0.6), n) for i, n in enumerate(["SIG", "GND", "+5V", "N1"])])])
    server, mcp = session(pcb, "tiny")
    try:
        print("[a small board]")
        err, t = mcp.tool("board_setup", {"copper_layers": 4, "thickness": 1.6})
        check(not err, "four layers")
        got, t = slots(mcp)
        check(not got and "plane_slot:" not in t, "no pours: nothing to say")
        for net, layer, rect, pri in (("GND", "In1.Cu", [80, 80, 140, 122], 0), ("GND", "In2.Cu", [80, 80, 140, 122], 0),
                                      ("+5V", "In1.Cu", [108, 110, 122, 118], 5), ("+5V", "In2.Cu", [108, 110, 122, 118], 5)):
            err, t = mcp.tool("zones", {"create": {"net": net, "layers": [layer], "rect": rect, "priority": pri}})
            check(not err, f"{net} on {layer}: " + t.splitlines()[0][:80])
        mcp.tool("refill_zones")

        got, t = slots(mcp)
        at = lambda y: [x for x in got if x["y"] == y]  # noqa: E731
        check(not at(88), "2.4 mm apart: copper between them, no slot")
        s = (at(95) or [{}])[0]
        print("      ", s)
        check(len(at(95)) == 1 and s["layers"] == ["In1.Cu", "In2.Cu"], "0.9 mm apart: one slot, both layers in one row")
        # its end holes' clearance: the slot is as wide as one hole's
        clear = s.get("wide", 0)
        check(abs(clear - 1.6) < 0.02 and abs(s["len"] - (7 * 0.9 + 1.6)) < 0.1, f"{s.get('len')} mm: the row's 6.3 mm and one clearance hole (0.6 mm and twice 0.5 mm: {clear} mm)")
        check("8 pad(s) of N1, N2, N3 +5; no signal track across it" in s.get("rest", ""), "its holes and nets: " + s.get("rest", ""))
        two = at(103)
        check(len(two) == 2 and all(abs(x["len"] - (3 * 0.9 + 1.6)) < 0.1 for x in two), f"a corridor in the middle: two slots {[x['len'] for x in two]}")
        check(len(at(99)) == 1 and "in BGA1's field" in at(99)[0]["rest"] and "1 in a BGA's field" in t, "in a BGA's field: said")
        check(not at(81), "along the board's edge: not a slot")
        check(not at(108), "the plane's own holes: not a slot")
        check(not at(124), "past the plane's outline: not a slot")
        check(not [x for x in at(114) if x["net"] == "GND"], "holes in another net's pour: not a slot in GND")
        n0 = len(got)

        err, r = mcp.tool("add_tracks", {"tracks": [{"net": "SIG", "layer": "F.Cu", "width": 0.15, "points": [[93.15, 92.5], [93.15, 97.5]]},
                                                    {"net": "N1", "layer": "F.Cu", "width": 0.15, "points": [[90, 95], [90, 97.5]]}], "force": True})
        got, t = slots(mcp)
        crossed = ["no signal track" not in x["rest"] for x in got]
        check(got[0]["y"] == 95 and got[0]["len"] < max(x["len"] for x in got) and crossed == sorted(crossed, reverse=True)
              and [x["len"] for x in got[1:]] == sorted((x["len"] for x in got[1:]), reverse=True) and ", 1 with a signal track across" in t,
              "the crossed one first, though not the longest; the others by length")
        check(not err and len(at(95)) == 1 and "; 1 signal net(s) across it on F.Cu: SIG" in at(95)[0]["rest"], "a track across it: named; one leaving its hole: not")

        err, r = mcp.tool("delete_footprints", {"refs": ["A3"]})
        mcp.tool("refill_zones")
        got, t = slots(mcp)
        check(not err and len(got) == n0 - 2, "a row taken off: its slots are gone")
        err, r = mcp.tool("undo")
        mcp.tool("refill_zones")
        got, t = slots(mcp)
        check(not err and len(at(103)) == 2 and len(got) == n0, "undo: back")

        print("[limits]")
        got, t = slots(mcp, plane_slot={"GND": 5})
        check(len(got) == 2 and {x["y"] for x in got} == {95, 99} and "warning: GND (max 5 mm): 1 plane net(s) judged, 2 slot(s) over, 1 in a BGA's field" in t and "warning: GND (In1.Cu, In2.Cu): " in t, "7 mm over 5 mm: a warning, with its row")
        got, t = slots(mcp, plane_slot={"GND": 10})
        check(not got and "info: GND (max 10 mm): 1 plane net(s) judged, all within" in t, "within 10 mm: one line")
        got, t = slots(mcp, plane_slot={"*3V3*": 3})
        check("warning: plane_slot: no plane net matches *3V3*" in t, "a glob that matches no plane: said")
        err, t = mcp.tool("audit")
        sec = re.search(r"\nplane_slot:\n(.*)", t)
        check(sec and t.count("mm long") == 1 and "The longest of these: GND" in sec.group(1) and "plane_limit" in sec.group(1), "by default one line, the longest crossed one in it")
    finally:
        mcp.close()
        server.stop()

    print("[thin copper between the holes]")
    # 1.1 mm pads and 0.5 mm clearance, 2.54 mm apart: 0.44 mm of copper left, as on the tester's board
    def points(ref, y, n, gnd):
        return (ref, (88, y), "F", [(str(i + 1), (round(i * 2.54, 4), 0), (1.1, 1.1), "GND" if i in gnd else f"{ref}{i + 1}", "", 0.7) for i in range(n)])
    pcb = os.path.join(work, "thin.kicad_pcb")
    tiny_board.write(pcb, [points("A", 90, 14, [3]), points("B", 110, 17, [8, 9]), points("C", 100, 8, [7]), points("D", 81.5, 14, []),
                           ("U1", (90, 127), "F", [("1", (0, 0), (0.6, 0.6), "SIG")])])
    server, mcp = session(pcb, "thin")
    try:
        mcp.tool("board_setup", {"copper_layers": 4, "thickness": 1.6})
        for layer in ("In1.Cu", "In2.Cu"):
            mcp.tool("zones", {"create": {"net": "GND", "layers": [layer], "rect": [80, 80, 140, 122]}})
        mcp.tool("refill_zones")
        got, t = slots(mcp)
        named = [ln for ln in t.splitlines() if "not counted: " in ln]
        print("      ", *named)
        check(not got and "no slot of 2 mm or more" in t and len(named) == 1 and "not counted: 3 row(s) of 10 mm or more" in named[0]
              and "42.74 mm" in named[0] and "plane_web 0.5" in named[0], "no slot by default, but the long rows are named, with the way to list them")
        got, t = slots(mcp, plane_web=0.5)
        at = lambda y: [x for x in got if x["y"] == y]  # noqa: E731
        print("\n".join(f"       {x}" for x in got))
        check(len(got) == 3 and "not counted" not in t, "plane_web 0.5: the three rows")
        check(len(at(90)) == 1 and abs(at(90)[0]["len"] - (13 * 2.54 + 2.1)) < 0.05 and at(90)[0]["layers"] == ["In1.Cu", "In2.Cu"], "14 points: 33 mm between the end ones, both layers")
        check(len(at(110)) == 1 and abs(at(110)[0]["len"] - (16 * 2.54 + 2.1)) < 0.05, "17 points: 41 mm")
        check("(and 1 of GND's own, thermal relief), 0.44 mm of copper left between them (17%)" in at(90)[0]["rest"]
              and "15 pad(s)" in at(110)[0]["rest"] and "(and 2 of GND's own" in at(110)[0]["rest"], "through a GND point, through two side by side; the copper left said")
        check(len(at(100)) == 1 and abs(at(100)[0]["len"] - (6 * 2.54 + 2.1)) < 0.05 and "own" not in at(100)[0]["rest"], "a GND point at the end: the row ends before it")
        check(not at(81.5), "along the board's edge: not a slot")
        got, t = slots(mcp, plane_web=0.4)
        check(not got and "not counted" not in t, "0.4 mm: less than is left, none")
        got, t = slots(mcp, plane_web=0.5, plane_slot={"GND": 20})
        check(len(got) == 2 and "warning: GND (max 20 mm): 1 plane net(s) judged, 2 slot(s) over" in t, "a limit judges them too")
        got, t = slots(mcp, plane_slot={"GND": 20})
        check(not got and "all within" in t and "not counted: 3 row(s)" in t, "a limit without plane_web: still named")
        err, t = mcp.tool("audit", {"plane_web": -1})
        check(err and "plane_web" in t, "a negative plane_web: refused")
    finally:
        mcp.close()
        server.stop()

    print("[demo boards]")
    for demo, fname, count, longest, layer, gnd in (("cm5_minima", "CM5_MINIMA_3.kicad_pcb", 29, 8.49, "In1.Cu", 4),
                                                    ("vme-wren", "vme-wren.kicad_pcb", 212, 8.09, "L2GND", 29),
                                                    ("video", "video.kicad_pcb", 305, 26.71, "In1.Cu", None)):
        dst = os.path.join(work, demo[:6])
        shutil.copytree(os.path.join(a.demos, demo), dst)
        server, mcp = session(os.path.join(dst, fname), demo[:6])
        try:
            t0 = time.time()
            got, t = slots(mcp)
            took = time.time() - t0
            head = next((ln for ln in t.splitlines() if "slot(s) of 2 mm or more" in ln), "")
            check(f"info: {count} slot(s) of 2 mm or more" in head and len(got) == count and max(x["len"] for x in got) == longest,
                  f"{demo}: {len(got)} slots, the longest {max(x['len'] for x in got) if got else 0} mm ({took:.1f} s for the audit)")
            crossed = ["no signal track" not in x["rest"] for x in got]
            check(crossed == sorted(crossed, reverse=True) and (any(crossed) or demo != "video"), f"{demo}: the {sum(crossed)} crossed ones first")
            print("      ", next((ln.strip()[:260] for ln in t.splitlines() if "not counted: " in ln), "no long rows with thin copper"))
            if gnd:
                # the independent script's measure: 2 mm between the centres farthest apart, plated holes
                def far(x):
                    p = re.search(rf"info: GND \([^)]*\): {x['len']:g} mm long, [\d.]+ mm wide, \(([\d.]+), ([\d.]+)\) to \(([\d.]+), ([\d.]+)\), {re.escape(x['rest'])}", t)
                    x0, y0, x1, y1 = map(float, p.groups())
                    return ((x1 - x0) ** 2 + (y1 - y0) ** 2) ** 0.5
                n = sum(1 for x in got if x["net"] == "GND" and layer in x["layers"] and "no net" not in x["rest"] and far(x) >= 2)
                check(n == gnd, f"{demo}: {n} GND slots on {layer} by centre distance, as the independent script")
        finally:
            mcp.close()
            server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

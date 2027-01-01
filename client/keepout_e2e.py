"""zones {keepout}: an area without tracks, vias or pour (headless).

usage: python3 -I keepout_e2e.py --build BUILD --work DIR

A tiny board, GND poured over both sides, a keepout in its middle:
  made      the fill leaves it, the list names it, all / nets / layers do not choose it
  kept      add_tracks and stitch_vias refuse what is in it, route goes round it, DRC reports a
            track that was there before
  changed   a new outline, undo, redo, remove by id: after each the fill and DRC follow (the DRC
            engine holds on to every keepout: one gone must not be used again)
  saved     read back from the file
Then the thin silkscreen lines of audit, and the names set_rules gives for a wrong one.
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402

BOX = [105, 95, 115, 115]


def fills(path):
    """points of the filled copper, per layer"""
    out = {}
    s = open(path, encoding="utf-8").read()
    for body in re.findall(r"\(filled_polygon\n(.*?)\n\t\t\)", s, re.S):
        layer = re.search(r'\(layer "([^"]+)"', body).group(1)
        out.setdefault(layer, []).extend((float(x), float(y)) for x, y in re.findall(r"\(xy ([-\d.]+) ([-\d.]+)\)", body))
    return out


def inside(points, box, tol=0.02):
    return [p for p in points if box[0] + tol < p[0] < box[2] - tol and box[1] + tol < p[1] < box[3] - tol]


def corners(points, box):
    """how many of the box's corners the copper's outline has"""
    return sum(any(abs(x - px) < 0.3 and abs(y - py) < 0.3 for px, py in points) for x in box[0::2] for y in box[1::2])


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

    pcb = os.path.join(work, "keepout.kicad_pcb")
    tiny_board.write(pcb, [
        ("U1", (100, 105), "F", [("1", (0, 0), (1, 1), "SIG"), ("2", (0, 3), (1, 1), "GND")]),
        ("U2", (120, 105), "F", [("1", (0, 0), (1, 1), "SIG"), ("2", (0, 3), (1, 1), "GND")]),
    ])
    cli, kicadd_mcp, env = binaries(a.build)
    sock = os.path.join(work, "k.sock")

    def start():
        server = Server(a.build, sock, pcb, env, os.path.join(work, "k.log"))
        check(server.start(), "api-server up")
        return server, Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)

    server, mcp = start()

    def drc():
        err, t = mcp.tool("run_drc")
        return len(re.findall(r"^[EW] allowed_items", t, re.M)), t

    def saved():
        mcp.tool("save_board")
        return fills(pcb)

    try:
        print("[made]")
        mcp.tool("zones", {"create": {"net": "GND"}})
        err, t = mcp.tool("zones", {"keepout": {"rect": BOX, "name": "ANT"}})
        print("       " + "\n       ".join(t.splitlines()))
        check(not err and t.startswith("new keepout ANT on F.Cu+B.Cu (undo takes it back)"), "made, on every copper layer")
        kid = re.search(r"^keepout (\S+) F\.Cu,B\.Cu \"ANT\": no tracks, vias, pour$", t, re.M)
        check(bool(kid), "listed in the reply, with what it forbids")
        kid = kid.group(1)
        f = saved()
        check(all(corners(f[la], BOX) == 4 and not inside(f[la], BOX) for la in ("F.Cu", "B.Cu")), "the fill keeps out of it, both sides")
        err, t = mcp.tool("zones")
        check("keepout " + kid in t and "1 copper zone(s):" in t, "the list has it, not among the pours")
        n, t = drc()
        check(n == 0, "DRC: nothing in it")

        print("[wrong calls]")
        for args, want in (({"keepout": {}}, "keepout: {rect"), ({"keepout": {"rect": [1, 2, 3]}}, "keepout: {rect"),
                           ({"keepout": {"rect": BOX, "layers": ["In7.Cu"]}}, "no copper layer In7.Cu"),
                           ({"keepout": {"rect": BOX, "forbid": ["pads"]}}, "tracks, vias, pour"),
                           ({"keepout": {"outline": [[100, 90], [110, 100], [110, 90], [100, 100]]}}, "crosses itself"),
                           ({"keepout": {"rect": [100, 90, 100, 95]}}, "rect [x0, y0, x1, y1]"),
                           ({"keepout": {"rect": BOX}, "all": True}, "nothing else in the same call"),
                           ({"ids": [kid], "clearance": 0.3}, "is a keepout")):
            err, t = mcp.tool("zones", args)
            check(err and want in t, f"{args}: {t.splitlines()[0][:110]}")

        print("[kept]")
        err, t = mcp.tool("add_tracks", {"tracks": [{"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[100, 105], [120, 105]]}]})
        check("keepout ANT" in t and "no violations" not in t, "add_tracks refuses a track through it: " + t.splitlines()[0][:120])
        err, t = mcp.tool("stitch_vias", {"at": [[110, 100]], "net": "GND"})
        check("added 0 of 1" in t, "stitch_vias refuses a via in it: " + t.splitlines()[0][:120])
        err, t = mcp.tool("stitch_vias", {"net": "GND", "spacing": 2})
        mcp.tool("save_board")
        s = open(pcb, encoding="utf-8").read()
        vias = [(float(x), float(y)) for x, y in re.findall(r"\(via\n\t\t\(at ([-\d.]+) ([-\d.]+)\)", s)]
        check(len(vias) > 20 and not inside(vias, [BOX[0] - 0.2, BOX[1] - 0.2, BOX[2] + 0.2, BOX[3] + 0.2]), f"a grid of {len(vias)} vias, none in it")
        mcp.tool("undo")
        err, t = mcp.tool("route", {"from": "U1.1", "to": "U2.1"})
        mcp.tool("save_board")
        s = open(pcb, encoding="utf-8").read()
        ends = [tuple(map(float, m)) for m in re.findall(r"\(segment\n\t\t\(start ([-\d.]+) ([-\d.]+)\)\n\t\t\(end ([-\d.]+) ([-\d.]+)\)", s)]
        cross = [e for e in ends for k in range(101) if inside([(e[0] + (e[2] - e[0]) * k / 100, e[1] + (e[3] - e[1]) * k / 100)], BOX)]
        check(not cross, f"route keeps out of it ({len(ends)} segment(s)): " + t.splitlines()[0][:110])
        n, t = drc()
        check(n == 0, "DRC: still nothing in it")
        if ends:
            mcp.tool("delete_tracks", {"nets": ["SIG"]})

        print("[changed, taken out, put back]")
        err, t = mcp.tool("zones", {"all": True, "clearance": 0.3})
        check(not err and "keepout" not in t, "all=true means the pours")
        small = [108, 98, 112, 110]
        err, t = mcp.tool("zones", {"ids": [kid], "rect": small})
        f = saved()
        check(not err and "new outline for zone keepout on 2 layers" in t and corners(f["F.Cu"], small) == 4 and corners(f["F.Cu"], BOX) == 0,
              "a new outline: " + t.splitlines()[0])
        mcp.tool("undo")
        mcp.tool("refill_zones")
        check(corners(saved()["F.Cu"], BOX) == 4, "undo: the old outline")
        for k in range(3):
            err, t = mcp.tool("zones", {"ids": [kid], "remove": True})
            f = saved()
            check(not err and "removed zone keepout on 2 layers" in t and corners(f["F.Cu"], BOX) == 0, f"removed ({k + 1}): the pour is back")
            drc()
            mcp.tool("undo")
            mcp.tool("refill_zones")
            check(corners(saved()["F.Cu"], BOX) == 4, "undo puts it back, the fill follows")
            mcp.tool("undo", {"redo": True})
            mcp.tool("refill_zones")
            n, t = drc()
            check(n == 0 and corners(saved()["F.Cu"], BOX) == 0, "redo takes it out again")
            mcp.tool("undo")
            mcp.tool("refill_zones")

        print("[a track there before]")
        mcp.tool("zones", {"ids": [kid], "remove": True})
        err, t = mcp.tool("add_tracks", {"tracks": [{"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[100, 105], [120, 105]]}]})
        check("no violations" in t, "no keepout, no objection")
        err, t = mcp.tool("zones", {"keepout": {"rect": BOX, "layers": ["F.Cu"], "forbid": ["tracks"]}})
        check("1 track(s) and 0 via(s) are in it already" in t and ": no tracks\n" in t + "\n", "said when it is made")
        n, t = drc()
        check(n == 1, "DRC reports it (the new keepout is in its rules)")
        f = saved()
        check(corners(f["B.Cu"], BOX) == 0, "only what was asked: the pour may be there")
        err, t = mcp.tool("undo")
        mcp.tool("refill_zones")
        n, t = drc()
        check(n == 0, "undone: DRC has nothing to report")
        mcp.tool("undo", {"redo": True})
        mcp.tool("refill_zones")
        n, t = drc()
        check(n == 1, "redone: DRC reports it again")

        print("[names]")
        err, t = mcp.tool("set_rules", {"constraints": {"min_drill": 0.2}})
        check(err and "min_through_drill" in t and "min_annular_width" in t, "a wrong constraint: the names there are")

        print("[thin silkscreen lines]")
        mcp.tool("pcb_shapes", {"add": [{"kind": "line", "layer": "F.SilkS", "width": w, "points": [[90, y], [95, y]]}
                                        for w, y in ((0.12, 82), (0.15, 84), (0.1, 86))]})
        err, t = mcp.tool("audit", {"sections": ["silk"]})
        check("thinner than the board's minimum stroke" not in t, "the board's default minimum (0.08): nothing")
        mcp.tool("set_rules", {"constraints": {"min_silk_text_thickness": 0.15}})
        err, t = mcp.tool("audit", {"sections": ["silk"]})
        check("2 silkscreen line(s) of 1 part(s) thinner than the board's minimum stroke 0.15 mm (the thinnest 0.1 mm)" in t,
              "minimum 0.15: the two thinner ones: " + next((ln for ln in t.splitlines() if "stroke" in ln), t[:200]))
        mcp.tool("save_board")
    finally:
        mcp.close()
        server.stop()

    print("[saved]")
    server, mcp = start()
    try:
        err, t = mcp.tool("zones")
        check("keepout " in t and ": no tracks" in t, "read back from the file")
        mcp.tool("refill_zones")
        n, t = drc()
        check(n == 1, "and still DRC's")
    finally:
        mcp.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

"""route / route_short / fanout end to end (headless).

usage: python3 -I route_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

pic_programmer (2 layers, through-hole), with a keepout added across the straight line R9.2 -> D8.2:
  route        R9's connections ripped up and routed back from the ratsnest; dry run changes
               nothing; quality numbers in the reply; a via ([x, y]) and a waypoint are where they
               were asked, the layers named in order; a start inside a pad off its centre; too wide
               to leave a pad says so; the keepout is gone round; a waypoint inside another net's
               pad fails and names it; undo takes a route back
  route_short  every track ripped up, then routed shortest first: dry run first, then for real as
               one edit; after a refill, DRC has nothing but unrouted connections; one undo
  fanout       through-hole pads are skipped, a net without a zone on the other side is warned
               once, with its pads
Tiny boards: route_short's vias not under a QFN, and off the straight line when nothing fits on
it; route through a channel along the board edge (edge clearance as DRC measures it).
StickHub (2 layers, SMD, GND on both sides):
  fanout       GND ripped up, fanned out again: vias inside the other side's GND, DRC with
               nothing but unrouted connections, one undo
"""

import argparse
import math
import os
import re
import shutil
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, check  # noqa: E402

KEEPOUT = (150.6, 76.2, 152.3, 78.8)   # across R9.2 (149.225, 77.47) -> D8.2 (153.67, 77.47)


def keepout_block(x0, y0, x1, y1):
    return f'''	(zone
		(net 0)
		(net_name "")
		(layers "F.Cu" "B.Cu")
		(uuid "{uuid.uuid4()}")
		(name "KO_TEST")
		(hatch edge 0.5)
		(connect_pads
			(clearance 0)
		)
		(min_thickness 0.25)
		(filled_areas_thickness no)
		(keepout
			(tracks not_allowed)
			(vias not_allowed)
			(pads allowed)
			(copperpour allowed)
			(footprints allowed)
		)
		(fill
			(thermal_gap 0.5)
			(thermal_bridge_width 0.5)
		)
		(polygon
			(pts
				(xy {x0} {y0}) (xy {x1} {y0}) (xy {x1} {y1}) (xy {x0} {y1})
			)
		)
	)
'''


def drc_kinds(text):
    m = re.search(r"errors: (.*)", text)
    if not m or m.group(1).strip() == "none":
        return {}
    return {k: int(n) for k, n in re.findall(r"(\w+) (\d+)", m.group(1))}


def tracks(mcp):
    err, t = mcp.tool("board_summary")
    return int(re.search(r"tracks=(\d+)", t).group(1)), int(re.search(r"vias=(\d+)", t).group(1))


def unconnected(text):
    m = re.search(r"unconnected=(\d+)", text)
    return int(m.group(1)) if m else -1


def session(a, work, demo, prepare=None):
    proj = os.path.join(work, demo)
    shutil.copytree(os.path.join(a.kicad, "demos", demo), proj)
    pcb = [os.path.join(proj, f) for f in os.listdir(proj) if f.endswith(".kicad_pcb")][0]
    if prepare:
        text = open(pcb, encoding="utf-8").read()
        open(pcb, "w", encoding="utf-8").write(prepare(text))
    sock = os.path.join(work, demo[:6] + ".sock")
    env = dict(os.environ, KICAD_RUN_FROM_BUILD_DIR="1")
    server = Server(a.build, sock, pcb, env, os.path.join(work, demo + ".log"))
    check(server.start(), f"api-server up on {demo}")
    return server, Mcp([os.path.join(a.build, "kicadd-mcp"), "--socket", sock, "--stdio"], env)


def pic(a, work):
    def add_keepout(text):
        i = text.rindex("\n)")
        return text[:i + 1] + keepout_block(*KEEPOUT) + text[i + 1:]

    server, mcp = session(a, work, "pic_programmer", add_keepout)
    try:
        print("[route]")
        err, t = mcp.tool("delete_tracks", {"refs": ["R9"]})
        base = unconnected(t)
        check(not err and base == 2, f"R9 ripped up: {base} unrouted")
        n0 = tracks(mcp)

        err, t = mcp.tool("route", {"from": "R9.1", "dry_run": True})
        check(not err and "would route" in t and tracks(mcp) == n0, "dry run: " + t.split("\n")[0][:110])

        err, t = mcp.tool("route", {"from": "R9.1"})
        m = re.search(r"routed on (\S+), ([\d.]+) mm \(([\d.]+)x the straight line\), (\d+) segment\(s\), (\d+) via\(s\), "
                      r"width ([\d.]+)(?: \([^)]*\))?, min gap ([\d.]+) to (.+)", t)
        check(not err and m and unconnected(t) == base - 1, "routed from the ratsnest: " + (t.split("\n")[0][:150]))
        check(m and float(m.group(3)) >= 1.0 and float(m.group(7)) >= 0.25 - 1e-6,
              f"quality: {m.group(3) if m else '?'}x, min gap {m.group(7) if m else '?'} mm (clearance 0.25)")

        err, t = mcp.tool("undo")
        check(not err and tracks(mcp) == n0, "undo takes the route back")

        err, t = mcp.tool("route", {"from": "R9.1", "via": [132, 74]})
        check(not err and "1 via(s)" in t, "via where asked: " + t.split("\n")[0][:120])
        check(re.search(r"routed on [FB]\.Cu -> [FB]\.Cu,", t), "the layers in order")
        err, q = mcp.tool("query_area", {"x": 132, "y": 74, "radius": 0.05, "kinds": ["via"]})
        check(re.search(r"VIA \S+ \[Net-\(Q2-C\)\] @132,74", q), "the via is at 132,74")
        mcp.tool("undo")

        # through a waypoint above the keepout: the route passes it
        err, t = mcp.tool("route", {"from": "R9.2", "to": "D8.2", "waypoints": [[151.45, 74.3]]})
        check(not err and "routed" in t, "waypoint: " + t.split("\n")[0][:120])
        err, q = mcp.tool("query_area", {"x": 151.45, "y": 74.3, "radius": 0.05, "kinds": ["track"]})
        check("[Net-(D8-A)]" in q, "a track of the net ends at the waypoint")
        mcp.tool("undo")

        # straight across is the keepout: the route goes round it
        err, t = mcp.tool("route", {"from": "R9.2", "to": "D8.2"})
        m = re.search(r"([\d.]+)x the straight line", t)
        check(not err and m and float(m.group(1)) > 1.05, "the keepout is gone round: " + t.split("\n")[0][:120])
        err, q = mcp.tool("query_area", {"x": (KEEPOUT[0] + KEEPOUT[2]) / 2, "y": (KEEPOUT[1] + KEEPOUT[3]) / 2,
                                         "radius": 1.2, "kinds": ["track"]})
        inside = []
        for tm in re.finditer(r"TRK \S+ \[Net-\(D8-A\)\] \S+ ([-\d.]+),([-\d.]+)>([-\d.]+),([-\d.]+)", q):
            x0, y0, x1, y1 = (float(v) for v in tm.groups())
            for i in range(11):
                px, py = x0 + (x1 - x0) * i / 10, y0 + (y1 - y0) * i / 10
                if KEEPOUT[0] < px < KEEPOUT[2] and KEEPOUT[1] < py < KEEPOUT[3]:
                    inside.append((px, py))
        check(not inside, f"no new track inside the keepout ({len(inside)} points)")
        mcp.tool("undo")

        # off the pad's centre: the track leaves the pad where asked
        err, t = mcp.tool("route", {"from": [149.525, 77.47], "to": "D8.2"})
        check(not err and "@149.5,77.47" in t, "a start inside the pad, off its centre: " + t.split("\n")[0][:120])
        err, q = mcp.tool("query_area", {"x": 149.525, "y": 77.47, "radius": 0.02, "kinds": ["track"]})
        check("[Net-(D8-A)]" in q, "a track starts there")
        mcp.tool("undo")

        # JP1 (a solder jumper on B.Cu, its pads 1.45 mm apart): from the ratsnest the nearest VCC
        # is a track on F.Cu; the pad that track goes to is on B.Cu too
        mcp.tool("delete_tracks", {"refs": ["JP1"]})
        err, t = mcp.tool("route", {"from": "JP1.1", "dry_run": True})
        check(not err and "-> pad Q3.3 [VCC]" in t, "the ratsnest's end on the far layer: its pad instead: "
              + t.split("\n")[0][:100])
        # too wide to leave the pad: says so
        err, t = mcp.tool("route", {"from": "JP1.1", "to": "Q3.3", "width": 2.5})
        check(err and "the way out of JP1.1 is tight at width 2.5" in t, "a way out too narrow: " + t.split("; got")[0][-120:])
        mcp.tool("undo")

        # a waypoint in the middle of another net's pad
        err, t = mcp.tool("route", {"from": "R9.2", "to": "D8.2", "waypoints": [[140.081, 70.993]]})
        check(err and "not routed" in t and "in the way" in t and "R11.1" in t, "blocked, says by what: " + t.strip()[:170])
        err, t = mcp.tool("route", {"from": "R9.1", "to": "D8.2"})
        check(err and "different nets" in t, "different nets refused")
        mcp.tool("undo")   # the rip-up

        print("[route_short]")
        err, q = mcp.tool("query_area", {"x": 150, "y": 90, "radius": 500, "kinds": ["footprint"], "limit": 500})
        refs = sorted({m.group(1) for m in re.finditer(r"^FP (\S+)", q, re.M)})
        err, t = mcp.tool("delete_tracks", {"all": True})
        err, t = mcp.tool("run_drc")
        before = drc_kinds(t).get("unconnected_items", 0)
        err, t = mcp.tool("route_short", {"refs": refs, "dry_run": True})
        m = re.search(r"dry run: (\d+) connection\(s\), shortest first, (\d+) would be routed", t)
        check(not err and m and tracks(mcp) == (0, 0), "dry run: " + t.split("\n")[0])
        err, t = mcp.tool("route_short", {"refs": refs})
        m2 = re.search(r"(\d+) connection\(s\), shortest first, (\d+) routed, (\d+) not", t)
        check(not err and m2 and m and m2.group(2) == m.group(2) and int(m2.group(2)) >= 0.9 * int(m2.group(1)),
              "routed: " + t.split("\n")[0])
        check(all("in the way" in ln or "no unrouted" in ln for ln in t.split("not routed:\n")[-1].split("\n")[:3]
                  if ln.startswith("  ") and "not routed" in ln), "the failures say what is in the way")
        err, q = mcp.tool("query_area", {"x": 150, "y": 90, "radius": 500, "kinds": ["track"], "limit": 5000})
        segs = [tuple(map(float, g)) for g in re.findall(r"^TRK \S+ \S+ \S+ (-?[\d.]+),(-?[\d.]+)>(-?[\d.]+),(-?[\d.]+)", q, re.M)]
        tiny = [g for g in segs if math.dist(g[:2], g[2:]) < 0.01]
        check(segs and not tiny, f"no near-zero track pieces (< 10 um) among {len(segs)}: {tiny[:3]}")
        mcp.tool("refill_zones")
        err, t = mcp.tool("run_drc")
        kinds = drc_kinds(t)
        other = {k: n for k, n in kinds.items() if k != "unconnected_items"}
        check(not other and kinds.get("unconnected_items", 0) < before, f"DRC after a refill: {kinds}")
        err, t = mcp.tool("undo")
        check(not err and tracks(mcp) == (0, 0), "one undo takes all of it back")
        mcp.tool("undo")   # the rip-up

        print("[fanout, through-hole]")
        err, t = mcp.tool("fanout", {"nets": ["GND", "VCC"]})
        check(re.search(r"\d+ through-hole pad\(s\) skipped", t), "through-hole pads skipped: " + t.split("\n")[1][:60])
        vcc = [ln for ln in t.splitlines() if "no copper zone of VCC" in ln]
        check(len(vcc) == 1 and "; skipped " in vcc[0], "VCC has no zone to reach: one warning, its pads: "
              + (vcc[0][:120] if vcc else t[:100]))
    finally:
        mcp.close()
        server.stop()


def stickhub(a, work):
    server, mcp = session(a, work, "stickhub")
    try:
        print("[fanout, SMD]")
        err, t = mcp.tool("run_drc")
        base = drc_kinds(t)
        err, t = mcp.tool("fanout", {"nets": ["GND"], "dry_run": True})
        check("already joined" in t, "the routed board: " + t.split("\n")[-2 if t.endswith("\n") else -1][:80])
        mcp.tool("delete_tracks", {"nets": ["GND"]})
        mcp.tool("refill_zones")
        n0 = tracks(mcp)
        err, t = mcp.tool("fanout", {"nets": ["GND"], "dry_run": True})
        check(not err and tracks(mcp) == n0, "dry run: " + t.split("\n")[0])
        err, t = mcp.tool("fanout", {"nets": ["GND"]})
        m = re.search(r"(\d+) pad\(s\), (\d+) routed", t)
        check(not err and m and int(m.group(2)) >= 40 and "refilled" in t, "fanned out: " + t.split("\n")[0])
        err, t = mcp.tool("run_drc")
        kinds = drc_kinds(t)
        other = {k: n for k, n in kinds.items() if k != "unconnected_items" and n > base.get(k, 0)}
        check(not other, f"DRC: nothing new but unrouted connections ({kinds})")
        err, t = mcp.tool("undo")
        check(not err and tracks(mcp) == n0, "one undo takes the fanout back")

        print("[query_area: pad sizes, via spots]")
        err, t = mcp.tool("query_area", {"ref": "J3", "radius": 3, "kinds": ["pad"], "limit": 100})
        row = re.search(r"PAD J3\.2 \[/U2D-\] F\.Cu @[\d.,]+ 1\.55x0\.6.*", t)
        check(row is not None, "pad rows have their size: " + (row.group(0) if row else t[:200]))
        # U1 is on the bottom, J5 on top: /U4D- needs one via near U1.11 (the design had it at 155.75,98.5)
        mcp.tool("delete_tracks", {"nets": ["/U4D-"]})
        err, t = mcp.tool("query_area", {"x": 155.28, "y": 97.4, "radius": 2.5, "via_net": "/U4D-"})
        spots = [(float(x), float(y)) for x, y in re.findall(r"@([\d.]+),([\d.]+)~", t)]
        check(not err and spots and math.dist(spots[0], (155.75, 98.5)) < 0.3,
              "via spots for /U4D- near U1.11, the first where the design has its via: " + t.split("\n")[1][:80])
        err, t = mcp.tool("query_area", {"x": 0, "y": 0, "radius": 1, "via_net": "GND"})
        check(not err and "off the board" in t, "a circle off the board says so: " + t.strip()[:90])
    finally:
        mcp.close()
        server.stop()


def qfn(a, work):
    """route_short's vias not under a QFN's body; a net name not on the board refused."""
    print("[route_short around a QFN]")
    import tiny_board
    from m5_e2e import binaries
    tiny = os.path.join(work, "qfn")
    os.makedirs(tiny)
    ring = [(str(i + 1), at, size, "") for i, (at, size) in enumerate(
        [((-4, -1.5), (0.8, 0.4)), ((-4, 1.5), (0.8, 0.4)), ((4, -1.5), (0.8, 0.4)), ((4, 1.5), (0.8, 0.4)),
         ((-1.5, -4), (0.4, 0.8)), ((1.5, -4), (0.4, 0.8)), ((-1.5, 4), (0.4, 0.8)), ((1.5, 4), (0.4, 0.8))])]
    tiny_board.write(os.path.join(tiny, "qfn.kicad_pcb"), [
        ("U9", (100, 100), "F", ring + [("9", (0, 0), (2, 2), "GND")]),
        ("R1", (88, 100), "F", [("1", (0, 0), (0.6, 0.6), "SIG")]),     # top
        ("R2", (112, 100), "B", [("1", (0, 0), (0.6, 0.6), "SIG")]),    # bottom: one via on the way
        # an LQFP-like ring with no exposed pad: its body is free for vias
        ("U8", (100, 118), "F", [(n, (dx, dy + 0), size, net) for n, (dx, dy), size, net in ring]),
        ("R3", (88, 118), "F", [("1", (0, 0), (0.6, 0.6), "SIG2")]),
        ("R4", (112, 118), "B", [("1", (0, 0), (0.6, 0.6), "SIG2")]),
    ])
    _, kicadd_mcp, env = binaries(a.build)
    sock = os.path.join(work, "qfn.sock")
    server = Server(a.build, sock, os.path.join(tiny, "qfn.kicad_pcb"), env, os.path.join(work, "qfn.log"))
    check(server.start(), "api-server up on the QFN board")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        err, t = mcp.tool("route_short", {"nets": ["SIG"]})
        print("      ", t.splitlines()[0][:120] if t else "")
        err2, n = mcp.tool("query_net", {"net": "SIG"})
        vias = [(float(x), float(y)) for x, y in re.findall(r"^VIA \S+ \[SIG\] @(-?[\d.]+),(-?[\d.]+)", n, re.M)]
        print("       vias", vias)
        check(not err and vias and all(abs(x - 100) > 4.4 or abs(y - 100) > 4.4 for x, y in vias),
              "routed with a via, none under U9's body (inside its pads)")
        err, t = mcp.tool("route_short", {"nets": ["SIG2"]})
        err2, n = mcp.tool("query_net", {"net": "SIG2"})
        vias2 = [(float(x), float(y)) for x, y in re.findall(r"^VIA \S+ \[SIG2\] @(-?[\d.]+),(-?[\d.]+)", n, re.M)]
        print("       SIG2 vias", vias2)
        check(not err and vias2 and any(abs(x - 100) < 4.4 and abs(y - 118) < 4.4 for x, y in vias2),
              "an IC with no exposed pad (an LQFP): the via may go inside its pad ring")
        mcp.tool("undo")
        mcp.tool("undo")
        err, t = mcp.tool("route_short", {"nets": ["SIG"], "allow_under_ic": True})
        err2, n = mcp.tool("query_net", {"net": "SIG"})
        vias = [(float(x), float(y)) for x, y in re.findall(r"^VIA \S+ \[SIG\] @(-?[\d.]+),(-?[\d.]+)", n, re.M)]
        print("       allow_under_ic vias", vias)
        check(not err and vias, "allow_under_ic=true: routed (the spots under U9 tried too)")
        err, t = mcp.tool("route_short", {"nets": ["SIGG"], "dry_run": True})
        check(err and "no net SIGG" in t and "(closest: SIG" in t, "a net not on the board: refused, with the close names: "
              + t.strip().splitlines()[0][:90])
    finally:
        mcp.close()
        server.stop()


def detour(a, work):
    """route_short's via off the straight line; route along the board edge keeps the edge rule."""
    print("[route_short: a via off the straight line; route along the edge]")
    import tiny_board
    from m5_e2e import binaries
    tiny = os.path.join(work, "detour")
    os.makedirs(tiny)
    tiny_board.write(os.path.join(tiny, "detour.kicad_pcb"), [
        # a top-only pad over the whole straight line R1 -> R2 (and 2.5 mm each side): no via fits on it
        ("W1", (100, 100), "F", [("1", (0, 0), (18, 5), "WALL")]),
        ("R1", (88, 100), "F", [("1", (0, 0), (0.6, 0.6), "SIG")]),
        ("R2", (112, 100), "B", [("1", (0, 0), (0.6, 0.6), "SIG")]),
        # a pad of another net on the straight leg between two waypoints (R5 -> R6)
        ("R5", (90, 125), "F", [("1", (0, 0), (0.6, 0.6), "LEG")]),
        ("R6", (100, 125), "F", [("1", (0, 0), (0.6, 0.6), "LEG")]),
        ("R7", (95, 124), "F", [("1", (0, 0), (1.0, 0.6), "WALL")]),
        # a wall across the board but for a 0.9 mm channel at the left edge (x 80): the track's
        # only way is along the edge, at the edge clearance
        ("W2", (109.95, 115), "F", [("1", (0, 0), (58.1, 4), "WALL")]),
        ("R3", (82, 108), "F", [("1", (0, 0), (0.6, 0.6), "EDGE")]),
        ("R4", (82, 122), "F", [("1", (0, 0), (0.6, 0.6), "EDGE")]),
    ])
    _, kicadd_mcp, env = binaries(a.build)
    sock = os.path.join(work, "detour.sock")
    server = Server(a.build, sock, os.path.join(tiny, "detour.kicad_pcb"), env, os.path.join(work, "detour.log"))
    check(server.start(), "api-server up on the detour board")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        err, t = mcp.tool("route_short", {"nets": ["SIG"]})
        print("      ", " | ".join(t.splitlines()[:3])[:200] if t else "")
        err2, n = mcp.tool("query_net", {"net": "SIG"})
        vias = [(float(x), float(y)) for x, y in re.findall(r"^VIA \S+ \[SIG\] @(-?[\d.]+),(-?[\d.]+)", n, re.M)]
        print("       vias", vias)
        check(not err and len(vias) == 1 and not (90.5 < vias[0][0] < 109.5 and 97 < vias[0][1] < 103),
              "routed through a via beside the blocked line (none fits on it)")
        # a via waypoint on the start pad's centre: a zero-length piece crashed the router (Run 5)
        mcp.tool("undo")
        err, t = mcp.tool("route", {"from": "R1.1", "to": "R2.1", "waypoints": [[88, 100, "B.Cu"]]})
        check(err and "on the route's start" in t, "a via on the start itself: refused, no crash: " + t.splitlines()[0][:100])
        err, t = mcp.tool("board_summary")
        check(not err, "the server still answers")
        leg = {"from": "R5.1", "to": "R6.1", "waypoints": [[93, 124], [97, 124]]}
        err, t = mcp.tool("route", dict(leg, strict=True))
        check(err and "strict: the route leaves the way through the waypoints by" in t,
              "strict: a route round a pad between two waypoints is refused: " + t.splitlines()[0][:120])
        err, t = mcp.tool("route", leg)
        st = re.search(r"leaves the way through the waypoints by ([\d.]+) mm at", t)
        check(not err and st and 0.3 < float(st.group(1)) < 1.0, "without strict: routed, the detour said: "
              + (st.group(0) if st else t.splitlines()[0][:120]))
        err, t = mcp.tool("route", {"from": "R1.1", "to": "R2.1", "waypoints": [[92, 101], [98, 101]], "dry_run": True})
        check("leaves the way" not in t, "a route that keeps to its waypoints says nothing of it")
        err, t = mcp.tool("route", {"from": "R3.1", "to": "R4.1", "layer": "F.Cu"})
        print("      ", " | ".join(t.splitlines()[:2])[:200] if t else "")
        check(not err and "not kept" not in t and "routed" in t, "route squeezed along the board edge: kept (edge measured from the line's middle)")
        err, t = mcp.tool("run_drc", {"include_warnings": False})
        check("copper_edge_clearance" not in t, "DRC: no edge clearance error: " + t.splitlines()[0][:100])
    finally:
        mcp.close()
        server.stop()



def channel(a, work):
    """auto_place among tracks: not into a channel a part fits but can't be wired from (Run 5)."""
    print("[auto_place between tracks: track_room, keepout]")
    import tiny_board
    from m5_e2e import binaries
    tiny = os.path.join(work, "channel")
    os.makedirs(tiny)
    tiny_board.write(os.path.join(tiny, "channel.kicad_pcb"), [
        # two tracks across the board (routed below), 2.2 mm apart: a 1.6 mm channel for pads
        ("A1", (84, 90), "F", [("1", (0, 0), (0.6, 0.6), "TA")]), ("A2", (106, 90), "F", [("1", (0, 0), (0.6, 0.6), "TA")]),
        ("B1", (84, 92.2), "F", [("1", (0, 0), (0.6, 0.6), "TB")]), ("B2", (106, 92.2), "F", [("1", (0, 0), (0.6, 0.6), "TB")]),
        # what C1 ties to: its best spot is in the channel
        ("Q1", (95, 86), "F", [("1", (0, 0), (0.6, 0.6), "P")]), ("Q2", (95, 96), "F", [("1", (0, 0), (0.6, 0.6), "N")]),
        # a 0603-like part, off the board to begin with
        ("C1", (120, 91), "F", [("1", (-0.8, 0), (0.9, 0.95), "P"), ("2", (0.8, 0), (0.9, 0.95), "N")]),
    ], outline=(80, 80, 110, 100))
    _, kicadd_mcp, env = binaries(a.build)
    sock = os.path.join(work, "chan.sock")
    server = Server(a.build, sock, os.path.join(tiny, "channel.kicad_pcb"), env, os.path.join(work, "channel.log"))
    check(server.start(), "api-server up on the channel board")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)

    def c1_y():
        e, t = mcp.tool("query_area", {"ref": "C1", "radius": 0.1, "kinds": ["footprint"]})
        return float(re.search(r"FP C1 \S+ @[\d.]+,([\d.]+)", t).group(1))

    try:
        for f, z in (("A1.1", "A2.1"), ("B1.1", "B2.1")):
            err, t = mcp.tool("route", {"from": f, "to": z, "layer": "F.Cu"})
            check(not err, f"track {f} -> {z}")
        err, t = mcp.tool("auto_place", {"refs": ["C1"], "track_room": 0, "spacing": 0, "silk_room": False})
        y0 = c1_y()
        # (or upright over one of the tracks: a pad in the channel all the same, one crossing fewer)
        check(not err and 89 < y0 < 93.2 and "no room for a track" in t,
              f"track_room=0: C1 into the channel (y {y0}), the tight pads said: " + " | ".join(t.splitlines()[-2:])[:200])
        mcp.tool("undo")
        err, t = mcp.tool("auto_place", {"refs": ["C1"], "spacing": 0, "silk_room": False})
        y1 = c1_y()
        check(not err and not (90 < y1 < 92.2) and "kept 0.4 mm more" in t,
              f"default: C1 not in the channel (y {y1}): " + next((l for l in t.splitlines() if "pads kept" in l), "")[:160])
        mcp.tool("undo")
        side = 1 if y1 > 92.2 else -1
        box = [80, 92.2, 110, 100] if side > 0 else [80, 80, 110, 90]
        err, t = mcp.tool("auto_place", {"refs": ["C1"], "spacing": 0, "silk_room": False, "keepout": [box]})
        y2 = c1_y()
        check(not err and not (box[1] < y2 < box[3]), f"keepout {box}: C1 elsewhere (y {y2})")
        err, t = mcp.tool("auto_place", {"refs": ["C1"], "keepout": [[1, 2, 3]]})
        check(err and "keepout" in t, "a bad keepout is refused")
    finally:
        mcp.close()
        server.stop()


def viaspots(a, work):
    """query_area via_net on pic_programmer: spots out of the keepout; a route through one breaks no rule."""
    print("[query_area via spots, a route through one]")

    def add_keepout(text):
        i = text.rindex("\n)")
        return text[:i + 1] + keepout_block(*KEEPOUT) + text[i + 1:]

    server, mcp = session(a, os.path.join(work, "vs"), "pic_programmer", add_keepout)
    try:
        mcp.tool("delete_tracks", {"refs": ["R9"]})
        mcp.tool("refill_zones")
        err, t = mcp.tool("run_drc")
        base = drc_kinds(t)
        err, n = mcp.tool("query_area", {"ref": "R9", "radius": 15, "kinds": ["pad"], "limit": 200})
        net = re.search(r"PAD R9\.2 \[([^\]]+)\]", n).group(1)
        err, t = mcp.tool("query_area", {"x": 151.5, "y": 77.5, "radius": 4, "via_net": net})
        spots = [(float(x), float(y)) for x, y in re.findall(r"@([\d.]+),([\d.]+)~", t)]
        x0, y0, x1, y1 = KEEPOUT
        check(not err and spots and not any(x0 - 0.3 < x < x1 + 0.3 and y0 - 0.3 < y < y1 + 0.3 for x, y in spots),
              f"via spots for {net}, none in the keepout: " + t.split("\n")[1][:90])
        for sp in spots:
            err, t = mcp.tool("route", {"from": "R9.2", "to": "D8.2", "via": list(sp)})
            if not err and "1 via(s)" in t:
                break
        check(not err and "1 via(s)" in t, "routed R9.2 -> D8.2 through a spot: " + t.split("\n")[0][:120])
        mcp.tool("refill_zones")
        err, t = mcp.tool("run_drc")
        kinds = drc_kinds(t)
        other = {k: n for k, n in kinds.items() if k != "unconnected_items" and n > base.get(k, 0)}
        check(not other, f"the via on the spot breaks no rule ({kinds})")
    finally:
        mcp.close()
        server.stop()

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()

    work = os.path.abspath(a.work)
    if os.path.exists(work):
        shutil.rmtree(work)
    os.makedirs(work)
    pic(a, work)
    stickhub(a, work)
    qfn(a, work)
    detour(a, work)
    channel(a, work)
    viaspots(a, work)

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

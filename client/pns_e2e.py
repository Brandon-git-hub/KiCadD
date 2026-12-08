"""route edge cases, each checked against the same invariants (headless; beta.19 R-8).

usage: python3 -I pns_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

A blank 2-layer board, parts placed by script (no hand-made fixture). Scenarios:
  t-junction     from a track's middle at right angles to a pad
  landing        from a pad to a point on a track's middle
  along          from a track's middle on along it past its end to a pad (beta.18 report 1a)
  squeeze        between two pads with a channel of width + 2 x clearance (+ 0.05)
  corner         a track inside another's 45-degree bend, the same way round
  via            F.Cu pad to B.Cu pad with a via at a chosen spot
  pour           a signal through a GND pour on its layer, refilled after

Invariants after each route (the board file before and after, saved):
  1  no new copper over a track of its net on its layer (collinear, overlapping)
  2  no new track end left open (DRC track_dangling)
  3  a new via: every track that reaches it ends at its centre
  4  DRC: no clearance, short, crossing or edge violation
  5  the length the reply gives is the new tracks' total
  6  no track or via of the board taken away
  7  no turn sharper than 90 degrees between joined new tracks
Each scenario is undone after its checks (one undo), and the board must be as before.
"""

import argparse
import math
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402

TOL = 0.001   # mm


def copper(path):
    """{uuid: item} of the board file's tracks and vias (mm)."""
    text = open(path, encoding="utf-8").read()
    out = {}
    for kind, body in re.findall(r"\n\t\((segment|via|arc)\b(.*?)\n\t\)", text, re.S):
        uid = re.search(r'\(uuid "([^"]+)"\)', body).group(1)
        net = re.search(r'\(net (?:"([^"]*)"|(\d+))\)', body)
        net = net.group(1) if net and net.group(1) is not None else (net.group(2) if net else "")
        if kind == "via":
            x, y = map(float, re.search(r"\(at ([-\d.]+) ([-\d.]+)\)", body).groups())
            size = float(re.search(r"\(size ([\d.]+)\)", body).group(1))
            out[uid] = {"kind": "via", "at": (x, y), "size": size, "net": net,
                        "layers": re.search(r"\(layers ([^)]*)\)", body).group(1).replace('"', "").split()}
        else:
            s = tuple(map(float, re.search(r"\(start ([-\d.]+) ([-\d.]+)\)", body).groups()))
            e = tuple(map(float, re.search(r"\(end ([-\d.]+) ([-\d.]+)\)", body).groups()))
            out[uid] = {"kind": kind, "a": s, "b": e, "net": net,
                        "w": float(re.search(r"\(width ([\d.]+)\)", body).group(1)),
                        "layer": re.search(r'\(layer "([^"]+)"\)', body).group(1)}
    return out


def collinear_overlap(p, q):
    """The length two straight tracks lie over each other along one line (mm), 0 if not."""
    (ax, ay), (bx, by) = p["a"], p["b"]
    dx, dy = bx - ax, by - ay
    ln = math.hypot(dx, dy)
    if ln < TOL:
        return 0.0
    for (x, y) in (q["a"], q["b"]):
        if abs((x - ax) * dy - (y - ay) * dx) / ln > TOL:   # off p's line
            return 0.0
    t = sorted(((x - ax) * dx + (y - ay) * dy) / ln for (x, y) in (q["a"], q["b"]))
    return max(0.0, min(ln, t[1]) - max(0.0, t[0]))


def turn(u, v):
    """The angle between two directions (degrees, 0 straight on)."""
    c = (u[0] * v[0] + u[1] * v[1]) / (math.hypot(*u) * math.hypot(*v))
    return math.degrees(math.acos(max(-1.0, min(1.0, c))))


class Board:
    def __init__(self, m, pcb):
        self.m, self.pcb = m, pcb

    def snap(self):
        err, t = self.m.tool("save_board", {"overwrite": True})
        if err:
            check(False, "saved: " + t.strip()[:60])
        return copper(self.pcb)

    def drc(self):
        self.m.tool("refill_zones", {})
        err, t = self.m.tool("run_drc", {"types": ["clearance", "shorting_items", "tracks_crossing", "copper_edge_clearance",
                                                   "hole_clearance", "track_dangling", "via_dangling"], "limit": 10})
        rows = [ln.strip() for ln in t.splitlines() if re.match(r"\s*[EW]\|", ln)]
        return err, rows, t


def invariants(name, board, before, after, reply, expect_layers=None):
    new = {k: v for k, v in after.items() if k not in before}
    gone = [before[k] for k in before if k not in after]
    tracks = [v for v in new.values() if v["kind"] == "segment"]
    vias = [v for v in new.values() if v["kind"] == "via"]

    # 1 no new copper over a track of its net on its layer
    over = []
    for k, t in new.items():
        if t["kind"] != "segment":
            continue
        for k2, o in after.items():
            if k2 != k and o["kind"] == "segment" and o["net"] == t["net"] and o["layer"] == t["layer"]:
                ov = max(collinear_overlap(t, o), collinear_overlap(o, t))
                if ov > 0.01:
                    over.append(f"{t['a']}>{t['b']} over {o['a']}>{o['b']} {ov:.3f} mm")
    check(not over, f"{name} 1: no new copper over its net's track" + (": " + "; ".join(sorted(set(over))[:3]) if over else ""))

    # 2 and 4: DRC (dangling, clearance, shorts, crossings, edge)
    err, rows, t = board.drc()
    check(not err and not rows, f"{name} 2/4: DRC clean (dangling, clearance, short, crossing, edge)"
          + (": " + " | ".join(rows[:3]) if rows else "") + (t.strip()[:120] if err else ""))

    # 3 a new via: the tracks that reach it end at its centre
    bad = []
    for v in vias:
        r = v["size"] / 2
        for t in tracks:
            for p in (t["a"], t["b"]):
                d = math.dist(p, v["at"])
                if d < r and d > TOL:
                    bad.append(f"{p} {d:.3f} mm off the via at {v['at']}")
    check(not bad, f"{name} 3: tracks end at the via centre ({len(vias)} via(s))" + (": " + "; ".join(bad[:3]) if bad else ""))

    # 5 the reply's length is the new tracks' total
    got = re.search(r"routed on \S+(?: -> \S+)*, ([\d.]+) mm", reply or "")
    total = sum(math.dist(t["a"], t["b"]) for t in tracks)
    check(got and abs(float(got.group(1)) - total) < 0.02,
          f"{name} 5: reply {got.group(1) if got else '?'} mm = new tracks {total:.3f} mm")

    # 6 nothing taken away
    check(not gone, f"{name} 6: no track or via taken away"
          + (": " + "; ".join(f"{g.get('a', g.get('at'))}>{g.get('b', '')} [{g['net']}]" for g in gone[:3]) if gone else ""))

    # 7 no turn sharper than 90 degrees between joined new tracks
    sharp = []
    for i, p in enumerate(tracks):
        for q in tracks[i + 1:]:
            if p["layer"] != q["layer"]:
                continue
            for pe, po in ((p["a"], p["b"]), (p["b"], p["a"])):
                for qe, qo in ((q["a"], q["b"]), (q["b"], q["a"])):
                    if math.dist(pe, qe) < TOL:
                        # the way in along p, the way out along q
                        a = turn((pe[0] - po[0], pe[1] - po[1]), (qo[0] - qe[0], qo[1] - qe[1]))
                        if a > 90 + 0.5:
                            sharp.append(f"{a:.0f} deg at {pe}")
    check(not sharp, f"{name} 7: no turn sharper than 90 degrees" + (": " + "; ".join(sharp[:3]) if sharp else ""))

    if expect_layers:
        check(expect_layers in (reply or ""), f"{name}: layers {expect_layers} said")
    return new


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()

    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    proj = make_project(a.kicad, work)
    pcb = os.path.join(proj, "blank.kicad_pcb")
    sock = os.path.join(work, "s.sock")
    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    env = dict(env, KICADD_LCSC_OFFLINE="1")
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up on the blank project")
    m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    board = Board(m, pcb)
    try:
        fps = {}
        for size in ("0805", "0402"):
            err, t = m.tool("lib_create_footprint", {"kind": "chip", "size": size})
            n = re.search(r"made (kicadd:\S+?):", t or "")
            check(not err and n, f"chip {size}: " + (t or "").strip()[:60])
            fps[size] = n.group(1) if n else ""
        mod = os.path.join(proj, "kicadd.pretty", fps["0402"].split(":")[1] + ".kicad_mod")
        pads = re.findall(r'\(pad "\d+" smd \w+\s*\(at (-?[\d.]+) -?[\d.]+(?: [\d.]+)?\)\s*\(size ([\d.]+) [\d.]+\)',
                          open(mod, encoding="utf-8").read())
        outer0402 = max(abs(float(x)) + float(w) / 2 for x, w in pads)

        def place(ref, size, x, y, nets, rotate=0, back=False):
            args = {"footprint": fps[size], "ref": ref, "x": x, "y": y, "nets": nets, "rotate": rotate}
            if back:
                args["back"] = True
            err, t = m.tool("add_footprint", args)
            check(not err, f"{ref} placed at {x},{y}" + (": " + t.strip()[:100] if err else ""))

        def pad(ref_pad):
            ref = ref_pad.split(".")[0]
            err, t = m.tool("query_net", {"ref": ref})
            row = re.search(rf"PAD {re.escape(ref_pad)} \[[^\]]*\] \S+ @([-\d.]+),([-\d.]+)", t or "")
            if not row:
                err, t = m.tool("query_area", {"ref": ref})
                row = re.search(rf"PAD {re.escape(ref_pad)} \[[^\]]*\] \S+ @([-\d.]+),([-\d.]+)", t or "")
            return (float(row.group(1)), float(row.group(2))) if row else None

        # the Default net class's width and clearance (the nets here are in it)
        import json
        pro = json.load(open(pcb[:-len("kicad_pcb")] + "kicad_pro", encoding="utf-8"))
        cls = next(c for c in pro["net_settings"]["classes"] if c["name"] == "Default")
        width, clearance = float(cls["track_width"]), float(cls["clearance"])
        print(f"  rules: width {width} mm, clearance {clearance} mm")

        # nets A (t-junction / landing / along), B (squeeze), C / D (corner), E (via), F / GND (pour)
        place("R1", "0805", 110, 108, {"1": "XA1", "2": "A"})
        place("R2", "0805", 130, 108, {"1": "A", "2": "A"})
        place("R3", "0805", 120, 116, {"1": "A", "2": "XA3"}, rotate=90)
        # the channel: R4.2's and R5.1's inner pad edges width + 2 x clearance + 0.05 apart
        gap = width + 2 * clearance + 0.05
        xc, yc = 115.0, 126.0
        # the channel is outside R4 and R5: R4's pad 2 (right) and R5's pad 1 (left) face it with
        # their outer edges, |pad x| + w / 2 from the part's centre
        r4x = xc - gap / 2 - outer0402
        r5x = xc + gap / 2 + outer0402
        place("R4", "0402", round(r4x, 4), yc, {"1": "XB4", "2": "XB4b"})
        place("R5", "0402", round(r5x, 4), yc, {"1": "XB5", "2": "XB5b"})
        place("R6", "0805", xc, yc - 6, {"1": "B", "2": "B"}, rotate=90)
        place("R7", "0805", xc, yc + 6, {"1": "B", "2": "B"}, rotate=90)
        place("R8", "0805", 140, 106, {"1": "XC8", "2": "C"})
        place("R9", "0805", 150, 114, {"1": "C", "2": "XC9"}, rotate=90)
        place("R10", "0805", 140, 108.5, {"1": "XD10", "2": "D"})
        place("R11", "0805", 148, 116, {"1": "D", "2": "XD11"}, rotate=90)
        place("R12", "0805", 140, 124, {"1": "XE12", "2": "E"})
        place("R13", "0805", 152, 130, {"1": "E", "2": "XE13"}, back=True)
        place("R14", "0805", 108, 134, {"1": "XF14", "2": "F"})
        place("R15", "0805", 126, 134, {"1": "F", "2": "GND"})

        def scenario(name, args, expect_layers=None, setup=None, along=None):
            print(f"[{name}]")
            if setup:
                for s in setup:
                    err, t = m.tool("route", s)
                    check(not err and "routed on" in (t or ""), f"{name}: set-up route {s.get('from')} -> {s.get('to')}: "
                          + (t or "").strip()[:100])
            before = board.snap()
            err, t = m.tool("route", args)
            check(not err and "routed on" in (t or ""), f"{name}: " + " ".join((t or "").split())[:220])
            if not err:
                after = board.snap()
                invariants(name, board, before, after, t, expect_layers)
                # the way along the track said: only what the route ran along, not the halves the
                # router laid again either side of its start (beta.18 report 1b)
                got = re.search(r"\(([\d.]+) mm of its way is on that track", t)
                said = float(got.group(1)) if got else 0.0
                check(along is None or abs(said - along) < 0.02, f"{name}: on the track {said} mm (expected {along})")
                m.tool("undo", {})
            check(board.snap() == before, f"{name}: undo: the board as before")
            for _ in setup or []:
                m.tool("undo", {})

        a2, b1 = pad("R1.2"), pad("R2.1")
        mid = (round((a2[0] + b1[0]) / 2, 4), a2[1]) if a2 and b1 else (120, 108)
        trackA = [{"from": "R1.2", "to": "R2.1", "layer": "F.Cu"}]
        scenario("t-junction", {"from": list(mid), "to": "R3.1", "layer": "F.Cu"}, setup=trackA, along=0)
        scenario("landing", {"from": "R3.1", "to": list(mid), "layer": "F.Cu"}, setup=trackA, along=0)
        scenario("along", {"from": list(mid), "to": "R2.2", "layer": "F.Cu"}, setup=trackA,
                 along=round(b1[0] - mid[0], 3) if b1 else 8.99)
        # from the pad of R6 nearer the channel to the one of R7 nearer it
        r6 = max(("R6.1", "R6.2"), key=lambda p: (pad(p) or (0, 0))[1])
        r7 = min(("R7.1", "R7.2"), key=lambda p: (pad(p) or (0, 1e9))[1])
        scenario("squeeze", {"from": r6, "to": r7, "layer": "F.Cu", "strict": True,
                             "waypoints": [[xc, yc - 1.5], [xc, yc + 1.5]]})
        scenario("corner", {"from": "R10.2", "to": "R11.1", "layer": "F.Cu"},
                 setup=[{"from": "R8.2", "to": "R9.1", "layer": "F.Cu"}])
        scenario("via", {"from": "R12.2", "to": "R13.1", "via": [146, 127]}, expect_layers="F.Cu -> B.Cu")

        print("[pour]")
        err, t = m.tool("zones", {"create": {"net": "GND", "layers": ["F.Cu"]}})
        check(not err, "GND pour on F.Cu: " + (t or "").strip()[:80])
        zid = re.findall(r"^\s+(\S+) GND F\.Cu", m.tool("zones", {})[1], re.M)
        if zid:
            m.tool("zones", {"ids": zid[:1], "rect": [104, 130, 132, 138]})
        m.tool("refill_zones", {})
        scenario("pour", {"from": "R14.2", "to": "R15.1", "layer": "F.Cu"})
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

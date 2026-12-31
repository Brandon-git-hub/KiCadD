"""Placements kept under a name (tool "placement", beta.30; headless).

usage: python3 -I placement_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

On KiCad's pic_programmer demo, its tracks taken off:
  numbers    the wire length is auto_place's own (measure_only); a crossing and an overlap made on purpose are counted
  restore    after moves, a flip and an auto_place: every part back at its place, angle and side, in one undo; redo
  parts      deleted since: named; added since: left; locked: left and named
  tracks     on the pads of a part it would move: refused, the net named; force goes ahead
  names      the same one replaced; unknown, two at once: refused; drop; kept over a reload
And the references of parts placed by hand, on a small board made here:
  moved      over a pad, another text or outline: move_footprints counts them; none: nothing said; none left after silk_tidy
  outlines   texts over another part's outline: silk_tidy says as many as DRC lists
  angled     auto_place takes a part at 45 degrees as it lies
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def fp(ref, x, y, pads, half, line=0.0, text=(0, 0)):
    """A footprint: pads [(number, x, y, w, h, net)], a square courtyard of half (w, h), an outline drawn on it."""
    w, h = half
    box = lambda layer, a, b: (f'(fp_rect (start {-a} {-b}) (end {a} {b}) (stroke (width 0.1) (type solid)) (fill none) (layer "{layer}") '  # noqa: E731
                               f'(uuid "{uuid.uuid4()}"))')
    return (f'(footprint "t:{ref}" (layer "F.Cu") (uuid "{uuid.uuid4()}") (at {x} {y}) '
            f'(property "Reference" "{ref}" (at {text[0]} {text[1]} 0) (layer "F.SilkS") (uuid "{uuid.uuid4()}") '
            '(effects (font (size 0.8 0.8) (thickness 0.12)))) '
            + box("F.CrtYd", w, h) + (box("F.SilkS", w - line, h - line) if line else "")
            + "".join(f'(pad "{n}" smd rect (at {px} {py}) (size {pw} {ph}) (layers "F.Cu" "F.Mask" "F.Paste") (net "{net}") '
                      f'(uuid "{uuid.uuid4()}"))' for n, px, py, pw, ph, net in pads) + ")")


def small_board(path):
    """40 x 30 mm: U1 (SOIC-like, 1.27 mm), six capacitors and three resistors in a row below."""
    so = [(str(k + 1), -2.7, -1.905 + 1.27 * k, 1.5, 0.6, n) for k, n in enumerate(["VCC", "A", "B", "GND"])]
    so += [(str(8 - k), 2.7, -1.905 + 1.27 * k, 1.5, 0.6, n) for k, n in enumerate(["VCC", "C", "D", "E"])]
    two = lambda a, b: [("1", -0.8, 0, 0.8, 0.9, a), ("2", 0.8, 0, 0.8, 0.9, b)]  # noqa: E731
    parts = [fp("U1", 112, 112, so, (3.7, 2.7), 0.2)]
    parts += [fp(f"C{k + 1}", 104 + 4 * k, 127, two("VCC", "GND"), (1.5, 0.75), 0.05, (0, 0.2)) for k in range(6)]
    parts += [fp(f"R{k + 1}", 128 + 3.4 * k, 127, two(a, b), (1.5, 0.75), 0.05, (0, 0.2)) for k, (a, b) in enumerate([("A", "Z"), ("B", "X"), ("X", "Y")])]
    with open(path, "w", encoding="utf-8") as f:
        f.write('(kicad_pcb (version 20241229) (generator "t") (general (thickness 1.6)) (paper "A4") (layers (0 "F.Cu" signal) (2 "B.Cu" signal) '
                '(5 "F.SilkS" user) (7 "B.SilkS" user) (1 "F.Mask" user) (3 "B.Mask" user) (13 "F.Paste" user) (15 "B.Paste" user) (25 "Edge.Cuts" user) '
                '(31 "F.CrtYd" user) (29 "B.CrtYd" user)) (setup (pad_to_mask_clearance 0)) ' + "".join(parts)
                + f'(gr_rect (start 100 100) (end 140 130) (stroke (width 0.1) (type solid)) (fill none) (layer "Edge.Cuts") (uuid "{uuid.uuid4()}")))')


def silk(a, env, kicadd_mcp, work):
    build = os.path.abspath(a.build)
    os.makedirs(os.path.join(work, "b"))
    pcb = os.path.join(work, "b", "b.kicad_pcb")
    small_board(pcb)
    server = Server(build, os.path.join(work, "b.sock"), pcb, env, os.path.join(work, "server_b.log"))
    check(server.start(), "api-server up on the small board")
    m = Mcp([kicadd_mcp, "--socket", os.path.join(work, "b.sock"), "--stdio"], env)

    def counted(t):
        g = re.search(r"^(\d+) reference\(s\) of the moved parts over a pad, another text or outline, or off the board: silk_tidy", t, re.M)
        return int(g.group(1)) if g else 0

    try:
        print("[auto_place round a part that is not at a right angle]")
        m.tool("move_footprints", {"parts": {"U1": {"x": 112, "y": 112, "rotation": 45}}})
        err, t = m.tool("auto_place", {"refs": [f"C{k}" for k in range(1, 7)] + ["R1", "R2", "R3"]})
        g = re.search(r"tied to an IC pin ([\d.]+) mm", t)
        drc = m.tool("run_drc")[1]
        check(not err and g and float(g.group(1)) < 4.0 and "courtyard" not in drc,
              f"its pins taken where they are (4.9 mm with its angle rounded), nothing overlaps: {g and g.group(0)}")
        m.tool("undo")
        m.tool("undo")

        print("[silk_tidy: over another part's outline]")
        m.tool("move_footprints", {"parts": {"R3": {"x": 112, "y": 114.3}, "C6": {"x": 112, "y": 109.4}}})
        err, t = m.tool("silk_tidy", {"max_move": 0, "unclear": False})
        g = re.search(r"over another part's outline: (\d+) \(DRC: silk_overlap\)", t)
        m.tool("save_board")
        out = os.path.join(work, "b", "drc.json")
        subprocess.run([os.path.join(build, "kicad", "kicad-cli"), "pcb", "drc", "--severity-all", "--format", "json", "-o", out, pcb],
                       env=dict(os.environ, KICAD_RUN_FROM_BUILD_DIR="1"), capture_output=True, check=False)
        with open(out, encoding="utf-8") as f:
            rows = [[i["description"] for i in v["items"]] for v in json.load(f)["violations"] if v["type"] == "silk_overlap"]
        texts = {d for r in rows for d in r if "Reference" in d and sum("Reference" in x for x in r) == 1}
        check(texts and g and int(g.group(1)) == len(texts), f"as many as DRC's texts over lines: {g and g.group(1)} / {sorted(texts)}")
        err, t = m.tool("silk_tidy")
        check(not err and "over another part's outline" not in t and re.search(r"-> 0\b", t), "a clearer spot found for them: " + t.splitlines()[0][:200])

        print("[the references of moved parts]")
        err, t = m.tool("move_footprints", {"parts": {"R3": {"x": 134, "y": 105}, "C6": {"x": 134, "y": 115}}})
        check(not err and counted(t) == 0, "clear of everything: nothing said: " + t.replace("\n", " | ")[:200])
        err, t = m.tool("move_footprints", {"parts": {"R3": {"x": 109.3, "y": 112.5}, "C6": {"x": 134, "y": 116}}})
        check(not err and counted(t) == 1, f"R3 set on U1's pads, C6 clear: one said: {counted(t)}")
        err, t = m.tool("move_footprints", {"parts": {"R3": {"x": 134, "y": 105}}})
        check(not err and counted(t) == 0, "and away again: nothing said")
    finally:
        m.close()
        server.stop()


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

    silk(a, env, kicadd_mcp, work)
    print("RESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

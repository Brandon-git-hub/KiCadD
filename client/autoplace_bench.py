"""M5c benchmark: auto_place a real board from scratch and compare with its human placement.

usage: python3 -I autoplace_bench.py --build BUILD --kicad KICAD_SRC --work DIR [--board demos/pic_programmer]

Copies the demo project, strips tracks/vias/zones, starts kicad-cli api-server on it, moves
every movable footprint off the board (left by its width + 50 mm), runs auto_place and reports: time, half-perimeter
wire length (human layout vs auto), parts without room, and the full DRC error kinds (only
unconnected_items is expected: nothing is routed).
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import Mcp, Server, top_level_blocks  # noqa: E402


def decoupling(pcb):
    """From the saved file, whatever pin the placer meant each cap for: cap -> the nearest IC pin of
    its supply; and each IC's supply -> its nearest cap (mm lists). A cap: C<n>, two pads, one on
    the board's largest net; an IC: U<n> / IC<n> with 4 pads or more."""
    import math
    parts, count = [], {}
    text = open(pcb, encoding="utf-8").read()
    for name, s, e in top_level_blocks(text):
        if name != "footprint":
            continue
        fp = text[s:e]
        ref = re.search(r'\(property "Reference" "([^"]*)"', fp).group(1)
        # (at x y [angle]), or this build's (transform (translate x y) (rotate a) (scale sx sy))
        old = re.search(r"\n\t\t\(at ([-\d. ]+)\)", fp)
        new = [re.search(rf"\n\t\t\t\({k} ([-\d. ]+)\)", fp) for k in ("translate", "rotate", "scale")]
        at = [float(v) for v in (old or new[0]).group(1).split()] + [float(new[1].group(1)) if new[1] and not old else 0]
        sx, sy = (float(v) for v in new[2].group(1).split()) if new[2] and not old else (1, 1)
        a = math.radians(at[2])
        pads = []
        for m in re.finditer(r"\n\t\t\(pad (.*?)\n\t\t\)", fp, re.S):
            net = re.search(r'\(net (?:\d+ )?"([^"]*)"\)', m.group(1))
            x, y = (float(v) for v in re.search(r"\(at ([-\d.]+) ([-\d.]+)", m.group(1)).groups())
            x, y = x * sx, y * sy
            if net:
                count[net.group(1)] = count.get(net.group(1), 0) + 1
                pads.append((net.group(1), at[0] + x * math.cos(a) + y * math.sin(a), at[1] - x * math.sin(a) + y * math.cos(a)))
        parts.append((ref, pads))
    ground = max(count, key=count.get)
    caps, ics = [], {}
    for ref, pads in parts:
        nets = {n for n, _, _ in pads}
        if re.match(r"C\d", ref) and len(pads) == 2 and ground in nets and len(nets) == 2:
            caps += [p for p in pads if p[0] != ground]
        elif re.match(r"(U|IC)\d", ref) and len(pads) >= 4:
            for n, x, y in pads:
                if n != ground:
                    ics.setdefault((ref, n), []).append((x, y))
    railed = {n for n, _, _ in caps}
    ics = {k: v for k, v in ics.items() if k[1] in railed}
    to_pin = [min(math.dist((x, y), q) for (r, m), qs in ics.items() if m == n for q in qs)
              for n, x, y in caps if any(k[1] == n for k in ics)]
    to_cap = [min(math.dist((x, y), q) for m, x, y in caps if m == n for q in qs) for (r, n), qs in ics.items()]
    return to_pin, to_cap


def said(values):
    return f"mean {sum(values) / len(values):.2f}, worst {max(values):.2f} mm ({len(values)})" if values else "none"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--board", default="demos/pic_programmer")
    ap.add_argument("--no-groups", action="store_true", help="ignore blocks")
    ap.add_argument("--sheets", action="store_true", help="the schematic sheets are the blocks")
    ap.add_argument("--group-weight", type=float, default=0)
    ap.add_argument("--back-decaps", action="store_true", help="decoupling caps may go to the bottom")
    ap.add_argument("--back", default="", help="parts that may go to the bottom, e.g. C*,R*")
    ap.add_argument("--fix", default="", help="reference prefixes kept where the human put them, e.g. J,H "
                    "(connectors, mounting holes: what an agent places first)")
    a = ap.parse_args()

    work = os.path.abspath(a.work)
    if os.path.exists(work):
        shutil.rmtree(work)
    src = os.path.join(a.kicad, a.board)
    proj = os.path.join(work, "proj")
    shutil.copytree(src, proj)
    pcb = next(os.path.join(proj, f) for f in os.listdir(proj) if f.endswith(".kicad_pcb"))

    text = open(pcb, encoding="utf-8").read()
    for name, s, e in reversed(top_level_blocks(text)):
        if name in ("segment", "via", "zone", "arc"):
            text = text[:s] + text[e:]
    open(pcb, "w", encoding="utf-8").write(text)

    sock = os.path.join(work, "s.sock")
    env = dict(os.environ, KICAD_RUN_FROM_BUILD_DIR="1")
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    if not server.start():
        print("server did not start")
        return 1
    mcp = Mcp([os.path.join(a.build, "kicadd-mcp"), "--socket", sock, "--stdio"], env)
    try:
        err, t = mcp.tool("board_summary")
        print(t.splitlines()[0])
        om = re.search(r"outline=([-\d.]+),[-\d.]+\.\.([-\d.]+),", t)
        off = (float(om.group(2)) - float(om.group(1)) + 50) if om else 250   # clear of the board
        off = float(os.environ.get("BENCH_OFF", off))
        err, q = mcp.tool("query_area", {"x": 0, "y": 0, "radius": 2000, "kinds": ["footprint"], "limit": 2000})
        every = [m.group(1) for m in re.finditer(r"^FP (\S+) ", q, re.M)]
        refs = [m.group(1) for m in re.finditer(r"^FP (\S+) (\S+)", q, re.M) if m.group(2).startswith("F.")
                or "top" in m.group(2).lower()]   # user layer names: top_layer, top_copper
        fix = [p for p in a.fix.split(",") if p]
        fixed = [r for r in every if re.match(r"[A-Za-z]*", r).group(0) in fix]
        if fix:
            refs = [r for r in refs if r not in fixed]
            print("kept in place:", ",".join(fix))
        blocks = {"groups": "sheets"} if a.sheets else {}
        # the human layout, measured over the same parts: wire length, mixing, decoupling distance
        err, h = mcp.tool("auto_place", {"refs": refs, "measure_only": True, **blocks})
        # the human layout's own DRC errors (besides unconnected): only new ones count against auto_place
        err, d0 = mcp.tool("run_drc", {"include_warnings": False})
        base = {k: int(n) for k, n in re.findall(r"(\w+) (\d+)", re.search(r"errors: (.*)", d0).group(1))} \
            if "errors:" in d0 else {}
        hm = re.search(r"wire length \(half-perimeter\) ([\d.]+) ->", h)
        human = float(hm.group(1)) if hm else None
        hd = re.search(r"(\d+) passive\(s\) tied to an IC pin ([\d.]+) mm", h)
        human_decaps = decoupling(pcb)
        mcp.tool("move_footprints", {"refs": refs, "dx": -off, "dy": 0})
        t0 = time.time()
        args = {"fixed": fixed} if fixed else {}
        if a.back_decaps:
            args["back_decaps"] = True
        if a.back:
            args["back"] = a.back.split(",")
        if a.no_groups:
            args["groups"] = False
        elif a.sheets:
            args["groups"] = "sheets"
        if a.group_weight:
            args["group_weight"] = a.group_weight
        err, t = mcp.tool("auto_place", args)
        dt = time.time() - t0
        m = re.search(r"wire length \(half-perimeter\) ([\d.]+) -> ([\d.]+) mm", t)
        err, d = mcp.tool("run_drc", {"include_warnings": False, "types": ["overlapping_footprints", "clearance", "shorting_items", "hole_clearance", "courtyards_overlap", "edge_clearance"]} if os.environ.get("BENCH_DRC") else {"include_warnings": False})
        kinds = re.search(r"errors: (.*)", d).group(1) if "errors:" in d else d[:100]
        print(f"{len(refs)} parts off the board, auto_place {dt:.1f} s")
        print(f"wire length: human {human} mm, auto {m.group(2) if m else '?'} mm")
        ad = re.search(r"(\d+) passive\(s\) tied to an IC pin ([\d.]+) mm", t)
        ob = re.search(r"(\d+) on the bottom side \((\d+) changed side\)", t)
        if ad:
            print(f"passives to their IC pin: human {hd.group(2) + ' mm' if hd else '?'}, "
                  f"auto {ad.group(2)} mm ({ad.group(1)} parts)"
                  + (f"; {ob.group(1)} on the bottom ({ob.group(2)} flipped)" if ob else ""))
        mcp.tool("save_board")
        decaps = decoupling(pcb)
        print("cap to an IC pin of its net: human", said(human_decaps[0]), "| auto", said(decaps[0]))
        print("IC supply to its nearest cap: human", said(human_decaps[1]), "| auto", said(decaps[1]))
        bm = re.search(r"(\d+) blocks \(([^)]*)\), (\d+) part\(s\) with their nearest neighbour in another block", t)
        hb = re.search(r"\(before (\d+)\)", h)
        if bm:
            print(f"blocks: {bm.group(1)} ({bm.group(2)}), parts whose nearest neighbour is in another block: "
                  f"human {hb.group(1) if hb else '?'}, auto {bm.group(3)}")
        print("\n".join(l for l in t.splitlines() if "no room" in l) if "no room" in t else "all placed")
        print("DRC errors:", kinds)
        if os.environ.get("BENCH_DRC"):
            print(d)
        new = {k: int(n) - base.get(k, 0) for k, n in re.findall(r"(\w+) (\d+)", kinds)
               if k != "unconnected_items" and int(n) > base.get(k, 0)}
        if base:
            print("human layout's own DRC errors:", base, "| new:", new or "none")
        ok = m and "no room" not in t and not new
        print("RESULT:", "PASS" if ok else "FAIL")
        return 0 if ok else 1
    finally:
        mcp.close()
        server.stop()


if __name__ == "__main__":
    sys.exit(main())

"""M5c benchmark: auto_place a real board from scratch and compare with its human placement.

usage: python3 -I autoplace_bench.py --build BUILD --kicad KICAD_SRC --work DIR [--board demos/pic_programmer]

Copies the demo project, strips tracks/vias/zones, starts kicad-cli api-server on it, moves
every movable footprint off the board (left by its width + 50 mm), runs auto_place and reports: time, half-perimeter
wire length (human layout vs auto), parts without room, and the full DRC error kinds (only
unconnected_items is expected: nothing is routed).

--route measures how far each placement routes instead (beta.27): route_short over the whole board from
bare copper, the same settings each time, nets that had a pour left out. Four placements:
  human   as the board came
  auto    everything placed by auto_place, no rules
  fixed   the parts of --fix (connectors, modules) where the human put them
  plan    ... and a rough floor plan: each other part of 12 pads or more in a region round its human
          place, a tenth of the board's diagonal more on each side (what an agent gives as rules.region)
with the connections that failed by why, the wire length and the decoupling distances. --runs repeats
the auto ones, each 0.02 mm more between the parts: how much the rate moves on a change that means
nothing is the noise any real improvement has to beat. --json FILE keeps the numbers.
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


def why_not(line):
    """a failed connection of route_short: what stopped it"""
    if "the way out of" in line and "is tight" in line:
        return "pad boxed in"
    if "none fits" in line and "is not on" in line:
        return "no room for a via"
    return "way blocked"


def routed(mcp, refs, skip, pcb):
    """route_short over the whole board: connections, routed, {why: [straight length, ...]}, mm of track, vias, s"""
    pads = {}
    for m in re.finditer(r"^PAD (\S+) .*?@([-\d.]+),([-\d.]+)", mcp.tool("query_area", {"x": 0, "y": 0, "radius": 2000, "kinds": ["pad"], "limit": 20000})[1], re.M):
        pads[m.group(1)] = (float(m.group(2)), float(m.group(3)))
    t0 = time.time()
    done, track, vias = 0, 0.0, 0
    while True:     # (300 connections a call: the rest after them)
        err, t = mcp.tool("route_short", {"refs": refs, "skip_nets": sorted(skip), "detail": True})
        m = re.search(r"(\d+) connection\(s\), shortest first, (\d+) routed", t)
        if err or not m or "vias not tried" in t:
            raise RuntimeError(t[:400] if "vias not tried" not in t else "the via search ran out of time (KICADD_ROUTE_SHORT_S)")
        copper = re.search(r"([\d.]+) mm of track, (\d+) via", t)
        done, track, vias = done + int(m.group(2)), track + (float(copper.group(1)) if copper else 0), vias + (int(copper.group(2)) if copper else 0)
        if int(m.group(1)) < 300 or int(m.group(2)) == 0:
            break
    part = t.split("\nnot routed:\n", 1)[1].split("\nrouted:\n", 1)[0] if "\nnot routed:\n" in t else ""
    why = {}
    for ln in re.finditer(r"^  (\S+) -> (\S+) \[.*?\]: not routed: .*$", part, re.M):
        a, b = pads.get(ln.group(1)), pads.get(ln.group(2))
        why.setdefault(why_not(ln.group(0)), []).append(round(((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2) ** 0.5, 1) if a and b else 0)
    # the track on each layer, from the file
    mcp.tool("save_board")
    layers = {}
    for m2 in re.finditer(r"\(segment\s*\(start ([-\d.]+) ([-\d.]+)\)\s*\(end ([-\d.]+) ([-\d.]+)\).*?\(layer \"([^\"]+)\"\)",
                          open(pcb, encoding="utf-8").read(), re.S):
        x0, y0, x1, y1 = (float(m2.group(k)) for k in range(1, 5))
        layers[m2.group(5)] = layers.get(m2.group(5), 0) + ((x1 - x0) ** 2 + (y1 - y0) ** 2) ** 0.5
    return {"connections": done + int(m.group(1)) - int(m.group(2)), "routed": done, "why": why, "track": track, "vias": vias,
            "back": round(layers.get("B.Cu", 0), 1),
            "seconds": round(time.time() - t0, 1)}


def compare(mcp, a, pcb, refs, fixed, off, skip, diagonal):
    """--route: the four placements, each from the stripped board on disk"""
    blocks = {"groups": "sheets"} if a.sheets else {}
    area = mcp.tool("query_area", {"x": 0, "y": 0, "radius": 2000, "kinds": ["footprint", "pad"], "limit": 20000})[1]
    where = {m.group(1): (float(m.group(2)), float(m.group(3))) for m in re.finditer(r"^FP (\S+) .*?@([-\d.]+),([-\d.]+)", area, re.M)}
    box, count = {}, {}
    for m in re.finditer(r"^PAD (\S+)\.\S* .*?@([-\d.]+),([-\d.]+) ([\d.]+)x([\d.]+)", area, re.M):
        x, y, r = float(m.group(2)), float(m.group(3)), max(float(m.group(4)), float(m.group(5))) / 2
        b = box.get(m.group(1), (x, y, x, y))
        box[m.group(1)] = (min(b[0], x - r), min(b[1], y - r), max(b[2], x + r), max(b[3], y + r))
        count[m.group(1)] = count.get(m.group(1), 0) + 1
    more = diagonal / 10
    big = [r for r in refs if r not in fixed and count.get(r, 0) >= 12]
    plan = {r: [round(box[r][0] - more, 2), round(box[r][1] - more, 2), round(box[r][2] + more, 2), round(box[r][3] + more, 2)] for r in big}
    every = sorted(where)
    print(f"{len(refs)} parts on the top, fixed: {len(fixed)}, in the plan: {', '.join(big) or 'none'}; nets with a pour, not routed: {len(skip)}")
    bare = open(pcb, encoding="utf-8").read()
    out = {"board": a.board, "parts": len(refs), "plan": big, "runs": []}
    for kind in a.kinds.split(","):
        for run in range(1 if kind == "human" else a.runs):
            open(pcb, "w", encoding="utf-8").write(bare)
            err, t = mcp.tool("project", {"reload": True, "discard": True})
            if err:
                raise RuntimeError(t[:300])
            row = {"kind": kind}
            if kind == "human":
                err, t = mcp.tool("auto_place", {"refs": refs, "measure_only": True, **blocks})
                row["wire"] = float(re.search(r"\(half-perimeter\) ([\d.]+)", t).group(1))
            else:
                moved = [r for r in refs if kind == "auto" or r not in fixed]
                mcp.tool("move_footprints", {"refs": moved, "dx": -off, "dy": 0})
                more_args = json.loads(a.args)
                # (no time limit: what the clock cuts off depends on the machine's load)
                args = {**blocks, "time_limit": -1, **more_args, "spacing": round(more_args.get("spacing", 0.25) + 0.02 * run, 2), **({} if kind == "auto" else {"fixed": fixed})}
                if kind == "plan" and plan:
                    args["rules"] = {"region": plan}
                t0 = time.time()
                err, t = mcp.tool("auto_place", args)
                row["place_s"] = round(time.time() - t0, 1)
                m = re.search(r"wire length \(half-perimeter\) [\d.]+ -> ([\d.]+) mm", t)
                if not m:
                    raise RuntimeError(t[:400])
                row["wire"] = float(m.group(1))
                row["no_room"] = next((ln.strip()[:160] for ln in t.splitlines() if "no room" in ln), "")
            err, t = mcp.tool("save_board")
            if err:
                raise RuntimeError(t[:300])
            to_pin, to_cap = decoupling(pcb)
            if to_pin or to_cap:
                row["decap"] = round(sum(to_pin) / len(to_pin), 2) if to_pin else None
                row["supply"] = round(sum(to_cap) / len(to_cap), 2) if to_cap else None
            row.update(routed(mcp, every, skip, pcb))
            row["rate"] = round(100 * row["routed"] / row["connections"], 1)
            out["runs"].append(row)
            print(f"{kind:6} {row['rate']:5.1f}% ({row['routed']}/{row['connections']}), wire {row['wire']:.0f} mm, decap {row.get('decap')} / {row.get('supply')} mm, "
                  f"track {row['track']:.0f} mm (back {row['back']:.0f}), {row['vias']} vias, place {row.get('place_s', 0)} s, route {row['seconds']} s; "
                  + (", ".join(f"{k} {len(v)} (median {sorted(v)[len(v) // 2]:.0f} mm)" for k, v in sorted(row["why"].items())) or "all routed")
                  + (f"; {row['no_room']}" if row.get("no_room") else ""), flush=True)
    if a.json:
        json.dump(out, open(a.json, "w", encoding="utf-8"), indent=1)
    return 0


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
    ap.add_argument("--route", action="store_true", help="how far each placement routes (see above)")
    ap.add_argument("--runs", type=int, default=3, help="--route: each auto placement this often")
    ap.add_argument("--kinds", default="human,auto,fixed,plan", help="--route: only these")
    ap.add_argument("--args", default="{}", help="--route: more auto_place arguments (JSON), e.g. '{\"escape_room\": 3}'")
    ap.add_argument("--pour", default="", help="--route: nets to count as poured as well (a board whose zones are gone), e.g. GND")
    ap.add_argument("--json", help="--route: the numbers to this file")
    a = ap.parse_args()

    work = os.path.abspath(a.work)
    if os.path.exists(work):
        shutil.rmtree(work)
    src = os.path.join(a.kicad, a.board)
    proj = os.path.join(work, "proj")
    shutil.copytree(src, proj)
    pcb = next(os.path.join(proj, f) for f in os.listdir(proj) if f.endswith(".kicad_pcb"))

    text = open(pcb, encoding="utf-8").read()
    poured = {n for n in a.pour.split(",") if n}   # nets with a pour of their own (not a teardrop)
    for name, s, e in reversed(top_level_blocks(text)):
        if name == "zone" and "(teardrop" not in text[s:e]:
            m = re.search(r'\(net_name "([^"]+)"\)', text[s:e]) or re.search(r'\(net "([^"]+)"\)', text[s:e])
            poured |= {m.group(1)} if m else set()
        if name in ("segment", "via", "zone", "arc"):
            text = text[:s] + text[e:]
    open(pcb, "w", encoding="utf-8").write(text)

    sock = os.path.join(work, "s.sock")
    env = dict(os.environ, KICAD_RUN_FROM_BUILD_DIR="1", KICADD_ROUTE_SHORT_S="3600")
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    if not server.start():
        print("server did not start")
        return 1
    mcp = Mcp([os.path.join(a.build, "kicadd-mcp"), "--socket", sock, "--stdio", "--timeout-ms", "3600000"], env)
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
        top = set(refs)
        fix = [p for p in a.fix.split(",") if p]
        fixed = [r for r in every if re.match(r"[A-Za-z]*", r).group(0) in fix]
        if fix:
            refs = [r for r in refs if r not in fixed]
            print("kept in place:", ",".join(fix))
        if a.route:
            om = re.search(r"outline=([-\d.]+),([-\d.]+)\.\.([-\d.]+),([-\d.]+)mm", t)
            x0, y0, x1, y1 = (float(v) for v in om.groups())
            return compare(mcp, a, pcb, [r for r in every if r in refs or r in fixed and r in top], fixed, off, poured, ((x1 - x0) ** 2 + (y1 - y0) ** 2) ** 0.5)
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

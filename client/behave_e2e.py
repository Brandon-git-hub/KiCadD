"""Defaults and behaviour (headless): beta.15 batches 3 and 4.

usage: python3 -I behave_e2e.py --build BUILD --demos DEMOS_DIR --work DIR

  poured     route_short leaves a net with a copper zone that came in through refs (listed),
             routes it when named or include_poured; skip_nets globs
  vias       stitch_vias at: one via at each point (no grid), what it lands on said; one on a
             pad of another net refused; undo; route's lone-via error points there
  new        project new: the outline centred on the sheet clear of the title block, on whole mm;
             one too big for A4 on A3
  rename     project rename: the files under the new name, the old ones gone, reopened; refused
             when a file of that name is there
  sch_move   a wire dragged along becomes an L (no diagonal), the nets stay; sch_delete dangling
             leaves a wire teed into another's middle alone, and a run with both ends free that
             joins two pins through wires teed into it
  silk       silk_tidy counts the references nearer another part than their own; placed again
             (all=true) none is
  block      auto_place region rule "block:X" keeps that block's parts in the box; an unknown
             block is refused, naming the blocks
  mouth      audit mouth: which way each connector opens, its front against the edge; a
             connector moved in is a warning with mouth_edge_mm; "opening unknown" for headers
  lcsc       lcsc_search: no part has every keyword: each word's count, relaxed (dropped "...")
"""

import argparse
import os
import re
import shutil
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def unrouted(m):
    err, t = m.tool("board_summary", {})
    g = re.search(r"unconnected=(\d+)", t)
    return int(g.group(1)) if g else -1


def wires(path):
    t = open(path, encoding="utf-8").read()
    return [tuple(float(v) for v in w) for w in
            re.findall(r"\(wire\s*\(pts\s*\(xy ([\d.\-]+) ([\d.\-]+)\)\s*\(xy ([\d.\-]+) ([\d.\-]+)\)", t)]


def netlist(m):
    err, t = m.tool("sch_netlist", {})
    return {ln.split(":")[0]: set(ln.split(":")[1].split()) for ln in t.splitlines()[1:] if ":" in ln
            and not ln.startswith(("unconnected", "no-connect"))}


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
        print("[poured]")
        err, t = m.tool("query_net", {"net": "GND"})
        part = next(r for r in re.findall(r"\b(C\d+)\.\d+\b", t))
        err, t = m.tool("delete_tracks", {"refs": [part]})
        check(not err, f"tracks of {part} deleted: " + t.splitlines()[0][:80])
        err, t = m.tool("route_short", {"refs": [part], "dry_run": True})
        check("skipped (poured" in t and "GND (B.Cu)" in t, "GND left to its zone, said: "
              + next((ln for ln in t.splitlines() if "skipped" in ln), t[:120]))
        err, t2 = m.tool("route_short", {"refs": [part], "dry_run": True, "include_poured": True})
        check("skipped (poured" not in t2, "include_poured: not skipped")
        err, t3 = m.tool("route_short", {"refs": [part], "nets": ["GND"], "dry_run": True})
        check("skipped (poured" not in t3, "named in nets: not skipped")
        others = [n for n in re.findall(r"\[([^\]]+)\]", t) if n != "GND"]
        if others:
            err, t4 = m.tool("route_short", {"refs": [part], "dry_run": True, "skip_nets": [others[0][:2] + "*"]})
            check("skipped (skip_nets)" in t4, "skip_nets glob: " + next((ln for ln in t4.splitlines() if "skip_nets" in ln), t4[:100]))
        m.tool("undo", {})

        print("[vias]")
        err, t = m.tool("query_area", {"x": 150, "y": 100, "radius": 30, "via_net": "GND"})
        spot = re.search(r"@(-?[\d.]+),(-?[\d.]+)", t)
        check(spot is not None, "a free GND via spot: " + t.splitlines()[0][:80] if t else "")
        x, y = float(spot.group(1)), float(spot.group(2))
        u0 = unrouted(m)
        err, t = m.tool("stitch_vias", {"at": [x, y]})
        check(err and "net" in t, "at without net: refused")
        err, t = m.tool("stitch_vias", {"at": [[x, y]], "net": "GND", "dry_run": True})
        check(not err and t.startswith("would add 1 of 1 GND via"), "dry_run: " + t.splitlines()[0][:80])
        err, t = m.tool("stitch_vias", {"at": [[x, y]], "net": "GND"})
        check(not err and t.startswith("added 1 of 1 GND via") and "zone B.Cu" in t,
              "one via at the spot, on the GND zone: " + " | ".join(t.splitlines()[:2])[:140])
        err, t = m.tool("query_area", {"x": x, "y": y, "radius": 0.05, "kinds": ["via"]})
        check("VIA" in t.upper() and "GND" in t, "the via is there")
        err, t = m.tool("query_area", {"ref": "U1", "radius": 10, "kinds": ["pad"]})
        pad = re.search(r"PAD U1\.\d+ \[(?!GND)[^\]]*\] \S+ @(-?[\d.]+),(-?[\d.]+)", t)
        check(pad is not None, "a pad of U1 on another net")   # (radius 0.1 found only its GND pin: skipped until beta.26)
        if pad:
            err, t = m.tool("stitch_vias", {"at": [float(pad.group(1)), float(pad.group(2))], "net": "GND"})
            check("added 0 of 1" in t and "not placed" in t, "on another net's pad: not placed: "
                  + next((ln.strip() for ln in t.splitlines() if "not placed" in ln), t)[:120])
        err, t = m.tool("undo", {})
        check(not err and unrouted(m) == u0, "undo takes the via back: " + t.strip()[:60])

        print("[silk]")
        err, t = m.tool("silk_tidy", {"dry_run": True})
        g = re.search(r"nearer another part than their own: (\d+) -> (\d+)", t)
        check(not err and g and int(g.group(1)) > 0, "counted: " + (g.group(0) if g else t[:120]))
        check(not err and g and int(g.group(2)) <= int(g.group(1)) and "with a problem" in t, "placed again only where that is clearer")
        err, t0 = m.tool("silk_tidy", {"dry_run": True, "unclear": False})
        g = re.search(r"nearer another part than their own: (\d+) -> (\d+)", t0)
        check(not err and "clearer there" not in t0, "unclear=false: only listed: " + (g.group(0) if g else t0[:120]))
        # one reference carried 9 mm off its part: too far, brought back; far_heights says what is far
        fp = re.search(r"^  (R\d+|C\d+) reference", t0, re.M).group(1)
        w = ""
        for at in ([0, -9], [9, 0], [-9, 0], [0, 9], [12, 0], [-12, 0], [0, 14], [0, -14]):     # a free spot that far off
            m.tool("pcb_set_fields", {"parts": {fp: {"Reference": {"at": at}}}})
            err, w = m.tool("silk_tidy", {"refs": [fp], "dry_run": True, "unclear": False})
            if "a problem 0 -> 0" in w:
                break
            m.tool("undo", {})
        check("too far from their part: 1 -> 1" in w, fp + " carried off: listed: " + w.replace("\n", " | ")[:260])
        err, w = m.tool("silk_tidy", {"refs": [fp], "dry_run": True, "unclear": False, "far_heights": 40})
        check(not err and "too far" not in w, "far_heights=40: not far")
        err, w = m.tool("batch", {"steps": [{"tool": "silk_tidy", "args": {"refs": [fp], "dry_run": True, "unclear": False}}]})
        check("unclear whose: 1 nearer another part, 1 far from their own" in w, "said in a batch as well: " + w.splitlines()[-1][:200])
        err, w = m.tool("silk_tidy", {"refs": [fp], "dry_run": True})
        check(re.search(r"would move 1 text.*", w) and "clearer there" in w, "brought back: " + w.replace("\n", " | ")[:260])
        m.tool("undo", {})
        refs = re.findall(r"^  (\S+) reference: [\d.]+ mm from \S+, [\d.]+ mm from its own$", t0, re.M)
        err, t = m.tool("silk_tidy", {"refs": refs, "all": True, "dry_run": True})
        g = re.search(r"nearer another part than their own: (\d+) -> (\d+)", t)
        check(not err and (g is None or int(g.group(2)) < int(g.group(1))),
              f"placed again ({len(refs)} asked): " + (g.group(0) if g else "none left"))

        print("[block]")
        box = [180, 100, 230, 135]
        err, t = m.tool("auto_place", {"refs": ["R1", "R2", "R3", "R4"], "groups": {"X": ["R1", "R2"], "Y": ["R3", "R4"]},
                                       "rules": {"region": {"block:X": box}}, "force": True})
        check(not err and "placed" in t, "auto_place with a block region: " + t.splitlines()[0][:100])
        for r in ("R1", "R2"):
            err, q = m.tool("query_area", {"ref": r, "radius": 0.1, "kinds": ["footprint"]})
            at = re.search(r"@(-?[\d.]+),(-?[\d.]+)", q)
            check(at and box[0] < float(at.group(1)) < box[2] and box[1] < float(at.group(2)) < box[3],
                  f"{r} of block X in the box: " + (at.group(0) if at else q[:80]))
        err, t = m.tool("auto_place", {"refs": ["R1"], "groups": {"X": ["R1"], "Y": ["R3"]},
                                       "rules": {"region": {"block:Q": box}}})
        check(err and 'no block "Q"' in t and "X" in t, "unknown block refused: " + t.splitlines()[0][:100])
        m.tool("undo", {})

        print("[mouth]")
        err, t = m.tool("audit", {"sections": ["mouth"]})
        check(not err and re.search(r"J1 opens left \(.*?\): its front [\d.]+ mm past the board edge", t),
              "J1 (DB9) opens left, over the edge: " + next((ln.strip() for ln in t.splitlines() if "J1" in ln), t[:120]))
        check("opening unknown" in t and "P1" in t, "headers: opening unknown, named")
        m.tool("move_footprints", {"refs": ["J1"], "dx": 25})
        err, t = m.tool("audit", {"sections": ["mouth"], "mouth_edge_mm": 2})
        ln = next((ln.strip() for ln in t.splitlines() if "J1 opens" in ln), t[:120])
        check(ln.startswith("warning:") and "mm from the board edge (over 2)" in ln, "moved in: " + ln[:140])
        m.tool("undo", {})

        print("[corners]")
        x, y = 150, 200       # clear of the board
        def corner(dx, pts, w=0.3):
            return {"net": "GND", "layer": "F.Cu", "width": w, "points": [[x + dx + px, y + py] for px, py in pts]}
        base = m.tool("audit", {"sections": ["track_angle"]})[1]
        err, t = m.tool("add_tracks", {"force": True, "tracks": [
            corner(0, [[0, 0], [5, 0], [0, 5]]),              # 45 degrees: the only one
            corner(10, [[0, 0], [5, 0], [5, 5]]),             # 90
            corner(20, [[0, 0], [5, 0], [8, 3]]),             # 135
            corner(30, [[0, 0], [5, 0], [4.9, 0.1]])]})       # 45, a leg shorter than the track is wide
        print("      ", t.splitlines()[0][:150])
        err2, t = m.tool("audit", {"sections": ["track_angle"]})
        ln = next((ln.strip() for ln in t.splitlines() if "corner(s)" in ln), t[-200:])
        check(not err and "corner" not in base and ln.startswith("info: 1 corner(s) under 90 degrees") and "45 deg at (155, 200)" in ln,
              "track_angle: the 45 degree corner once, not 90 / 135 / one buried in the copper: " + ln[:170])
        m.tool("undo", {})

        print("[connector]")
        err, t = m.tool("add_footprint", {"lcsc": "C22467594", "ref": "J9", "x": 120, "y": 42})
        check(not err, "an edge-launch SMA (courtyard stops at its pads): " + t.splitlines()[0][:90])
        err, t = m.tool("audit", {"sections": ["mouth"], "mouth_refs": ["J9"]})
        check(re.search(r"J9 opens \w+ \(its 3D model\)", t), "its mouth from the 3D model: "
              + next((ln.strip() for ln in t.splitlines() if "J9" in ln), t[-120:]))
        # the same on the back, and with the model turned a quarter: the back's frame is mirrored top to
        # bottom, so what opens down in front opens up there
        pretty = os.path.join(proj, "lcsc.pretty")
        src = next(f for f in os.listdir(pretty) if "A-SMA-KE" in f)
        mod = open(os.path.join(pretty, src), encoding="utf-8").read()
        k = mod.index("(rotate", mod.index("(model "))
        xyz = re.compile(r"\(xyz ([-\d.]+) ([-\d.]+) ([-\d.]+)\)").search(mod, k)
        turned = mod[:xyz.start()] + f"(xyz {xyz[1]} {xyz[2]} {float(xyz[3]) + 90:g})" + mod[xyz.end():]
        open(os.path.join(pretty, "TURNED.kicad_mod"), "w", encoding="utf-8").write(
            turned.replace(f'"{src[:-10]}"', '"TURNED"', 1))
        ways = {}
        for ref, name, back in (("J11", src[:-10], True), ("J12", "TURNED", False), ("J13", "TURNED", True)):
            err, t = m.tool("add_footprint", {"footprint": "LCSC:" + name, "ref": ref, "x": 150, "y": 60, "back": back})
            err2, t = m.tool("audit", {"sections": ["mouth"], "mouth_refs": [ref]})
            ways[ref] = (re.search(ref + r" opens (\w+) \(its 3D model\)", t) or [0, "?"])[1]
            m.tool("undo", {})
        check(ways["J11"] in ("left", "right") and {ways["J12"], ways["J13"]} == {"up", "down"},
              f"on the back: read from the 3D model too, mirrored: {ways}")
        os.remove(os.path.join(pretty, "TURNED.kicad_mod"))
        err, t = m.tool("add_footprint", {"lcsc": "C160404", "ref": "J14", "x": 150, "y": 60})
        err2, t = m.tool("audit", {"sections": ["mouth"], "mouth_refs": ["J14"], "mouth_edge_mm": 0.1})
        check(not err and "a guess from the pads alone" in t and "J14 " in t and "J14 opens" not in t and "0 warning(s)" in t,
              "a JST SH, from its pads only: said as a guess, not measured: "
              + next((ln.strip() for ln in t.splitlines() if "J14" in ln), t[-150:])[:150])
        m.tool("undo", {})
        err, t = m.tool("auto_place", {"refs": ["J9"], "rules": {"edge": {"J9": "top"}}, "force": True})
        check(not err and "J9: opens over the board's top edge" in t and "3D model" in t,
              "edge rule: turned to open over it: " + next((ln.strip() for ln in t.splitlines() if "J9:" in ln), t[:120]))
        err, t = m.tool("add_footprint", {"lcsc": "C496550", "ref": "J10", "x": 150, "y": 42})
        mod = open(os.path.join(proj, "lcsc.pretty", "SMA-SMD_BWSMA-KE-P001.kicad_mod"), encoding="utf-8").read()
        check(not err and "Edge.Cuts" not in mod and '"PCB Edge"' in mod,
              "an EasyEDA footprint's board-edge line: on Dwgs.User with a PCB Edge text, not Edge.Cuts")
        err, t = m.tool("board_summary", {})
        check("outline=73.6" in t, "the board outline intact: " + next((w for w in t.split() if w.startswith("outline=")), "?"))
        err, t = m.tool("audit", {"sections": ["mouth"], "mouth_refs": ["J10"]})
        check("J10 opens right (its footprint's edge line)" in t, "its mouth from that line: "
              + next((ln.strip() for ln in t.splitlines() if "J10" in ln), t[-120:]))
        # the project's own edit of an LCSC symbol survives a fetch of the same part
        lib = os.path.join(proj, "lcsc.kicad_sym")
        text = open(lib, encoding="utf-8").read()
        i = text.find('(symbol "A-SMA-KE-13.5A"')
        j = text.find('(name "', i)
        k = text.find('"', j + 7)
        old_name = text[j + 7:k]
        open(lib, "w", encoding="utf-8").write(text[:j + 7] + "EDITED" + text[k:])
        err, t = m.tool("lcsc_fetch", {"lcsc": "C22467594"})
        check(not err and "kept the symbol LCSC:A-SMA-KE-13.5A" in t and "EDITED" in open(lib, encoding="utf-8").read(),
              "lcsc.kicad_sym edited: kept, said: " + (re.search(r"kept the symbol[^;\n]*", t) or re.search(r".{0,90}$", t)).group(0)[:90])
        err, t = m.tool("lcsc_fetch", {"lcsc": "C22467594", "refresh": True})
        check(not err and "EDITED" not in open(lib, encoding="utf-8").read(), f"refresh=true replaces it (pin {old_name!r} again)")
        m.tool("undo", {}); m.tool("undo", {}); m.tool("undo", {})

        print("[names]")
        err, t = m.tool("pcb_shapes", {"add": [{"text": "S", "at": [130, 70], "layer": "F.SilkS"}]})
        check(not err and "F.Silkscreen" in t, "pcb_text layer F.SilkS: " + t.splitlines()[0][:60])
        m.tool("undo", {})
        err, t = m.tool("pcb_set_fields", {"refs": ["C*"], "set": {"silk": "ref_only"}})
        check(not err and "nothing changed" in t, "a pattern, nothing to change: said, no history entry: " + t.strip()[:60])
        err, t = m.tool("pcb_set_fields", {"refs": ["C*"], "set": {"silk": "value_only"}})
        n = re.search(r"set fields of (\d+) footprint", t)
        check(not err and n and int(n.group(1)) > 1, "refs [\"C*\"]: " + t.strip()[:60])
        err, t = m.tool("undo", {})
        check(not err and t.startswith("undid: set fields"), "undo takes it back: " + t.splitlines()[0][:60])
        m.tool("sch_disconnect", {"pins": ["D8.2"]})
        err, t = m.tool("sch_connect", {"nets": {"LEDTEST": ["D8.A"]}})
        check(not err and "1 pin(s) connected" in t, "sch_connect by pin name (D8.A): " + t.strip()[:80])
        check(any(k.endswith("LEDTEST") and "D8.2" in v for k, v in netlist(m).items()), "D8's pin 2 (A) on LEDTEST")

        print("[lcsc]")
        err, t = m.tool("lcsc_search", {"keyword": "AMS1117 3.3 zzzq", "live": 0})
        check(not err and '"zzzq" 0' in t and 'dropped "zzzq"' in t and "C6186 BASIC" in t,
              "relaxed: " + next((ln.strip() for ln in t.splitlines() if "relaxed" in ln or "every word" in ln), t[:120]))
        err, t = m.tool("lcsc_search", {"keyword": "banana socket 4mm", "live": 0})
        check(not err and "relaxed: dropped" in t, "every word matches alone, not together: "
              + next((ln.strip() for ln in t.splitlines() if "every word" in ln), t[:120]))

        print("[new]")
        fresh = os.path.join(work, "fresh")
        err, t = m.tool("project", {"new": {"path": fresh, "outline": [50, 40]}, "discard": True})
        check(not err and "centred above the title block" in t, "new: " + next((ln for ln in t.splitlines() if "outline" in ln), t)[:120])
        pcb = open(os.path.join(fresh, "fresh.kicad_pcb"), encoding="utf-8").read()
        check(re.search(r"\(start 124 68\)|\(xy 124 68\)", pcb) and '(paper "A4")' in pcb,
              "50 x 40 at (124, 68) on A4 (frame centre above the title block, whole mm)")
        big = os.path.join(work, "big")
        err, t = m.tool("project", {"new": {"path": big, "outline": [300, 200]}, "discard": True})
        pcb = open(os.path.join(big, "big.kicad_pcb"), encoding="utf-8").read()
        check(not err and "A3" in t and '(paper "A3")' in pcb, "300 x 200: on an A3 sheet: "
              + next((ln for ln in t.splitlines() if "outline" in ln), t)[:120])

        print("[rename]")
        err, t = m.tool("project", {"open": os.path.join(fresh, "fresh.kicad_pcb"), "discard": True})
        err, t = m.tool("pcb_shapes", {"add": [{"text": "X", "at": [130, 70]}]})
        err, t = m.tool("project", {"rename": "fresh2"})
        names = sorted(os.listdir(fresh))
        check(not err and "renamed fresh -> fresh2" in t, "rename: " + t.splitlines()[0][:120])
        check("fresh2.kicad_pro" in names and "fresh2.kicad_pcb" in names and "fresh2.kicad_sch" in names
              and not any(n.startswith("fresh.") for n in names), f"files renamed: {names}")
        check("file=fresh2.kicad_pcb" in t, "reopened under the new name")
        pro = open(os.path.join(fresh, "fresh2.kicad_pro"), encoding="utf-8").read()
        check('"filename": "fresh2.kicad_pro"' in pro, "the .kicad_pro's own name in it")
        check('"X"' in open(os.path.join(fresh, "fresh2.kicad_pcb"), encoding="utf-8").read(),
              "saved before the rename (the unsaved text is in the file)")
        open(os.path.join(fresh, "taken.kicad_sch"), "w", encoding="utf-8").write("")
        err, t = m.tool("project", {"rename": "taken"})
        check(err and "taken.kicad_sch is there already" in t and os.path.exists(os.path.join(fresh, "fresh2.kicad_pcb")),
              "rename onto an existing file: refused, nothing changed")

        print("[sch_move]")
        ecc = os.path.join(work, "ecc83")
        shutil.copytree(os.path.join(a.demos, "ecc83"), ecc)
        err, t = m.tool("project", {"open": os.path.join(ecc, "ecc83-pp.kicad_pcb"), "discard": True})
        refs = []
        for x, y in ((25.4, 25.4), (76.2, 25.4), (25.4, 63.5)):
            err, t = m.tool("sch_add_part", {"lib_id": "ecc83-pp:R", "value": "1k", "x": x, "y": y})
            refs.append(t.split()[1])
        ra, rb, rc = refs
        err, t = m.tool("sch_connect", {"nets": {"NA": [ra + ".2", rb + ".1"]}})
        pins = {}
        for r in (rb, rc):
            err, t = m.tool("sch_part", {"ref": r})
            pins[r] = {n: (float(px), float(py)) for n, px, py in re.findall(r"^\s+(\S+) .*?@(-?[\d.]+),(-?[\d.]+)", t, re.M)}
        p, q = pins[rc]["1"], pins[rb]["2"]
        err, t = m.tool("sch_wire", {"points": [list(p), [p[0], q[1] + 7.62], [q[0], q[1] + 7.62], list(q)]})
        check(not err, "a real wire " + rc + ".1 -> " + rb + ".2")
        before = netlist(m)
        err, t = m.tool("sch_move", {"ref": rc, "dx": 7.62, "dy": 5.08})
        check(not err and "an L through" in t, "the dragged wire becomes an L: "
              + next((ln.strip() for ln in t.splitlines() if "wire to" in ln), t)[:120])
        check(netlist(m) == before, "nets unchanged")
        m.tool("sch_save", {})
        diag = [w for w in wires(os.path.join(ecc, "ecc83-pp.kicad_sch")) if w[0] != w[2] and w[1] != w[3]]
        check(not diag, f"no diagonal wire in the file {diag[:2]}")
        err, t = m.tool("sch_move", {"ref": ra, "dx": 2.54})
        check(not err and "wire(s) dragged" not in t, "a part with only stubs: they move with it, nothing dragged")
        # a T: a loose branch hanging off a wire's middle; dangling takes the branch, not the wire
        err, t = m.tool("sch_wire", {"points": [[q[0], q[1] + 7.62], [q[0] + 12.7, q[1] + 7.62]]})
        err, t = m.tool("sch_delete", {"dangling": True})
        check(not err and netlist(m) == before, "sch_delete dangling: nets unchanged (" + t.strip()[:60] + ")")
        # a run with both ends free, joining two pins only through wires teed into its middle (as
        # a merge on save leaves it; sch_wire would split it): dangling keeps it
        pa, pc = {}, {}
        for r, d in ((ra, pa), (rc, pc)):
            err, t = m.tool("sch_part", {"ref": r})
            d.update({n: (float(px), float(py)) for n, px, py in re.findall(r"^\s+(\S+) .*?@(-?[\d.]+),(-?[\d.]+)", t, re.M)})
        a1, c2 = pa["1"], pc["2"]
        far_y = 127.0
        sch = os.path.join(ecc, "ecc83-pp.kicad_sch")
        m.tool("sch_save", {})
        w = lambda x1, y1, x2, y2: (f'\t(wire (pts (xy {x1} {y1}) (xy {x2} {y2})) (stroke (width 0) (type default)) '
                                    f'(uuid "{uuid.uuid4()}"))\n')
        lo, hi = min(a1[0], c2[0]) - 5.08, max(a1[0], c2[0]) + 5.08
        text = open(sch, encoding="utf-8").read().rstrip()
        assert text.endswith(")")
        text = text[:-1] + w(lo, far_y, hi, far_y) + w(a1[0], a1[1], a1[0], far_y) + w(c2[0], c2[1], c2[0], far_y) + ")\n"
        open(sch, "w", encoding="utf-8").write(text)
        err, t = m.tool("project", {"reload": True})
        nets = netlist(m)
        joined = [n for n, pins in nets.items() if ra + ".1" in pins and rc + ".2" in pins]
        check(not err and joined, f"{ra}.1 and {rc}.2 joined only through a run teed in its middle: {joined}")
        err, t = m.tool("sch_delete", {"dangling": True})
        check(not err and netlist(m) == nets, "dangling keeps that run: nets unchanged (" + t.strip()[:60] + ")")
        # runs with both ends free, written into the file: one through a part's pin in its middle, one
        # with a label on its middle (both kept: they carry a connection), one on nothing (deleted)
        err, t = m.tool("sch_add_part", {"lib_id": "ecc83-pp:R", "value": "1k", "x": 127.0, "y": 25.4})
        rd = t.split()[1]
        err, t = m.tool("sch_part", {"ref": rd})
        d1 = {n: (float(px), float(py)) for n, px, py in re.findall(r"^\s+(\S+) .*?@(-?[\d.]+),(-?[\d.]+)", t, re.M)}["1"]
        m.tool("sch_save", {})
        lbl = (f'\t(label "TEE_LBL" (at 157.48 152.4 0) (effects (font (size 1.27 1.27)) (justify left bottom)) '
               f'(uuid "{uuid.uuid4()}"))\n')
        through_pin = (d1[0] - 5.08, d1[1], d1[0] + 5.08, d1[1])
        under_label = (152.4, 152.4, 162.56, 152.4)
        on_nothing = (152.4, 165.1, 162.56, 165.1)
        text = open(sch, encoding="utf-8").read().rstrip()
        # and a label on nothing (ERC label_dangling: deleted, beta.19 R-13)
        orphan = (f'\t(label "ORPHAN_LBL" (at 177.8 177.8 0) (effects (font (size 1.27 1.27)) (justify left bottom)) '
                  f'(uuid "{uuid.uuid4()}"))\n')
        text = text[:-1] + w(*through_pin) + w(*under_label) + w(*on_nothing) + lbl + orphan + ")\n"
        open(sch, "w", encoding="utf-8").write(text)
        err, t = m.tool("project", {"reload": True})
        nets = netlist(m)
        err, t = m.tool("sch_delete", {"dangling": True})
        check(not err and "1 wire(s)" in t and "1 label(s) on nothing" in t and netlist(m) == nets,
              "dangling: one run and the label on nothing deleted, nets unchanged (" + t.strip()[:80] + ")")
        m.tool("sch_save", {})
        saved = open(sch, encoding="utf-8").read()
        check("ORPHAN_LBL" not in saved and "TEE_LBL" in saved, "the label on nothing gone, the one on a wire kept")
        left = wires(sch)
        check(through_pin in left, f"the run through {rd}.1 in its middle kept")
        check(under_label in left, "the run with a label on its middle kept")
        check(on_nothing not in left, "the run on nothing deleted")
        # run_erc first (as an agent does): its markers sit on the loose ends, they join nothing
        # (beta.19: 0 deleted)
        loose = on_nothing   # free again
        err, t = m.tool("sch_wire", {"points": [[loose[0], loose[1]], [loose[2], loose[3]]]})
        err, t = m.tool("run_erc", {})
        check("wire_dangling" in t, "ERC reports the loose wire: " + " ".join(t.split())[:200])
        err, t = m.tool("sch_delete", {"dangling": True})
        check(not err and "1 wire(s)" in t, "after run_erc: the loose wire deleted (" + t.strip()[:60] + ")")
        m.tool("sch_save", {})
        check(loose not in wires(sch), "and gone from the file")
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

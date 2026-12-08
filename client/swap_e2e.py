"""A footprint swapped by sync_pcb, and files changed on disk behind KiCad's back (headless).

usage: python3 -I swap_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

Blank project (m5_e2e's), R1 on kicadd:R_1206 with a track of another net running between its pads:
  * swap   the schematic puts R1 on R_0805; sync_pcb update_footprints dry run says the change and no
           'Do not place' (the old footprint is not an extra variant one); the real run keeps the
           fields' layout (Value on the silkscreen, 1.2 mm) and says the track now shorts the smaller pads
  * disk   the .kicad_pcb / .kicad_sch edited outside after KiCad read them: save_board and sch_save
           refuse and say why; overwrite=true saves
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402


def pad_inner_edge(mod):
    """|x| of the inner edge of a two-pad chip footprint's pads (mm), from its .kicad_mod."""
    text = open(mod, encoding="utf-8").read()
    pads = re.findall(r'\(pad "\d+" smd \w+\s*\(at (-?[\d.]+) -?[\d.]+(?: [\d.]+)?\)\s*\(size ([\d.]+) [\d.]+\)', text)
    return min(abs(float(x)) - float(w) / 2 for x, w in pads)


def pad_center(mod, number):
    """x (mm) of a pad's centre in a footprint, from its .kicad_mod."""
    m = re.search(r'\(pad "%s" smd \w+\s*\(at (-?[\d.]+)' % number, open(mod, encoding="utf-8").read())
    return float(m.group(1))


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
    sch = os.path.join(proj, "blank.kicad_sch")
    sock = os.path.join(work, "s.sock")
    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    env = dict(env, KICADD_LCSC_OFFLINE="1")
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up on the blank project")
    m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        print("[setup]")
        names = {}
        for size in ("1206", "0805"):
            err, t = m.tool("lib_create_footprint", {"kind": "chip", "size": size})
            n = re.search(r"made (kicadd:\S+?):", t or "")
            check(not err and n, f"chip {size}: " + (t or "").strip()[:80])
            names[size] = n.group(1) if n else f"kicadd:R_{size}"
        e12 = pad_inner_edge(os.path.join(proj, "kicadd.pretty", names["1206"].split(":")[1] + ".kicad_mod"))
        e08 = pad_inner_edge(os.path.join(proj, "kicadd.pretty", names["0805"].split(":")[1] + ".kicad_mod"))
        # a 0.25 mm track 0.4 mm clear of the 1206's pad edge lies on the 0805's pad
        off = round(e12 - 0.125 - 0.4, 3)
        check(off + 0.125 > e08, f"pad inner edges: 1206 {e12:.3f} mm, 0805 {e08:.3f} mm; track at {off} mm")

        for ref, x, y in (("R1", 50.8, 50.8), ("R2", 76.2, 50.8), ("R3", 101.6, 50.8)):
            err, t = m.tool("sch_add_part", {"lib_id": "Device:R", "value": "10k", "ref": ref, "x": x, "y": y,
                                             "footprint": names["1206"]})
            check(not err, t.splitlines()[0][:80] if t else "sch_add_part " + ref)
        err, t = m.tool("sch_connect", {"nets": {"A": ["R1.1"], "B": ["R1.2"], "C": ["R2.2", "R3.2"],
                                                 "D": ["R2.1"], "E": ["R3.1"]}})
        check(not err, "wired: " + t[:60])
        err, t = m.tool("sync_pcb", {})
        check(not err, "first sync: " + t.splitlines()[0][:100])
        # R1 across x at (130, 120); R2 above, R3 below, their pad 2 on x = 130 + off
        x = 130 + off
        p2 = pad_center(os.path.join(proj, "kicadd.pretty", names["1206"].split(":")[1] + ".kicad_mod"), "2")
        err, t = m.tool("move_footprints", {"parts": {"R1": {"x": 130, "y": 120, "rotation": 0},
                                                      "R2": {"x": x - p2, "y": 110, "rotation": 0},
                                                      "R3": {"x": x - p2, "y": 130, "rotation": 0}}})
        check(not err, "placed")
        err, t = m.tool("pcb_set_fields", {"refs": ["R1"], "set": {"silk": "value_only"}})
        check(not err, "R1: only the value on the silkscreen: " + t.strip()[:80])
        err, t = m.tool("pcb_set_fields", {"parts": {"R1": {"Value": {"size": 1.2, "at": [0, 2.5]}}}})
        check(not err, "R1's value 1.2 mm, 2.5 mm below: " + t.strip()[:80])

        # R2.2 to R3.2 straight down x = 130 + off, between R1's pads
        err, t = m.tool("route", {"from": "R2.2", "to": "R3.2", "waypoints": [[x, 115], [x, 125]], "strict": True})
        check(not err, "C routed between R1's pads: " + t.strip()[:160])
        err, t = m.tool("run_drc", {})
        check("SHORT" not in t and "CLEARANCE" not in t, "DRC before: no short or clearance error: " + t.strip()[:160])
        m.tool("save_board", {})

        print("[swap]")
        err, t = m.tool("sch_set_fields", {"parts": {"R1": {"Footprint": names["0805"]}}})
        check(not err, "schematic: R1 on " + names["0805"])
        err, t = m.tool("sync_pcb", {"update_footprints": True, "dry_run": True})
        print("   ", "\n    ".join(t.splitlines()[:8]))
        check(not err and "R1" in t and ("R_0805" in t or names["0805"] in t), "dry run: R1 would change footprint")
        check("Do not place" not in t, "dry run: no 'Do not place' line (R1 is not DNP)")
        line = next((ln.strip() for ln in t.splitlines() if "after the footprint swaps" in ln), "")
        check("tried in place, not applied" in line and ("SHORT" in t or "CLEARANCE" in t),
              "dry run: the track would hit R1's smaller pads, said before the swap: " + (line or "(not said)"))
        err, t = m.tool("board_diff", {})
        check(not err and t.startswith("no changes against "), "dry run: the board unchanged: " + t.strip()[:120])
        err, t = m.tool("sync_pcb", {"update_footprints": True})
        print("   ", "\n    ".join(t.splitlines()[:12]))
        check(not err and "footprint(s) changed:" in t, "R1 swapped")
        check("Do not place" not in t, "no 'Do not place' line in the real run either")
        check("swapped parts' drc:" in t and ("SHORT" in t or "CLEARANCE" in t),
              "the swap says the track now hits R1's smaller pads: "
              + next((ln.strip() for ln in t.splitlines() if "swapped parts'" in ln), "(not said)"))
        m.tool("save_board", {})
        board = open(pcb, encoding="utf-8").read()
        i = board.find('"Reference" "R1"')
        r1 = board[board.rfind("(footprint ", 0, i):board.find("\n\t(footprint ", i)] if i >= 0 else ""
        check("R_0805" in r1.split("\n")[0] or names["0805"].split(":")[1] in r1[:200], "the board has R1 on the 0805")
        v = re.search(r'\(property "Value" "[^"]*"(.*?)\n\t\t\)', r1, re.S)
        check(v and '(layer "F.SilkS")' in v.group(1) and "(size 1.2 1.2)" in v.group(1) and "(at 0 2.5" in v.group(1)
              and "(hide yes)" not in v.group(1),
              "R1's value still on the silkscreen, 1.2 mm, 2.5 mm below: " + (v.group(1)[:160].replace("\n", " ") if v else r1[:160]))
        r = re.search(r'\(property "Reference" "R1"(.*?)\n\t\t\)', r1, re.S)
        check(r and '(layer "F.SilkS")' not in r.group(1), "R1's reference still off the silkscreen")

        print("[swap back: a clean dry run says so]")
        # beta.18 report 4: a dry run without violations said nothing about the drc
        m.tool("sch_set_fields", {"parts": {"R1": {"Footprint": names["1206"]}}})
        err, t = m.tool("sync_pcb", {"update_footprints": True, "dry_run": True})
        line = next((ln.strip() for ln in t.splitlines() if "after the footprint swaps" in ln), "")
        check(not err and "R1 tried in place, not applied): drc: clean" in line,
              "dry run, back to the 1206: drc clean, said: " + (line or "(not said)"))

        print("[swap to a footprint not in the libraries]")
        # beta.18 report 5b: the failed swap left R1 an 'extra' footprint, made 'Do not place'
        # (said in the dry run, done in a real one)
        m.tool("sch_set_fields", {"parts": {"R1": {"Footprint": "Nolib:R_none"}}})
        err, t = m.tool("sync_pcb", {"update_footprints": True, "dry_run": True})
        check("not found" in t and "Do not place" not in t,
              "dry run: not found, no 'Do not place': " + " | ".join(ln.strip() for ln in t.splitlines()[:6])[:240])
        err, t = m.tool("sync_pcb", {"update_footprints": True})
        check("not found" in t and "Do not place" not in t,
              "real run: not found, no 'Do not place': " + " | ".join(ln.strip() for ln in t.splitlines()[:6])[:240])
        m.tool("save_board", {})
        board = open(pcb, encoding="utf-8").read()
        i = board.find('"Reference" "R1"')
        r1 = board[board.rfind("(footprint ", 0, i):board.find("\n\t(footprint ", i)] if i >= 0 else ""
        attr = re.search(r"\(attr [^)]*\)", r1)
        check(r1 and "R_0805" in r1[:300] and (not attr or "dnp" not in attr.group(0)),
              "the board: R1 still the 0805, not 'Do not place': " + (attr.group(0) if attr else "(no attr)"))
        m.tool("sch_set_fields", {"parts": {"R1": {"Footprint": names["0805"]}}})

        print("[disk: the board edited outside]")
        with open(pcb, "a", encoding="utf-8") as f:
            f.write("\n")
        m.tool("move_footprints", {"parts": {"R3": {"x": x, "y": 133}}})
        err, t = m.tool("save_board", {})
        check(err and "changed on disk" in t, "save_board refused: " + t.strip()[:160])
        check(open(pcb, encoding="utf-8").read().endswith(")\n\n"), "the file is as edited outside")
        err, t = m.tool("save_board", {"overwrite": True})
        check(not err, "overwrite=true saves: " + t.strip()[:80])
        err, t = m.tool("save_board", {})
        check(not err, "and the next save is fine (the file is KiCad's again)")

        print("[disk: the schematic edited outside]")
        err, t = m.tool("sch_save", {})
        check(not err, "sch_save: " + t.strip()[:80])
        text = open(sch, encoding="utf-8").read()
        open(sch, "w", encoding="utf-8").write(text.replace('(paper "A4")', '(paper "A3")', 1))
        m.tool("sch_set_fields", {"parts": {"R2": {"Value": "22k"}}})
        err, t = m.tool("sch_save", {})
        check(err and "changed on disk" in t and "blank.kicad_sch" in t, "sch_save refused: " + t.strip()[:160])
        check('(paper "A3")' in open(sch, encoding="utf-8").read(), "the file is as edited outside")
        err, t = m.tool("sch_save", {"overwrite": True})
        check(not err and "22k" in open(sch, encoding="utf-8").read(), "overwrite=true saves the open schematic")
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

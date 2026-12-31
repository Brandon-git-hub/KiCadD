"""What agents got wrong or stumbled over in real sessions (beta.30, headless; no network, no caches).

usage: python3 -I agent_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

  no KiCad     a first call before launch_kicad: said at once, naming launch_kicad
  quoted keys  {"\\"+24V\\"": ...} or {"'+24V'": ...} (an agent that quotes the keys that are no plain word), as sent by
               it to sch_connect, set_rules, audit, auto_place and inside batch: read without the
               quotes, said once; given both ways: refused
  power        a generated power symbol is the project library's (kicadd:GND in kicadd.kicad_sym):
               run_erc finds no lib_symbol_mismatch / lib_symbol_issues; a part of that name there
               already is left alone
  protection   audit knows a TVS by its series (SM712) and by the parts index's class
  polarity     sch_part marks the pin a plus sign is drawn at
  arguments    lcsc_search tolerance "1%", route_short all / skip_nets alone, run_drc warnings,
               run_erc include_warnings, zones outline with settings (one undo step),
               lib_create_symbol manufacturer / mfr_part
  islands      the unrouted count after a refill has the pour's cut-off islands (as DRC has them);
               stitch_vias joins or lists an unconnected island too small for the usual grid
"""

import argparse
import os
import re
import shutil
import sqlite3
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bjt_e2e  # noqa: E402
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402

NOTE = "quotes inside the name"


def q(name, mark='"'):
    return mark + name + mark


def index_with(path, rows):
    """The synthetic parts index of bjt_e2e with (lcsc, subcategory, mfr, description) added."""
    bjt_e2e.make_index(path)
    db = sqlite3.connect(path)
    for n, sub, mfr, desc in rows:
        db.execute("INSERT INTO parts(lcsc, category, subcategory, mfr, package, manufacturer, basic, preferred, stock, description) "
                   "VALUES(?,?,?,?,'SOT-23','TEST',0,0,100,?)", (n, "Circuit Protection" if sub else "", sub, mfr, desc))
    db.execute("INSERT INTO fts(fts) VALUES('rebuild')")
    db.commit()
    db.close()


def schematic(a, work, env):
    proj = make_project(a.kicad, work)
    # a part named VCC in the project's own library: no power symbol, not to be used as one
    sock = os.path.join(work, "s.sock")
    kicadd_mcp = binaries(os.path.abspath(a.build))[1]

    print("[no KiCad yet]")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    t0 = time.time()
    err, t = mcp.tool("sch_summary")
    check(err and "launch_kicad" in t and time.time() - t0 < 1.5, "said at once (%.1f s): %s" % (time.time() - t0, t[:110]))

    server = Server(a.build, sock, os.path.join(proj, "blank.kicad_pcb"), env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up")
    try:
        err, t = mcp.tool("sch_summary")
        check(not err, "the same kicadd-mcp works once KiCad is up: " + t.splitlines()[0][:80])

        print("[parts]")
        two = [{"number": "1", "name": "1"}, {"number": "2", "name": "2"}]
        for name, extra in (("VCC", {}), ("TERM_SCREW", {"reference": "J"}), ("SM712", {"reference": "D"}),
                            ("XQ99", {"reference": "D", "lcsc": "C900001"}), ("XQ98", {"reference": "D", "lcsc": "C900002"}),
                            ("RES", {"reference": "R", "manufacturer": "UNI-ROYAL", "mfr_part": "0603WAF1002T5E"})):
            err, t = mcp.tool("lib_create_symbol", {"name": name, "pins": two, **extra})
            check(not err, "lib_create_symbol " + name + ": " + t.splitlines()[0][:70])
        for i, (ref, lib) in enumerate((("J1", "TERM_SCREW"), ("J2", "TERM_SCREW"), ("J3", "TERM_SCREW"), ("D1", "SM712"), ("D2", "XQ99"),
                                        ("D3", "XQ98"), ("R1", "RES"), ("R2", "RES"))):
            err, t = mcp.tool("sch_add_part", {"lib_id": "kicadd:" + lib, "ref": ref, "x": 50.8 + 25.4 * (i % 4), "y": 50.8 + 38.1 * (i // 4)})
            check(not err and t.startswith("added " + ref), t.splitlines()[0][:80])
        err, t = mcp.tool("sch_part", {"ref": "R1"})
        check("0603WAF1002T5E" in t and "UNI-ROYAL" in t, "manufacturer / mfr_part: the symbol's fields")

        print("[quoted keys: sch_connect]")
        err, t = mcp.tool("sch_connect", {"nets": {q("+24V"): ["J1.1", "R1.1"], "GND": ["J1.2", "R1.2"], "RS485_A": ["J2.1", "D1.1"],
                                                    "RS485_B": ["J2.2", "D1.2"], "SIG_A": ["J3.1", "D2.1"], "SIG_B": ["J3.2", "D3.1"],
                                                    q("+3V3", "'"): ["R2.1", "D2.2", "D3.2"], "VCC": ["R2.2"]},
                                           "power": ["GND", "+24V", "+3V3", "VCC"]})
        check(not err and t.startswith("16 pin(s) connected"), "sch_connect: " + t[:60])
        check(t.count(NOTE) == 1 and "2 key(s)" in t, "said once: " + t.splitlines()[-1][:120])
        err, t = mcp.tool("sch_netlist", {})
        check('"' not in t and "'" not in t and "\n+24V: J1.1 R1.1" in t and "\n+3V3: " in t, "the nets are +24V and +3V3")
        err, t = mcp.tool("sch_connect", {"nets": {q("+24V"): ["J1.1"], "+24V": ["R1.1"]}})
        check(err and "given twice" in t, "both ways in one call: refused: " + t[:100])

        print("[power symbols]")
        lib = open(os.path.join(proj, "kicadd.kicad_sym"), encoding="utf-8").read()
        names = re.findall(r'\n\t\(symbol "([^"]+)"', lib)
        check({"GND", "+24V", "+3V3", "VCC", "VCC_2"} <= set(names), "in the project library: " + " ".join(names))
        err, t = mcp.tool("sch_add_part", {"lib_id": "power:PWR_FLAG", "x": 152.4, "y": 101.6})
        check(not err and t.startswith("added #FLG"), "power:PWR_FLAG: " + t.splitlines()[0][:80])
        err, t = mcp.tool("run_erc", {"include_warnings": True})
        check(not err and "lib_symbol" not in t, "run_erc (include_warnings): no lib_symbol_mismatch / _issues: " + t.splitlines()[0])
        err, t2 = mcp.tool("run_erc", {"warnings": True})
        check(t == t2, "the same as warnings")
        err, t = mcp.tool("sch_save")
        sch = open(os.path.join(proj, "blank.kicad_sch"), encoding="utf-8").read()
        check(not err and '(lib_id "kicadd:GND")' in sch and '(lib_id "power:' not in sch, "saved as kicadd:GND")
        check("kicadd.kicad_sym" in open(os.path.join(proj, "sym-lib-table"), encoding="utf-8").read(), "the library is in sym-lib-table")

        print("[audit: protection by series and by the index]")
        err, t = mcp.tool("audit", {})
        esd = "\n".join(l for l in t.splitlines() if "without a TVS" in l)
        check("RS485" not in esd, "SM712 known by its series: " + (esd[:160] or "nothing listed"))
        check("SIG_A" not in esd, "a part of the index's TVS / ESD class counts")
        check("SIG_B" in esd, "one of another class does not: " + esd[:160])

        print("[polarity]")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:C_Polarized", "ref": "C1", "x": 203.2, "y": 50.8, "rotation": 90})
        if err:   # (the test library of this KiCad has none)
            sym = os.path.join(proj, "Pol.kicad_sym")
            open(sym, "w", encoding="utf-8").write(
                '(kicad_symbol_lib (version 20241209) (generator "t") (generator_version "9.0") (symbol "CP" (in_bom yes) (on_board yes) '
                '(property "Reference" "C" (at 0 5 0)) (property "Value" "CP" (at 0 -5 0)) (property "Footprint" "" (at 0 0 0)) '
                '(property "Datasheet" "" (at 0 0 0)) (symbol "CP_0_1" '
                '(polyline (pts (xy -2.286 1.27) (xy -1.27 1.27)) (stroke (width 0.254) (type solid)) (fill (type none))) '
                '(polyline (pts (xy -1.778 1.778) (xy -1.778 0.762)) (stroke (width 0.254) (type solid)) (fill (type none))) '
                '(pin passive line (at -5.08 0 0) (length 2.54) (name "1") (number "1")) '
                '(pin passive line (at 5.08 0 180) (length 2.54) (name "2") (number "2")))))\n')
            mcp.tool("lib_register", {"path": sym, "name": "Pol"})
            err, t = mcp.tool("sch_add_part", {"lib_id": "Pol:CP", "ref": "C1", "x": 203.2, "y": 50.8, "rotation": 90})
        err, t = mcp.tool("sch_part", {"ref": "C1"})
        check(not err and re.search(r"^\s+1 \(\+\) passive", t, re.M) and re.search(r"^\s+2 \(-\) passive", t, re.M),
              "the pin at the plus sign: " + " | ".join(t.splitlines()[-2:]))
        err, t = mcp.tool("sch_part", {"ref": "R1"})
        check("(+)" not in t, "none on a part without one")

        print("[tolerance]")
        for v, ok in (("1%", True), ("±5 %", True), (1, True), ("tight", False)):
            err, t = mcp.tool("lcsc_search", {"category": "resistor", "value": "10k", "tolerance": v})
            check(("tolerance:" not in t) == ok, "tolerance %r: %s" % (v, t.splitlines()[0][:90]))

        err, t = mcp.tool("undo", {"target": "schematic"})
        check(not err, "undo: " + t.splitlines()[0][:80])
    finally:
        mcp.close()
        server.stop()


def board(a, work, env):
    pcb = os.path.join(work, "t.kicad_pcb")
    # a GND pour on F.Cu walled in around U1.1 (tracks of other nets, below); two loose nets
    ring = [("%d" % (10 + i), (dx, dy), (w, h), "WALL") for i, (dx, dy, w, h) in enumerate(
        ((0, -1.05, 2.4, 0.3), (0, 1.05, 2.4, 0.3), (-1.05, 0, 0.3, 2.4), (1.05, 0, 0.3, 2.4)))]
    tiny_board.write(pcb, [("U1", (90, 90), "F", [("1", (0, 0), (0.4, 0.4), "GND")] + ring),
                           ("J1", (130, 120), "F", [("1", (0, 0), (2, 2), "GND", "", 1.0), ("2", (4, 0), (2, 2), "/A", "", 1.0),
                                                     ("3", (4, -4), (2, 2), "/B", "", 1.0)]),
                           ("R1", (120, 100), "F", [("1", (-0.8, 0), (0.8, 0.9), "/A"), ("2", (0.8, 0), (0.8, 0.9), "/B")])])
    sock = os.path.join(work, "b.sock")
    server = Server(a.build, sock, pcb, env, os.path.join(work, "board.log"))
    check(server.start(), "api-server up on the small board")
    mcp = Mcp([server.mcp, "--socket", sock, "--stdio"], env)
    try:
        print("[quoted keys: set_rules, batch, audit, auto_place]")
        err, t = mcp.tool("set_rules", {"classes": {"Power": {"track_width": 0.5}}, "assign": {q("/A"): "Power"}})
        check(not err and t.count(NOTE) == 1 and re.search(r'assign "?/A"? -> Power: 1 net', t), "set_rules assign: 1 net: " + t[:140].replace("\n", " | "))
        err, t = mcp.tool("batch", {"steps": [{"tool": "set_rules", "args": {"assign": {q("/B"): "Power"}}}, {"tool": "board_summary", "args": {}}]})
        rules = mcp.tool("set_rules", {})[1]
        check(not err and t.count(NOTE) == 1 and '"/B"' not in rules and re.search(r"/B\b.*Power", rules), "the same inside batch, said once")
        err, t = mcp.tool("audit", {"currents": {q("/A"): 1, "/B": 1}, "voltages": {q("/A"): 24}})
        check(not err and "no net" not in t and t.count(NOTE) == 1, "audit currents / voltages: the nets are found")
        err, t = mcp.tool("auto_place", {"refs": ["R1"], "rules": {"region": {q("R1"): [110, 95, 125, 108]}}})
        check(NOTE in t and '\\"R1' not in t.split(NOTE)[0], "auto_place rules.region: " + t.splitlines()[0][:100])

        print("[zones: outline and settings together]")
        err, t = mcp.tool("zones", {"create": {"net": "GND"}})
        zid = re.search(r"[0-9a-f]{8}-[0-9a-f-]{27}", t)
        check(not err and zid, "a GND pour")
        err, t = mcp.tool("zones", {"ids": [zid.group(0)], "outline": [[81, 81], [139, 81], [139, 129], [81, 129]], "clearance": 0.3})
        check(not err and "0.3" in t, "a new outline with a clearance: " + t.splitlines()[0][:100])
        err, t = mcp.tool("undo", {})
        err, t = mcp.tool("zones", {})
        check("0.3" not in t, "one undo takes both back")
        err, t = mcp.tool("zones", {"ids": [zid.group(0)], "outline": "board", "clearance": 0.2, "connection": "solid"})
        check(not err and "solid" in t, "outline board with settings")
        err, t = mcp.tool("zones", {"ids": [zid.group(0)], "remove": True, "clearance": 0.3})
        check(err and "remove deletes" in t, "remove with settings: " + t[:100])

        print("[a small unconnected island: the count after a refill, stitch_vias]")
        count = [re.search(r"unconnected=(\d+)", mcp.tool("board_summary")[1]).group(1)]
        drc = re.search(r"unconnected_items (\d+)", mcp.tool("run_drc", {"include_warnings": False})[1])
        mcp.tool("refill_zones", {})
        count.append(re.search(r"unconnected=(\d+)", mcp.tool("board_summary")[1]).group(1))
        check(count == [drc.group(1)] * 2, "unconnected=%s after a refill, as DRC says (%s)" % (count, drc.group(1)))
        err, t = mcp.tool("stitch_vias", {"net": "GND", "spacing": 15})
        near = "@90.00,90.00" in t and "unconnected" in t
        check(not err and near, "the island around U1.1: joined or listed: " + t[:400].replace("\n", " | "))

        print("[route_short all, run_drc warnings]")
        err, t = mcp.tool("route_short", {"dry_run": True})
        check(err and "all=true" in t, "nothing said: refused, naming all")
        err, t = mcp.tool("route_short", {"all": True, "refs": ["R1"]})
        check(err, "all with refs: refused")
        err, t = mcp.tool("route_short", {"skip_nets": ["/B"], "dry_run": True})
        check(not err and "/B" in t.split("\n")[0] + t and "1 connection(s)" in t and "R1.1" in t, "skip_nets alone: the rest: " + t[:160].replace("\n", " | "))
        err, t = mcp.tool("route_short", {"all": True})
        check(not err and "R1.1" in t and "R1.2" in t, "all: " + t[:160].replace("\n", " | "))
        err, t = mcp.tool("run_drc", {"warnings": False})
        err2, t2 = mcp.tool("run_drc", {"include_warnings": False})
        check(not err and t.splitlines()[1:5] == t2.splitlines()[1:5] and "\nW " not in t, "run_drc warnings=false: as include_warnings: " + (t if err else t2)[:300].replace("\n", " | "))
    finally:
        mcp.close()
        server.stop()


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
    index = os.path.join(work, "parts.db")
    index_with(index, [(900001, "ESD And Surge Protection (TVS/ESD)", "XQ99", "12V SOT-23 ROHS"), (900002, "Schottky Diodes", "XQ98", "12V SOT-23 ROHS")])
    env = dict(binaries(os.path.abspath(a.build))[2], KICADD_LCSC_OFFLINE="1", KICADD_PARTS_DB=index)
    schematic(a, work, env)
    board(a, work, env)
    print("RESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

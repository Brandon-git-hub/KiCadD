"""simulate's analog switches that follow their control pins (headless): 4066, 1G66 / 2G66, 3157, 405x.

usage: python3 -I switch_e2e.py --build BUILD --kicad KICAD_SRC --work DIR [--ngspice NGSPICE]

Needs no parts index: it makes a small one. The truth tables here are by pin number (the pinout is
the same whoever makes the part), the model finds its pins by name: each maker's names are run
through the whole table and must connect the same pins. Checked:
  * every state of every naming, the inhibit / enable pin, the control pins over time
  * names that do not fit, a control or supply on no net or with nothing driving it here: no model, and why
  * a control between the logic levels, a supply at 0 V, models on over the control pins, a split supply
  * parts by their value (no LCSC number), part numbers that only look like one of the family
"""

import argparse
import os
import re
import shutil
import sqlite3
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bjt_e2e import make_index  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402
from simmodel_e2e import op_v  # noqa: E402

SW, MUX = "Analog Switches, Multiplexers", "Signal Switches, Multiplexers, Decoders"


def names(text):
    """"1=A 2=B" -> [("1", "A"), ...]"""
    return [tuple(x.split("=", 1)) for x in text.split("|")]


def seq(*pins):
    return "|".join(f"{i + 1}={n}" for i, n in enumerate(pins))


# pinout: [(a, b, {control pin: level, ...}), ...] by pin number, the supply pins {number: volts}
PINOUT = {
    "4066": ([(1, 2, {13: 1}), (4, 3, {5: 1}), (8, 9, {6: 1}), (11, 10, {12: 1})], {14: 5, 7: 0}),
    "1G66": ([(1, 2, {4: 1})], {5: 5, 3: 0}),
    "2G66": ([(1, 2, {7: 1}), (5, 6, {3: 1})], {8: 5, 4: 0}),
    "3157": ([(3, 4, {6: 0}), (1, 4, {6: 1})], {5: 5, 2: 0}),
    "23157": ([(9, 10, {1: 0}), (2, 10, {1: 1}), (7, 6, {5: 0}), (4, 6, {5: 1})], {8: 5, 3: 0}),
    "4051": ([(p, 3, {6: 0, 11: i & 1, 10: i >> 1 & 1, 9: i >> 2 & 1}) for i, p in enumerate((13, 14, 15, 12, 1, 5, 2, 4))], {16: 5, 8: 0, 7: 0}),
    "4052": ([(p, com, {6: 0, 10: i & 1, 9: i >> 1 & 1}) for com, ch in ((13, (12, 14, 15, 11)), (3, (1, 5, 2, 4))) for i, p in enumerate(ch)], {16: 5, 8: 0, 7: 0}),
    "4053": ([(p, com, {6: 0, sel: i}) for com, sel, ch in ((14, 11, (12, 13)), (15, 10, (2, 1)), (4, 9, (5, 3))) for i, p in enumerate(ch)], {16: 5, 8: 0, 7: 0}),
}
# (pinout, part number, category, the symbol's pin names): JLCPCB's symbols' where known, else the datasheet's
NAMED = [
    ("4066", "HEF4066BT,653", SW, seq("1Y", "1Z", "2Z", "2Y", "2E", "3E", "VSS", "3Y", "3Z", "4Z", "4Y", "4E", "1E", "VDD")),
    ("4066", "SN74HC4066PWR", SW, seq("1A", "1B", "2B", "2A", "2C", "3C", "GND", "3A", "3B", "4B", "4A", "4C", "1C", "VCC")),
    ("4066", "CD4066BM96", SW, seq("SIG_A_IN/OUT", "SIG_A_OUT/IN", "SIG_B_OUT/IN", "SIG_B_IN/OUT", "CONTORL_B", "CONTROL_C", "VSS", "SIG_C_IN/OUT", "SIG_C_OUT/IN",
                                   "SIG_D_OUT/IN", "SIG_D_IIN/OUT", "CONTROL_D", "CONTROL_A", "VDD")),
    ("4066", "MC14066BDR2G", SW, seq("IN1", "OUT1", "OUT2", "IN2", "CNTR2", "CNTR3", "VSS", "IN3", "OUT3", "OUT4", "IN4", "CNTR4", "CNTR1", "VDD")),
    ("4066", "MC14066BDTR2G", SW, seq("IN1", "OUT1", "OUT2", "IN2", "CONTROL2", "CONTROL3", "VSS", "IN3", "OUT3", "OUT4", "IN4", "CONTROL4", "CONTROL1", "VDD")),
    ("4066", "74VHC4066AFT", SW, seq("1/O", "1O/I", "2O/I", "2I/O", "2C", "3C", "GND", "3I/O", "3O/I", "4O/I", "4I/O", "4C", "1C", "VCC")),
    ("4066", "MAX4066CSD", SW, seq("NO1", "COM1", "COM2", "NO2", "IN2", "IN3", "GND", "NO3", "COM3", "COM4", "NO4", "IN4", "IN1", "V+")),
    ("1G66", "SN74LVC1G66DBVR", SW, seq("A", "B", "GND", "C", "VCC")),
    ("1G66", "74LVC1G66GW,125", SW, seq("Y", "Z", "GND", "E", "VCC")),
    ("2G66", "SN74LVC2G66DCUR", SW, seq("1A", "1B", "2C", "GND", "2A", "2B", "1C", "VCC")),
    ("3157", "SN74LVC1G3157DBVR", SW, seq("B2", "GND", "B1", "A", "VCC", "S")),
    ("3157", "NC7SB3157P6X", SW, seq("B1", "GND", "B0", "A", "VCC", "S")),
    ("3157", "74LVC1G3157GW,125", SW, seq("Y1", "GND", "Y0", "Z", "VCC", "S")),
    ("3157", "TS5A3157DBVR", SW, seq("NO", "GND", "NC", "COM", "V+", "IN")),
    ("23157", "TS5A23157DGSR", SW, seq("IN1", "NO1", "GND", "NO2", "IN2", "COM2", "NC2", "V+", "NC1", "COM1")),
    ("4051", "CD4051BM96", SW, seq("CH 4 IN/OUT", "CH 6 IN/OUT", "COM OUT/IN", "CH 7 IN/OUT", "CH 5 IN/OUT", "INH", "VEE", "VSS", "C", "B", "A", "CH 3 IN/OUT", "CH 0 IN/OUT",
                                   "CH 1 IN/OUT", "CH 2 IN/OUT", "VDD")),
    ("4051", "74HC4051D,653", SW, seq("Y4", "Y6", "Z", "Y7", "Y5", "~{E}", "VEE", "GND", "S2", "S1", "S0", "Y3", "Y0", "Y1", "Y2", "VCC")),
    ("4051", "HEF4051BT,653", SW, seq("Y4", "Y6", "Z", "Y7", "Y5", "~{E}", "VEE", "VSS", "S3", "S2", "S1", "Y3", "Y0", "Y1", "Y2", "VDD")),
    ("4051", "CD74HC4051PWR", MUX, seq("A4", "A6", "A", "A7", "A5", "~{E}", "VEE", "GND", "S2", "S1", "S0", "A3", "A0", "A1", "A2", "VCC")),
    ("4051", "SN74LV4051APWR", SW, seq("Y4", "Y6", "COM", "Y7", "Y5", "INH", "GND", "GND", "C", "B", "A", "Y3", "Y0", "Y1", "Y2", "VCC")),
    ("4051", "MC14051BDR2G", SW, seq("X4", "X6", "X", "X7", "X5", "Inh", "VEE", "VSS", "C", "B", "A", "X3", "X0", "X1", "X2", "VDD")),
    ("4052", "CD4052BM96", SW, seq("Y CH 0 IN/OUT", "Y CH 2 IN/OUT", "Y COM OUT/IN", "Y CH 3 IN/OUT", "Y CH 1 IN/OUT", "INH", "VEE", "VSS", "B", "A", "X CH 3 IN/OUT", "X CH 0 IN/OUT",
                                   "X COM IN/OUT", "X CH 1 IN/OUT", "X CH 2 IN/OUT", "VDD")),
    ("4052", "74HC4052D,653", SW, seq("2Y0", "2Y2", "2Z", "2Y3", "2Y1", "~{E}", "VEE", "GND", "S1", "S0", "1Y3", "1Y0", "1Z", "1Y1", "1Y2", "VCC")),
    ("4052", "HEF4052BT,653", SW, seq("2Y0", "2Y2", "2Z", "2Y3", "2Y1", "~{E}", "VEE", "VSS", "S2", "S1", "1Y3", "1Y0", "1Z", "1Y1", "1Y2", "VDD")),
    ("4052", "CD74HC4052PWR", SW, seq("B0", "B2", "BN", "B3", "B1", "~{E}", "VEE", "GND", "S1", "S0", "A3", "A0", "AN", "A1", "A2", "VCC")),
    ("4052", "SN74LV4052APWR", SW, seq("2Y0", "2Y2", "2-COM", "2Y3", "2Y1", "INH", "GND", "GND", "B", "A", "1Y3", "1Y0", "1-COM", "1Y1", "1Y2", "VCC")),
    ("4052", "MC14052BDR2G", SW, seq("Y0", "Y2", "Y", "Y3", "Y1", "INH", "VEE", "VSS", "B", "A", "X3", "X0", "X", "X1", "X2", "VDD")),
    ("4053", "CD4053BM96", SW, seq("BY IN/OUT", "BX IN/OUT", "CY IN/OUT", "CX OR CY OUT/IN", "CX IN/OUT", "INH", "VEE", "VSS", "C", "B", "A", "AX IN/OUT", "AY IN/OUT",
                                   "AX OR AY OUT/IN", "BX OR BY OUT/IN", "VDD")),
    ("4053", "74HC4053D,653", SW, seq("2Y1", "2Y0", "3Y1", "3Z", "3Y0", "~{E}", "VEE", "GND", "S3", "S2", "S1", "1Y0", "1Y1", "1Z", "2Z", "VCC")),
    ("4053", "CD74HC4053PWR", SW, seq("B1", "B0", "C1", "CN", "C0", "~{E}", "VEE", "GND", "S2", "S1", "S0", "A0", "A1", "AN", "BN", "VCC")),
    ("4053", "CD74HCT4053M", SW, seq("B1 IN/OUT", "B0 IN/OUT", "C1 IN/OUT", "COM C OUT/IN", "C0 IN/OUT", "!E", "VEE", "GND", "S2", "S1", "S0", "A0 IN/OUT", "A1 IN/OUT",
                                     "COM A OUT/IN", "COM B OUT/IN", "VCC")),
    ("4053", "SN74LV4053APWR", SW, seq("2Y1", "2Y0", "3Y1", "3-COM", "3Y0", "INH", "GND", "GND", "C", "B", "A", "1Y0", "1Y1", "1-COM", "2-COM", "VCC")),
    ("4053", "MC14053BDR2G", SW, seq("Y1", "Y0", "Z1", "Z", "Z0", "INH", "VEE", "VSS", "C", "B", "A", "X0", "X1", "X", "Y", "VDD")),
]
# the same pins, names or numbers that are not the family's: (pinout, part number, names, said)
ODD = [
    ("4051", "MAX4051ACSE", seq("NO4", "NO6", "COM", "NO7", "NO5", "INH", "V-", "GND", "ADDC", "ADDB", "ADDA", "NO3", "NO0", "NO1", "NO2", "V+"), "a 4051 by its number, but its pin names are not the ones known for it"),
    ("4051", "CD4051BPWR", seq(*[str(i) for i in range(1, 17)]), "a 4051 by its number, but its pin names"),
    # A is the common pin there, so A, B, C cannot be select pins as well
    ("4051", "CD74HC4051M", seq("A4", "A6", "A", "A7", "A5", "~{E}", "VEE", "GND", "C", "B", "S0", "A3", "A0", "A1", "A2", "VCC"), "a 4051 by its number, but its pin names"),
    ("4053", "CD4053BE", seq("Y1", "Y0", "Z1", "Z", "Z0", "INH", "VEE", "VSS", "C", "B", "A", "X0", "X1", "X", "X", "VDD"), "a 4053 by its number, but its pin names"),
    ("3157", "STG3157CTR", seq("S2", "GND", "S1", "D", "VCC", "IN"), "a 3157 by its number, but its pin names"),
    ("3157", "DG40663DY", seq("B2", "GND", "B1", "A", "VCC", "S"), "an analog switch: which of its pins are connected has to be given"),
]


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--ngspice", help="ngspice program (default: the one kicadd-mcp finds)")
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    proj = make_project(a.kicad, work)
    index = os.path.join(work, "parts.db")
    make_index(index)
    db = sqlite3.connect(index)
    parts = [(70000 + i, *x) for i, x in enumerate(NAMED)] + [(71000 + i, pinout, mfr, SW, nm) for i, (pinout, mfr, nm, _) in enumerate(ODD)]
    for num, _, mfr, cls, _ in parts:
        db.execute("INSERT INTO parts(lcsc, category, subcategory, mfr, package, manufacturer, basic, preferred, stock, description) VALUES(?,?,?,?,?,?,0,0,100,?)",
                   (num, "Logic", cls, mfr, "SOIC-16", "TEST", f"-40℃~+125℃ {'' if cls == MUX else '100Ω 10pF '}2V~10V SOIC-16 {cls} ROHS"))
    db.execute("INSERT INTO fts(fts) VALUES('rebuild')")
    db.commit()
    db.close()
    sock = os.path.join(work, "s.sock")
    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    env = dict(env, KICADD_LCSC_OFFLINE="1", KICADD_PARTS_DB=index)
    if a.ngspice:   # else kicadd-mcp finds its own
        env["KICADD_NGSPICE"] = os.path.abspath(a.ngspice)
    server = Server(a.build, sock, os.path.join(proj, "blank.kicad_pcb"), env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        print("[build the circuits]")
        nets, ref = {}, {}
        for i, (num, pinout, mfr, _, nm) in enumerate(parts):
            pins = names(nm)
            err, t = mcp.tool("lib_create_symbol", {"name": f"S{num}", "value": f"S{num}", "pins": [{"number": n, "name": x, "type": "passive"} for n, x in pins]})
            if err:
                check(False, t[:150])
            err, t = mcp.tool("sch_add_part", {"lib_id": f"kicadd:S{num}", "value": mfr, "x": 50.8 + 76.2 * (i % 8), "y": 50.8 + 76.2 * (i // 8)})
            m = re.match(r"added (\S+) ", t)
            if err or not m:
                check(False, t[:150])
                continue
            ref[num] = m.group(1)
            mcp.tool("sch_set_fields", {"parts": {ref[num]: {"LCSC": f"C{num}"}}})
            for n, _ in pins:
                nets.setdefault(f"P{pinout}_{n}", []).append(f"{m.group(1)}.{n}")
        # the common ones a bench has: a 4066 whose control goes nowhere, one behind a resistor
        lone = [mcp.tool("sch_add_part", {"lib_id": f"kicadd:S{n}", "value": v, "x": 50.8 + 76.2 * k, "y": 500})[1].split()[1] for k, (n, v) in
                enumerate(((70007, "SN74LVC1G66"), (70007, "SN74LVC1G66"), (70010, "SN74LVC1G3157DBVR")))]
        res = [mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": v, "x": 300 + 50 * k, "y": 500})[1].split()[1] for k, v in enumerate(("100", "1k", "1k"))]
        nets.update({"L_A": [f"{lone[0]}.1"], "L_B": [f"{lone[0]}.2", f"{res[1]}.1"], "L_VCC": [f"{lone[0]}.5", f"{lone[1]}.5"], "GND": [f"{lone[0]}.3", f"{lone[1]}.3", f"{res[1]}.2"],
                     "M_A": [f"{lone[1]}.1"], "M_B": [f"{lone[1]}.2", f"{res[2]}.1"], "M_C": [f"{lone[1]}.4", f"{res[0]}.1"], "M_MCU": [f"{res[0]}.2"],
                     "N_A": [f"{lone[2]}.4"], "N_B1": [f"{lone[2]}.3"], "N_S": [f"{lone[2]}.6"], "N_VCC": [f"{lone[2]}.5"], "N_REF": [f"{lone[2]}.2"]})
        nets["GND"].append(f"{res[2]}.2")
        err, t = mcp.tool("sch_connect", {"nets": nets, "power": ["GND"]})
        check(not err, "wired: " + t[:60])

        def run(num, pinout, ctl, on=None, supply=None, extra=None):
            """volts by pin at the b side of each switch, with every a side at its own voltage"""
            sw, rails = PINOUT[pinout]
            rails = {**rails, **(supply or {})}
            commons = sorted({b for _, b, _ in sw})
            srcs = {f"P{pinout}_{p}": round(0.3 + 0.2 * k, 3) for k, p in enumerate(sorted({x for x, _, _ in sw}))}
            srcs.update({f"P{pinout}_{p}": v for p, v in {**rails, **ctl}.items()})
            args = {"refs": [ref[num]], "models": {ref[num]: {"ron": 100, **({"on": on} if on is not None else {})}}, "sources": srcs,
                    "loads": {f"P{pinout}_{b}": "1Meg ohm" for b in commons}, "probes": [f"P{pinout}_{b}" for b in commons]}
            err, t = mcp.tool("simulate", {**args, **(extra or {})})
            return err, t, {b: op_v(t, f"P{pinout}_{b}") for b in commons}, srcs

        print("[every state, each maker's names]")
        for num, pinout, mfr, _, _ in parts[:len(NAMED)]:
            sw, _ = PINOUT[pinout]
            controls = sorted({c for _, _, w in sw for c in w})
            bad, said = [], ""
            for bits in range(1 << len(controls)):
                level = {c: bits >> k & 1 for k, c in enumerate(controls)}
                err, t, got, srcs = run(num, pinout, {c: 5 * v for c, v in level.items()})
                want = {b: 0.0 for _, b, _ in sw}
                shut = 0
                for x, b, when in sw:
                    if all(level[c] == v for c, v in when.items()):
                        want[b] = srcs[f"P{pinout}_{x}"]
                        shut += 1
                line = next((ln for ln in t.splitlines() if ln.startswith("switches: ")), "")
                if err or any(got[b] is None or abs(got[b] - want[b]) > 2e-3 for b in want) or line.count(" - ") != shut or (shut == 0) != ("all open" in line) or "model check" in t:
                    bad.append((level, want, got, line or t[:300]))
                said = line or said
            check(not bad, f"{pinout} {mfr}: {1 << len(controls)} states" + (f"; {len(bad)} wrong, e.g. {bad[0]}" if bad else f"; {said[:90]}"))

        print("[no model, and why]")
        for (num, pinout, mfr, _, _), (_, _, _, want) in zip(parts[len(NAMED):], ODD):
            err, t, _, _ = run(num, pinout, {})
            check(want in t and "switches:" not in t, f"{mfr}: " + (next((ln for ln in t.splitlines() if ln.startswith("left out")), t)[:210]))
        r66, r66b, r3157 = lone
        for r in lone:
            mcp.tool("sch_set_fields", {"parts": {r: {"LCSC": None}}})
        base = {"refs": [r66, res[1]], "models": {r66: {"ron": 100}}, "sources": {"L_A": 1, "L_VCC": 3.3}}
        err, t = mcp.tool("simulate", base)
        check(f"models.{r66}: ron unused, {r66} is left out\n" in t and f"a 1G66: its control pin C (4) is on no net, neither high nor low (models.{r66}.on" in t, "control on no net: " + next((ln for ln in t.splitlines() if "left out" in ln), t)[:200])
        err, t = mcp.tool("simulate", {**base, "models": {r66: {"ron": 100, "on": [["A", "B"]]}}})
        check(not err and abs(op_v(t, "L_B") - 1000 / 1100) < 1e-3, "... with on: runs")
        err, t = mcp.tool("simulate", {**base, "models": {}})
        check("no on-resistance in its data" in t, "by its value, no resistance: asked for")
        base = {"refs": [r66b, res[0], res[2]], "models": {r66b: {"ron": 100}}, "sources": {"M_A": 1, "L_VCC": 3.3}, "probes": ["M_B"]}
        err, t = mcp.tool("simulate", {**base, "probes": ["M_A"]})
        check("its control pin C (4), net M_C, has nothing driving it here: neither high nor low" in t and "switches:" not in t, "control behind a resistor cut from its MCU: not read as low")
        err, t = mcp.tool("simulate", {**base, "sources": {**base["sources"], "M_MCU": 3.3}})
        check(not err and abs(op_v(t, "M_B") - 1000 / 1100) < 1e-3 and f"switches: {r66b} closed A (1) - B (2)" in t, "... driven at the far end of its resistor: closed")
        err, t = mcp.tool("simulate", {**base, "sources": {"M_A": 1, "M_MCU": 3.3}, "probes": ["M_A"]})
        check("its supply pin VCC (5), net L_VCC, has nothing driving it here" in t, "no supply: said")
        base = {"refs": [r3157], "models": {r3157: {"ron": 6}}, "sources": {"N_A": 1, "N_S": 0, "N_VCC": 3}, "loads": {"N_B1": "1k ohm"}, "probes": ["N_B1"]}
        err, t = mcp.tool("simulate", base)
        check("its supply pin GND (2), net N_REF, has nothing driving it here" in t, "its ground on a net nothing drives: said")
        for s, want in ((0, 1000 / 1006), (3, 0)):
            err, t = mcp.tool("simulate", {**base, "sources": {**base["sources"], "N_S": s, "N_REF": 0}})
            check(not err and abs(op_v(t, "N_B1") - want) < 1e-3, f"3157 with one throw wired, S at {s} V: {op_v(t, 'N_B1')} V")

        print("[levels, supplies, models on]")
        n4053 = next(n for n, _, mfr, _, _ in parts if mfr == "MC14053BDR2G")
        err, t, got, _ = run(n4053, "4053", {6: 0, 11: 2.4, 10: 0, 9: 5})
        check(not err and re.search(r"model check: \S+'s control A \(11\) between the logic levels, up to 2.4 V, at the operating point", t) is not None, "2.4 V at 5 V: said")
        err, t, got, _ = run(n4053, "4053", {6: 0, 11: 0, 10: 0, 9: 0}, supply={16: 0})
        check(not err and "all open" in t and all(abs(v) < 1e-3 for v in got.values()) and " over VDD (16) by up to " in t, "supply at 0 V: all open, the signals over it said")
        err, t, got, srcs = run(n4053, "4053", {6: 5, 11: 0, 10: 0, 9: 0}, on=[["X1", "X"]])
        check(not err and abs(got[14] - srcs["P4053_13"]) < 1e-3 and "switches:" not in t and "1 closed (models on)" in t, "models on over the control pins")
        err, t, got, _ = run(n4053, "4053", {6: 0, 11: 5, 10: 0, 9: 0}, supply={7: -5}, extra={"sources": {
            **{f"P4053_{p}": -4 for p in (1, 2, 3, 5, 12, 13)}, "P4053_16": 5, "P4053_8": 0, "P4053_7": -5, "P4053_6": 0, "P4053_11": 5, "P4053_10": 0, "P4053_9": 0}})
        check(not err and all(abs(v + 4) < 2e-3 for v in got.values()) and "model check" not in t, f"VEE at -5 V: -4 V goes through, logic from VSS ({got})")

        print("[over time]")
        n4051 = next(n for n, _, mfr, _, _ in parts if mfr == "74HC4051D,653")
        err, t, _, srcs = run(n4051, "4051", {6: 0, 11: "pulse(0 5 10u 10n 10n 10u 20u)", 10: 0, 9: 0}, extra={"tran": {"stop": "20u", "step": "20n", "window": "5u"}})
        lo, hi = srcs["P4051_13"], srcs["P4051_14"]
        m = re.search(r"P4051_3: ([\d.]+) (m?)V.*?min ([\d.]+) (m?)V.*?max ([\d.]+) (m?)V", t)
        v = [float(m.group(i)) * (1e-3 if m.group(i + 1) else 1) for i in (1, 3, 5)] if m else []
        check(not err and v and abs(v[0] - hi) < 2e-3 and abs(v[1] - lo) < 5e-3 and "closed Y0 (13) - Z (3) at first, closed Y1 (14) - Z (3) at the end (1 change(s))" in t
              and "model check" not in t, f"4051 from Y0 to Y1: {v}, {next((ln for ln in t.splitlines() if ln.startswith('switches')), t[:300])}")
        n66 = next(n for n, _, mfr, _, _ in parts if mfr == "SN74LVC1G66DBVR")
        err, t, _, _ = run(n66, "1G66", {4: "pulse(0 5 5u 10n 10n 5u 10u)"}, extra={"tran": {"stop": "30u", "step": "10n", "window": "10u"}})
        check(not err and re.search(r"at the end \([56] change\(s\)\)", t) is not None, "1G66 chopping: " + next((ln for ln in t.splitlines() if ln.startswith("switches")), t[:300]))
        err, t, _, _ = run(n66, "1G66", {4: 5}, extra={"sources": {"P1G66_1": "dc 1 ac 1", "P1G66_4": 5, "P1G66_5": 5, "P1G66_3": 0}, "ac": {"from": "1k", "to": "1G"}})
        # 100 Ω and half of 10 pF
        m = re.search(r"-3 dB at ([\d.]+) MHz", t)
        check(not err and m and abs(float(m.group(1)) - 318) < 12 and "analysis op says which" in t, f"ac: -3 dB at {m and m.group(1)} MHz")
        for ctl in (0, 5):
            err, t, got, _ = run(n66, "1G66", {4: ctl}, extra={"models": {}})
            check(not err and "from the index: Ron 100 Ω" in t and "a control is high over half the supply; the 10 pF split in half, 5 pF to ground at each switch pin" in t,
                  f"Ron and C from the index, control at {ctl} V: {got}")
    finally:
        mcp.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

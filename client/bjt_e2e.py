"""simulate's parts with nothing but a description (headless): bipolar transistors, LEDs, resettable fuses,
analog switches.

usage: python3 -I bjt_e2e.py --build BUILD --kicad KICAD_SRC --work DIR [--ngspice NGSPICE]

Needs no parts index: it makes a small one with real descriptions (JLCPCB's, 2026-12), whose
numbers are sorted as text and unnamed. Checked:
  * the reading: polarity, Ic, Vceo, Vce(sat), fT, hFE (one number, a list, a RANGE in the part
    number, a test point), and the parts with no model (no polarity, no data, built-in resistors,
    Darlingtons, an NPN with a PNP, a contradiction), each with why
  * a switch, a divider bias, an emitter follower behind 10 kΩ and a base resistor alone, NPN and
    PNP, against the public 2N3904 model in the same circuit (the last one depends on hFE only: it
    is what the low / high hFE runs are for)
  * LEDs: Vf (a range's middle) at the current there, against the datasheet's band at other currents;
    two colours, no Vf: no model, and why; resettable fuses: the higher of two resistances, the hold current
  * analog switches with the closed pins given (models on): Ron against a load, the RC bandwidth, a matrix
    switch's points together, two Y on one X (wired or not), what is said without on (a line to copy with
    the part's own pin names, never all open in silence), wrong pins, no resistance, signals past the supply
  * a probe on a net no model reaches: said so, not ngspice's "no such vector"
  * where each value is from (index / given / estimated / assumed), models' keys, a dual by its pin
    names, the model check and the ratings
"""

import argparse
import os
import re
import shutil
import sqlite3
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402
from simmodel_e2e import op_v, tran  # noqa: E402

BJT, DIG = "Bipolar (BJT)", "Digital Transistors"
# number: (part number, subcategory, description, what the model line says / why there is none)
PARTS = {
    # one number each
    20526: ("MMBT3904", BJT, "-55℃~+150℃ 1 NPN 100 100nA 200mA 200mW 300MHz 300mV 40V 6V NPN SOT-23 Bipolar (BJT) ROHS",
            ["NPN Gummel-Poon", "from the index: Ic 200 mA, Vceo 40 V, Vce(sat) 300 mV, fT 300 MHz", "hFE 100 at 10 mA (one number in the data: minimum, typical or maximum not said)"]),
    1: ("MMBT5401-7-F", BJT, "-55℃~+150℃ 1 PNP 100MHz 150V 200mV 310mW 50nA 5V 60 600mA PNP SOT-23 Bipolar (BJT) ROHS",
        ["PNP Gummel-Poon", "Ic 600 mA, Vceo 150 V, Vce(sat) 200 mV, fT 100 MHz", "hFE 60 at 30 mA"]),
    2: ("BCX17", BJT, "1 PNP 100MHz 100nA 310mW 45V 500mA 5V 620mV 80 PNP SOT-23 Bipolar (BJT) ROHS", ["PNP", "hFE 80 ", "Vce(sat) 620 mV"]),
    # the hFE sorts right before the type: not a count of transistors
    3: ("PXT8050", BJT, "1 NPN 1.5A 100MHz 100nA 25V 500mV 500mW 5V 80 NPN SOT-89 Bipolar (BJT) ROHS", ["hFE 80 at 75 mA", "Ic 1.5 A, Vceo 25 V"]),
    4: ("BUF742", BJT, "1 NPN 10A 1V 400V 100W 9V 8 NPN TO-220 Bipolar (BJT) ROHS", ["hFE 8 at 500 mA", "Vceo 400 V, Vce(sat) 1 V"]),
    5: ("ZXTNS618MCTA", BJT, "-55℃~+150℃ 1 NPN 100nA 140MHz 150mV 19.6W 20V 4.5A 450 7V NPN DFN-8-EP(2x3) Bipolar (BJT) ROHS",
        ["Ic 4.5 A, Vceo 20 V, Vce(sat) 150 mV", "hFE 450 "]),
    6: ("BUT11A", BJT, "1 NPN 1.5V 100W 2mA 35 450V 5A 7V NPN Standalone TO-220C Bipolar (BJT) ROHS", ["Ic 5 A, Vceo 450 V, Vce(sat) 1.5 V", "hFE 35 ", "no fT"]),
    7: ("2SC3357-RF", BJT, "1 NPN 1.2W 100mA 100nA 12V 3V 6.5GHz 60 NPN SOT-89 Bipolar (BJT) ROHS", ["Vceo 12 V, fT 6.5 GHz", "no Vce(sat)", "hFE 60 "]),
    8: ("BC857B", BJT, "-65℃~+150℃ 1 PNP 100MHz 100mA 1nA 250mW 45V 475 5V 75mV、250mV PNP SOT-23 Bipolar (BJT) ROHS", ["Vce(sat) 250 mV", "hFE 475 "]),
    9: ("2SD1007-P", BJT, "1 NPN 100nA 120V 200 2W 300mV 5V 700mA 90MHz NPN SOT-89 Bipolar (BJT) ROHS", ["Ic 700 mA, Vceo 120 V", "hFE 200 "]),
    10: ("S9014", BJT, "1 NPN 1000 100mA 100nA 150MHz 200mW 300mV 45V 5V NPN SOT-23 Bipolar (BJT) ROHS", ["hFE 1000 "]),
    11: ("SBC857CLT1G", BJT, "-55℃~+150℃ 1 PNP 100MHz 100mA 15nA 300mW 420 45V 5V 650mV PNP SOT-23 Bipolar (BJT) ROHS", ["Vce(sat) 650 mV", "hFE 420 "]),
    12: ("2SCR542PT100", BJT, "1 NPN 1uA 200 200mV 250MHz 2W 30V 5A 6V NPN TO-243AA Bipolar (BJT) ROHS", ["Ic 5 A, Vceo 30 V, Vce(sat) 200 mV, fT 250 MHz"]),
    13: ("2SC3856", BJT, "1 NPN 100uA 130W 15A 180 180V 20MHz 2V 6V NPN TO-3PN Bipolar (BJT) ROHS", ["Ic 15 A, Vceo 180 V, Vce(sat) 2 V, fT 20 MHz", "hFE 180 "]),
    14: ("PBSS5350", BJT, "-55℃~+150℃ 1 PNP 100nA 2W 350mV 360 60V 6A 6V 900kHz PNP SOT-223 Bipolar (BJT) ROHS", ["fT 900 kHz", "hFE 360 "]),
    15: ("BFP740", BJT, "-55℃~+150℃ 1.5V 100nA 210mW 25GHz 4.5V 60 60mA Common Emitter NPN SOT-343 Bipolar (BJT) ROHS", ["NPN", "Vceo 4.5 V, Vce(sat) 1.5 V, fT 25 GHz"]),
    16: ("NOCOUNT", BJT, "0℃~+70℃ 180MHz 200mW 390 500mA 500mV 500nA 5V 80V PNP SOT-23 Bipolar (BJT) ROHS", ["PNP", "Ic 500 mA, Vceo 80 V", "hFE 390 "]),
    17: ("NODUAL", BJT, "-55℃~+150℃ 100nA 120 150mA 180MHz 2 NPN 300mW 400mV 50V 7V NPN SOT-563 Bipolar (BJT) ROHS", ["NPN Gummel-Poon", "hFE 120 "]),
    18: ("PNPPNP", BJT, "-55℃~+150℃ 100nA 120 150mA 180MHz 2 PNP 300mW 400mV 50V 7V PNP+PNP SOT-563 Bipolar (BJT) ROHS", ["PNP Gummel-Poon", "hFE 120 "]),
    19: ("SHKTWO", BJT, "1 NPN 180MHz 1W、20W 1uA 220mV、400mV 400 50V 5A 6V NPN TO-252 Bipolar (BJT) ROHS", ["Vce(sat) 400 mV", "hFE 400 "]),
    20: ("LEAKTWO", BJT, "-65℃~+150℃ 1 NPN 100MHz 100nA、50uA 300 300mW、480mW 3A 50V 5V 80mV、160mV、370mV NPN - Bipolar (BJT) ROHS",
         ["Ic 3 A, Vceo 50 V, Vce(sat) 370 mV", "hFE 300 "]),
    # test points
    21: ("TPBSS4041NX", BJT, "1 NPN 100nA 30MHz 35mV@0.5A,0.05A 5.2A 500mW 520@0.5A,2V 5V 60V NPN SOT-89-3 Bipolar (BJT) ROHS",
         ["Ic 5.2 A, Vceo 60 V, Vce(sat) 35 mV @500 mA / 50 mA, fT 30 MHz, hFE 520 @500 mA / 2 V", "(520, one test point in the data)"]),
    22: ("SAT1V", BJT, "1 NPN 100nA 1V@500mA,50mA 120MHz 200@150mA,1V 500mW 600mA 40V 6V NPN SOT-23 Bipolar (BJT) ROHS",
         ["Vce(sat) 1 V @500 mA / 50 mA", "hFE 200 @150 mA / 1 V"]),
    23: ("SLIP", BJT, "1 NPN 100MHz 100mA 15nA 200 200mW 250mV@10mA,500A 45V 6V Independent NPN SOT-323 Bipolar (BJT) ROHS",
         ["Vce(sat) 250 mV @10 mA, fT", "hFE 200 at 5 mA"]),
    24: ("MICRO", BJT, "1 PNP 10nA 200mW 300MHz 350mV@150mA,15mA 35@100µA,10V 40V 600mA 6V Independent PNP SOT-23 Bipolar (BJT) ROHS", ["hFE 35 @100 µA / 10 V"]),
    # ranges, lists
    25: ("MMBT3904(RANGE:100-300)", BJT, "1 NPN 100nA 200mA 200mW 300 300MHz 300mV 40V 6V NPN SOT-23 Bipolar (BJT) ROHS",
         ["hFE 173 at 10 mA (the part number's range 100-300)", "hFE 100: ", "hFE 300: "]),
    26: ("BC869-16(RANGE:100-250)", BJT, "1 PNP 100 100nA 1A 20V 40MHz 500mV 500mW 5V PNP SOT-89-3L Bipolar (BJT) ROHS", ["hFE 158 at 50 mA (the part number's range 100-250)"]),
    27: ("MJD18002", BJT, "1 NPN 1.5A 18V 20W 20、25、35 3V 400V NPN TO-252-2(DPAK) Bipolar (BJT) ROHS", ["hFE 26.5 at 75 mA (the data's numbers 20-35, unlabelled)"]),
    28: ("WIDEDASH RANGE：63–160", BJT, "1 NPN 100nA 500mA 250MHz 300mV 45V 6V NPN SOT-23 Bipolar (BJT) ROHS", ["range 63-160"]),
    29: ("RANGETEST(RANGE:100-300)", BJT, "1 NPN 100nA 500mA 250MHz 300mV 45V 6V 150@10mA,1V NPN SOT-23 Bipolar (BJT) ROHS", ["hFE 150 @10 mA / 1 V"]),
    # no category in the index: by the end of the description
    30: ("MJW21195G-OSEN", "", "1 NPN 1.4V 100uA 10MHz 160 16A 200W 250V 7V NPN TO-3PNB Bipolar (BJT) ROHS", ["NPN Gummel-Poon", "Ic 16 A, Vceo 250 V, Vce(sat) 1.4 V, fT 10 MHz"]),
    31: ("2SA1013-TO-92L", "", "SOT-23 Bipolar (BJT) ROHS", "no polarity in its data (models."),
    # no model
    32: ("2SB1198-RQ", BJT, "", "no polarity in its data (models."),
    33: ("NOHFE", BJT, "1 NPN 185mW 5V 65GHz 80mA NPN SOT-343 Bipolar (BJT) ROHS", "no hFE in its data (models."),
    34: ("NOIC", BJT, "1 NPN 100nA 100 40V NPN SOT-23 Bipolar (BJT) ROHS", "no collector current rating in its data (models."),
    35: ("TIP127", BJT, "-55℃~+150℃ 1 PNP 1000 100V 10uA 2V 2W 5A 5V PNP TO-220 Bipolar (BJT) ROHS", "a Darlington by its data (hFE 1000, Vce(sat) 2 V)"),
    36: ("BD680", "", "1 PNP 1.8V@3A,12mA 15000@2A,5V 1uA 2W 4A 6V 80V Independent TO-126 Bipolar (BJT) ROHS", "a Darlington by its data (hFE 15000, Vce(sat) 1.8 V)"),
    37: ("CZT122", BJT, "-55℃~+150℃ 1 NPN 1000 100V 1W 200uA 4MHz 4V 5A 5V NPN SOT-223 Bipolar (BJT) ROHS", "a Darlington by its data (hFE 1000)"),
    38: ("EMZ1", BJT, "1 NPN + 1 PNP 100nA 120 140MHz 150mA 150mW 400mV 50V 6V NPN+PNP SOT-563 Bipolar (BJT) ROHS", "an NPN with a PNP"),
    39: ("BCV47", BJT, "-55℃~+150℃@(Tj) 1 PNP 1000 100nA 10V 170MHz 1V@100mA,100A 300mW 500mA 60V Independent NPN SOT-23-3 Bipolar (BJT) ROHS", "both NPN and PNP of one transistor"),
    40: ("MMUN2112", BJT, "1 1 PNP Pre-Biased 100mA 100nA 200mV 200mW 22kΩ 250mV 50V 60 6V PNP SOT-23 Bipolar (BJT) ROHS", "built-in resistors"),
    41: ("DTC114EE", DIG, "1 1 NPN (Pre-Biased) 100mA 10kΩ 150mW 250MHz 30 300mV@10mA,500uA 3V@10mA,0.3V 50V NPN SOT-523 Digital Transistors ROHS",
         "no model for Digital Transistors: the data has one built-in resistor at most"),
    # not a transistor, no category: not taken for one, though its description could be read
    42: ("GATEDRV", "", "1 NPN 2A 100 40V Bipolar (BJT) driver SOT-23-5 Gate Drivers ROHS", "no model for Gate Drivers"),
}

LED, IR, PTC = "LED Indication - Discrete", "Infrared LED Emitters", "Resettable Fuses"
# LEDs and fuses: number -> (part number, subcategory, description, what the model line says / why there is none)
MORE = {
    2297: ("KT-0805G", LED, "-40℃~+85℃ 100mW 120° 2.6V~3.1V 430mcd 513nm~528nm 525nm 5mA Discrete Diode Emerald Green Water Clear 0805 LED Indication - Discrete ROHS",
           ["LED: Vf 2.6 V to 3.1 V in the data, the middle taken, at the one current there; Vf 2.85 V @5 mA", "RS assumed"]),
    2286: ("KT-0603R", "", "-40℃~+85℃ 1.6mm x 0.8mm square LED 1.8V~2.4V 120° 20mA 300mcd 40mW 615nm~630nm 645nm Discrete Diode Red Water Clear 0603 LED Indication - Discrete ROHS",
           ["Vf 2.1 V @20 mA"]),
    60001: ("2V-ONLY", LED, "-40℃~+85℃ 130° 2V 32mcd 624nm 632nm Red Water Clear 0805 LED Indication - Discrete ROHS",
            ["one Vf in the data (typical or maximum not said), its current not in the data (20 mA assumed)", "Vf 2 V @20 mA"]),
    60002: ("IR67-21C", IR, "-40℃~+85℃ 1.2V 130mW 1mW/sr@IF=20mA 5V 65mA 940nm SMD3528-2P Infrared LED Emitters ROHS", ["Vf 1.2 V @20 mA"]),
    965825: ("XL-3216UGC", LED, "-40℃~+85℃ 120° 3V~3.6V 5mA 520nm~525nm Discrete Diode Emerald Green Water Clear 1206 LED Indication - Discrete ROHS", ["Vf 3.3 V @5 mA"]),
    60003: ("TWO-COLOUR", LED, "-30℃~+85℃ 1.8V~2.4V、2.6V~3.2V 120° 2000V 20mA 48mW Common Anode Red,green SMD LED Indication - Discrete ROHS", "an LED with no forward voltage in its data (models."),
    60004: ("NODATA", LED, "0603 LED Indication - Discrete ROHS", "an LED with no forward voltage in its data (models."),
    269119: ("SMD1206B110TFT", PTC, "-40℃~+85℃ 1.1A 100A 100ms 2.2A 210mΩ 40mΩ 800mW 8V 1206 Resettable Fuses ROHS",
             ["resettable fuse as a resistor: 210 mΩ (the higher of the data's two, 40 mΩ and 210 mΩ", "holds 1.1 A; it never trips in the model"]),
    60005: ("ONE-R", "", "-40℃~+85℃ 1.25mm 250mΩ 2mm 350mA 40A 6V 750mA 0805 Resettable Fuses ROHS", ["250 mΩ (the data's one), holds 350 mA"]),
    60006: ("NO-R", PTC, "1210 Resettable Fuses ROHS", "a resettable fuse with no resistance in its data (models."),
}

SW, MUX = "Analog Switches, Multiplexers", "Signal Switches, Multiplexers, Decoders"
# analog switches: number -> (part number, subcategory, description, what the model line says)
SWITCHES = {
    109471: ("CH446Q", SW, "-40℃~+85℃ -7V、4V~12V、5V 128 12ns 25pF 45Ω 50MHz LQFP-44(10x10) Analog Switches, Multiplexers ROHS",
             ["\n    from the index: Ron 45 Ω (at which supply voltage: not said), C 25 pF (on or off: not said)\n",
              "\n    assumed (not in the data): the 25 pF split in half, 12.5 pF to ground at each end of a closed pair; open pins have none"]),
    61001: ("COND", SW, "-40℃~+85℃ 1 1.65V~5.5V 9Ω@3V 9pF 720MHz MSOP-10 Analog Switches, Multiplexers ROHS", ["Ron 9 Ω @3V, C 9 pF"]),
    61002: ("TWO", "", "2 13MHz、40MHz 245Ω@9V、2.5kΩ@5V 3V~18V SOP-16 Analog Switches, Multiplexers ROHS",
            ["Ron 2.5 kΩ @5V (the highest there; the lowest 245 Ω)", "\n    no capacitance in its data (models."]),
    61003: ("FEED", SW, "0.2pF 0℃~+60℃ 3V~15V 4 4:1 7ns 85Ω@10V SOP-16 Analog Switches, Multiplexers ROHS",
            ["Ron 85 Ω @10V, C 200 fF (so small it may be the feedthrough: con sets the on capacitance)"]),
    61004: ("MILLI", SW, "1 1.65V~5.5V 100MHz 12ns 2:1 55pF 700mΩ SOT-23-6 Analog Switches, Multiplexers ROHS", ["Ron 700 mΩ", "C 55 pF"]),
}
NO_RON = {61005: ("NORON", SW, "SOP-14 Analog Switches, Multiplexers ROHS")}
OTHER = {61006: ("CD74HC4051PWR", MUX, "-55℃~+125℃ 12ns@4.5V,50pF 2V~6V 74HC 8/1 8uA TSSOP-16 Signal Switches, Multiplexers, Decoders ROHS")}

# the public 2N3904 / 2N3906 models (Fairchild's, as KiCad and ngspice examples carry them)
REF = {"npn": ".model REF NPN(IS=6.734f XTI=3 EG=1.11 VAF=74.03 BF=416.4 NE=1.259 ISE=6.734f IKF=66.78m XTB=1.5 BR=.7371 NC=2 ISC=0 IKR=0 RC=1 "
              "CJC=3.638p MJC=.3085 VJC=.75 FC=.5 CJE=4.493p MJE=.2593 VJE=.75 TR=239.5n TF=301.2p ITF=.4 VTF=4 XTF=2 RB=10)",
       "pnp": ".model REF PNP(IS=1.41f XTI=3 EG=1.11 VAF=18.7 BF=180.7 NE=1.5 ISE=0 IKF=80m XTB=1.5 BR=4.977 NC=2 ISC=0 IKR=0 RC=2.5 "
              "CJC=9.728p MJC=.5776 VJC=.75 FC=.5 CJE=8.063p MJE=.3677 VJE=.75 TR=33.42n TF=179.3p ITF=.4 VTF=4 XTF=6 RB=10)"}


def make_index(path):
    db = sqlite3.connect(path)
    db.executescript("""
        CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
        CREATE TABLE parts(lcsc INTEGER PRIMARY KEY, category TEXT, subcategory TEXT, mfr TEXT, package TEXT, manufacturer TEXT, basic INTEGER,
            preferred INTEGER, stock INTEGER, price REAL, description TEXT, value REAL, unit TEXT, voltage REAL, tolerance REAL, dielectric TEXT,
            power REAL, current REAL, vout REAL);
        CREATE TABLE params(lcsc INTEGER, name TEXT, value REAL, cond TEXT, PRIMARY KEY(lcsc, name)) WITHOUT ROWID;
        CREATE TABLE param_names(name TEXT PRIMARY KEY, ord INTEGER, label TEXT, unit TEXT, classes TEXT);
        CREATE VIRTUAL TABLE fts USING fts5(description, mfr, package, subcategory, category, content='parts', content_rowid='lcsc',
            tokenize="unicode61 tokenchars '.-+%/'");""")
    db.execute("INSERT INTO meta VALUES('date', '2026-12-20')")
    for n, (mfr, sub, desc, *_) in {**PARTS, **MORE, **SWITCHES, **NO_RON, **OTHER}.items():
        m = re.search(r" (\S+) (?:Bipolar \(BJT\)|Digital Transistors|Gate Drivers) ROHS$", " " + desc)
        w = re.search(r" ([\d.]+)(m?)W ", desc)
        db.execute("INSERT INTO parts(lcsc, category, subcategory, mfr, package, manufacturer, basic, preferred, stock, description, power) VALUES(?,?,?,?,?,?,0,0,100,?,?)",
                   (n, "Transistors/Thyristors" if sub else "", sub, mfr, m.group(1) if m else "SOT-23", "TEST", desc,
                    float(w.group(1)) * (1e-3 if w.group(2) else 1) if w else None))
    db.execute("INSERT INTO fts(fts) VALUES('rebuild')")
    db.commit()
    db.close()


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
    sock = os.path.join(work, "s.sock")
    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    env = dict(env, KICADD_LCSC_OFFLINE="1", KICADD_PARTS_DB=index)
    if a.ngspice:   # else kicadd-mcp finds its own
        env["KICADD_NGSPICE"] = os.path.abspath(a.ngspice)
    server = Server(a.build, sock, os.path.join(proj, "blank.kicad_pcb"), env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up")
    mcp = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        n = [0]

        def part(lib, value):
            n[0] += 1
            err, t = mcp.tool("sch_add_part", {"lib_id": lib, "value": value, "x": 25.4 + 50.8 * (n[0] % 5), "y": 25.4 + 12.7 * n[0]})
            if err:
                check(False, t[:120])
            return re.match(r"added (\S+) ", t).group(1)

        def sim(args, show=False):
            err, t = mcp.tool("simulate", args)
            if show or err:
                print("       " + t.strip().replace("\n", "\n       ")[:2600])
            return err, t

        def lcsc(ref, num, value="Q"):
            mcp.tool("sch_set_fields", {"parts": {ref: {"LCSC": f"C{num}" if num else None, "Value": value}}})

        print("[build the circuits]")
        MTX = [(str(i + 1), nm) for i, nm in enumerate([f"Y{k}" for k in range(8)] + [f"X{k}" for k in range(16)]
                                                       + ["VDD", "VEE", "VSS", "DAT", "STB", "RST", "AX0", "AX1", "AX2", "AX3", "AY0", "AY1", "AY2"])]
        for name, pins in (("BJTX", [("1", "B"), ("2", "E"), ("3", "C")]), ("BJTD", [("1", "E1"), ("2", "B1"), ("3", "C2"), ("4", "E2"), ("5", "B2"), ("6", "C1")]),
                           ("LEDX", [("1", "K"), ("2", "A")]), ("FUSX", [("1", "1"), ("2", "2")]), ("CHIP", [("1", "IN"), ("2", "OUT"), ("3", "GND"), ("4", "AUX")]),
                           ("MTX", MTX), ("SWNO", [("1", "NO1"), ("2", "COM1"), ("3", "GND"), ("4", "~{IN1}"), ("5", "NC"), ("6", "NC"), ("7", "V+")]),
                           ("BJTN", [("1", "1"), ("2", "2"), ("3", "3")]), ("BJTT", [("1", "B"), ("2", "C"), ("3", "E"), ("4", "C")])):
            err, t = mcp.tool("lib_create_symbol", {"name": name, "value": name, "pins": [{"number": no, "name": nm, "type": "passive"} for no, nm in pins]})
            check(not err, f"symbol {name}")
        nets, C = {"GND": []}, {}
        for typ in ("npn", "pnp"):
            # the PNP ones upside down: the supply is negative, so every circuit reads the same with its sign
            p = typ[0].upper()
            q, rb, rc = part("kicadd:BJTX", "Q"), part("Device:R", "9.1k"), part("Device:R", "1k")
            nets.update({f"{p}S_IN": [f"{rb}.1"], f"{p}S_B": [f"{rb}.2", f"{q}.1"], f"{p}S_C": [f"{rc}.2", f"{q}.3"], f"{p}VCC": [f"{rc}.1"]})
            nets["GND"].append(f"{q}.2")
            C[typ, "switch"] = (q, rb, rc)
            q, r1, r2, re_, rc = part("kicadd:BJTX", "Q"), part("Device:R", "47k"), part("Device:R", "10k"), part("Device:R", "1k"), part("Device:R", "4.7k")
            nets.update({f"{p}D_B": [f"{r1}.2", f"{r2}.1", f"{q}.1"], f"{p}D_E": [f"{q}.2", f"{re_}.1"], f"{p}D_C": [f"{q}.3", f"{rc}.2"]})
            nets[f"{p}VCC"] += [f"{r1}.1", f"{rc}.1"]
            nets["GND"] += [f"{r2}.2", f"{re_}.2"]
            C[typ, "divider"] = (q, r1, r2, re_, rc)
            q, rs, re_ = part("kicadd:BJTX", "Q"), part("Device:R", "10k"), part("Device:R", "1k")
            nets.update({f"{p}F_IN": [f"{rs}.1"], f"{p}F_B": [f"{rs}.2", f"{q}.1"], f"{p}F_E": [f"{q}.2", f"{re_}.1"]})
            nets[f"{p}VCC"].append(f"{q}.3")
            nets["GND"].append(f"{re_}.2")
            C[typ, "follower"] = (q, rs, re_)
            q, rb, rc = part("kicadd:BJTX", "Q"), part("Device:R", "1M"), part("Device:R", "4.7k")
            nets.update({f"{p}B_B": [f"{rb}.2", f"{q}.1"], f"{p}B_C": [f"{q}.3", f"{rc}.2"]})
            nets[f"{p}VCC"] += [f"{rb}.1", f"{rc}.1"]
            nets["GND"].append(f"{q}.2")
            C[typ, "base resistor"] = (q, rb, rc)
        dual, r1, r2, r3, r4 = part("kicadd:BJTD", "Q"), part("Device:R", "10k"), part("Device:R", "1k"), part("Device:R", "10k"), part("Device:R", "1k")
        nets.update({"U_IN1": [f"{r1}.1"], "U_B1": [f"{r1}.2", f"{dual}.2"], "U_C1": [f"{dual}.6", f"{r2}.2"], "U_IN2": [f"{r3}.1"],
                     "U_B2": [f"{r3}.2", f"{dual}.5"], "U_C2": [f"{dual}.3", f"{r4}.2"], "UVCC": [f"{r2}.1", f"{r4}.1"]})
        nets["GND"] += [f"{dual}.1", f"{dual}.4"]
        odd, r5 = part("kicadd:BJTN", "Q"), part("Device:R", "1k")
        nets.update({"O_IN": [f"{r5}.1"], "O_B": [f"{r5}.2", f"{odd}.1"]})
        nets["GND"].append(f"{odd}.2")
        tab, r6, r7 = part("kicadd:BJTT", "Q"), part("Device:R", "10k"), part("Device:R", "1k")
        nets.update({"T_IN": [f"{r6}.1"], "T_B": [f"{r6}.2", f"{tab}.1"], "T_C": [f"{tab}.4", f"{r7}.2"], "TVCC": [f"{r7}.1"]})
        nets["GND"].append(f"{tab}.3")
        led, r8 = part("kicadd:LEDX", "LED"), part("Device:R", "330")
        nets.update({"L_IN": [f"{led}.2"], "L_K": [f"{led}.1", f"{r8}.1"]})
        fuse, r9 = part("kicadd:FUSX", "1.1A"), part("Device:R", "3.3")
        nets.update({"F_IN": [f"{fuse}.1"], "F_OUT": [f"{fuse}.2", f"{r9}.1"]})
        chip, r10 = part("kicadd:CHIP", "CHIP"), part("Device:R", "1k")
        nets.update({"H_IN": [f"{chip}.1"], "H_OUT": [f"{chip}.2", f"{r10}.1"], "H_AUX": [f"{chip}.4", f"{odd}.3"]})
        mtx, rs, rl, rl2 = part("kicadd:MTX", "CH446Q"), part("Device:R", "1k"), part("Device:R", "1k"), part("Device:R", "1k")
        # Y0 driven, Y5 and X3 loaded, Y2 driven straight; X7 on no net; the pin numbers: Yn is n + 1, Xn is n + 9
        nets.update({"M_IN": [f"{mtx}.1"], "M_Y5": [f"{mtx}.6", f"{rl}.1"], "M_X3": [f"{mtx}.12", f"{rl2}.1"], "M_IN2": [f"{rs}.1"], "M_Y2": [f"{rs}.2", f"{mtx}.3"],
                     "M_VDD": [f"{mtx}.25"], "M_VEE": [f"{mtx}.26"], "M_DAT": [f"{mtx}.28"]})
        nets["GND"] += [f"{mtx}.27", f"{rl}.2", f"{rl2}.2"]
        sno, r11 = part("kicadd:SWNO", "SW"), part("Device:R", "1k")
        nets.update({"N_IN": [f"{sno}.1"], "N_OUT": [f"{sno}.2", f"{r11}.1"], "+5V": [f"{sno}.7"]})
        nets["GND"] += [f"{sno}.3", f"{r11}.2"]
        nets["GND"] += [f"{r8}.2", f"{r9}.2", f"{r10}.2", f"{chip}.3"]
        err, t = mcp.tool("sch_connect", {"nets": nets, "power": ["GND", "+5V"]})
        check(not err, "wired: " + t[:60])

        # ---------------------------------------------------------------- what the descriptions say
        print("[reading the descriptions]")
        q, rb, rc = C["npn", "base resistor"]
        for num, (mfr, _, desc, want) in PARTS.items():
            lcsc(q, num, "X")
            neg = isinstance(want, list) and "PNP" in want[0]
            err, t = mcp.tool("simulate", {"refs": [q, rb, rc], "sources": {"NVCC": -12 if neg else 12}})
            at = t.find(f"\n  {q} X (C{num}): ")
            if isinstance(want, str):
                line = next((ln for ln in t.splitlines() if ln.startswith("left out")), "")
                check(want in line and at < 0, f"C{num} {mfr}: {line[42:200] or t[:200]}")
                continue
            block = t[at:t.find("\n  every node", at)]
            miss = [w for w in want if w not in t]
            check(not err and at >= 0 and not miss, f"C{num} {mfr}: " + (" | ".join(x.strip() for x in block.strip().splitlines())[:230] if not miss else f"no {miss} in {block or t[:300]}"))

        print("[LEDs and resettable fuses]")
        for num, (mfr, sub, desc, want) in MORE.items():
            x, r = (fuse, r9) if "Fuses" in desc else (led, r8)
            lcsc(x, num, "1.1A" if x == fuse else "LED")
            err, t = mcp.tool("simulate", {"refs": [x, r], "sources": {"F_IN" if x == fuse else "L_IN": 5}})
            line = next((ln.strip() for ln in t.splitlines() if ln.strip().startswith(f"{x} ") and f"(C{num})" in ln), "")
            if isinstance(want, str):
                check(want in t and not line, f"C{num} {mfr}: " + next((ln for ln in t.splitlines() if "left out" in ln), t)[:230])
            else:
                miss = [w for w in want if w not in line]
                check(not err and not miss and "model check" not in t, f"C{num} {mfr}: " + (line[:260] if not miss else f"no {miss} in {line or t[:300]}"))
        # the curve: 3 V parts are 2.7 to 3.3 V from 1 to 20 mA, red ones 1.8 to 2.3 V
        for num, v5, lo, hi in ((2297, 3.2, 2.65, 2.85), (2297, 9.6, 2.9, 3.25), (965825, 4.95, 3.28, 3.32), (2286, 2.4, 1.75, 1.95), (2286, 8.7, 2.05, 2.2)):
            lcsc(led, num)
            err, t = sim({"refs": [led, r8], "sources": {"L_IN": v5}, "probes": ["L_K"]})
            k = op_v(t, "L_K")
            check(not err and k is not None and lo < v5 - k < hi, f"C{num} at {k and k / 330 * 1000:.2f} mA: {k is not None and v5 - k:.3f} V")
        err, t = sim({"refs": [led, r8], "sources": {"L_IN": -5}, "probes": ["L_K"]})
        k = op_v(t, "L_K")
        check(not err and k is not None and abs(k) < 1e-3 and "model check" not in t, f"backwards: off ({k} V)")
        lcsc(led, None)
        err, t = mcp.tool("simulate", {"refs": [led, r8], "sources": {"L_IN": 5}})
        check(f"models.{led}.kind names one" in t, "no LCSC number: how to give one")
        err, t = sim({"refs": [led, r8], "models": {led: {"kind": "led", "vf": 3, "if": "20m"}}, "sources": {"L_IN": 9.6}, "probes": ["L_K"]})
        k = op_v(t, "L_K")
        check(not err and abs(9.6 - k - 3) < 0.02 and "LED: Vf 3 V @20 mA" in t, f"kind led with vf, if: {9.6 - k:.3f} V at 20 mA")
        err, t = mcp.tool("simulate", {"refs": [led, r8], "models": {led: {"kind": "led"}}, "sources": {"L_IN": 5}})
        check(f"models.{led}.vf" in t, "kind led without vf: asked for")
        lcsc(fuse, 269119, "1.1A")
        err, t = sim({"refs": [fuse, r9], "sources": {"F_IN": 5}, "probes": ["F_OUT"]})
        v = op_v(t, "F_OUT")
        line = next((ln.strip() for ln in t.splitlines() if ln.strip().startswith(f"{fuse} I hold")), "")
        check(not err and abs(v - 5 * 3.3 / 3.51) < 1e-3 and "/ 1.1 A" in line and "[over its rating]" in line, f"fuse: {v} V behind it; {line}")
        err, t = sim({"refs": [fuse, r9], "models": {fuse: {"r": "40m"}}, "sources": {"F_IN": 3}, "probes": ["F_OUT"]})
        check(not err and abs(op_v(t, "F_OUT") - 3 * 3.3 / 3.34) < 1e-3 and "40 mΩ (models)" in t and "[over its rating]" not in t, "fuse: models r, under its hold current")

        print("[analog switches: the closed pins given]")
        srcs = {"M_IN": 5, "M_VDD": 5, "M_VEE": 0}

        def msim(on, extra=None, **kw):
            args = {"refs": [mtx, rs, rl, rl2], "models": {mtx: {"on": on, **(extra or {})}}, "sources": srcs, "probes": ["M_X3", "M_Y5"]}
            return sim({**args, **kw})
        for num, (mfr, _, desc, want) in SWITCHES.items():
            lcsc(mtx, num, mfr)
            err, t = msim([["Y0", "X3"]])
            miss = [w for w in want if w not in t]
            check(not err and not miss and "model check" not in t, f"C{num} {mfr}: " + ("; ".join(w.strip() for w in want) if not miss else f"no {miss} in {t[:1500]}"))
        lcsc(mtx, 109471, "CH446Q")
        err, t = msim([["Y0", "X3"]])
        x3, y5 = op_v(t, "M_X3"), op_v(t, "M_Y5")
        check(not err and abs(x3 - 5 * 1000 / 1045) < 1e-3 and abs(y5) < 1e-3 and "1 closed (models on): Y0 (1) - X3 (12); every other pin open" in t,
              f"one point, Ron against the load: X3 {x3} V, Y5 open {y5} V")
        for how, on in (("names", [["Y0", "X3"], ["X3", "Y5"]]), ("numbers", [["1", 12], [6, "12"]])):
            err, t = msim(on)
            x3, y5 = op_v(t, "M_X3"), op_v(t, "M_Y5")
            both = 1 / (1 / 1000 + 1 / 1045)   # X3's load beside Y5's behind its switch
            want5 = 5 * both / (45 + both)
            check(not err and abs(x3 - want5) < 1e-3 and abs(y5 - want5 * 1000 / 1045) < 1e-3, f"two Y on one X, by {how}: X3 {x3} V, Y5 {y5} V")
        err, t = msim([["Y0", "X7"], ["X7", "Y5"]])
        y5 = op_v(t, "M_Y5")
        check(not err and abs(y5 - 5 * 1000 / 1090) < 1e-3, f"two Y joined by an X on no net: Y5 {y5} V")
        err, t = msim([["Y0", "X3"], ["Y2", "X9"], ["X9", "Y5"]], sources={**srcs, "M_IN2": 2})
        x3, y5 = op_v(t, "M_X3"), op_v(t, "M_Y5")
        check(not err and abs(x3 - 5 * 1000 / 1045) < 1e-3 and abs(y5 - 2 * 1000 / 2090) < 1e-3, f"two paths at once: X3 {x3} V, Y5 {y5} V")
        # the same circuit with the subckt one would write by hand (the tester's)
        hand = {mtx: {"subckt": "MTXH", "pins": ["Y0", "Y2", "Y5", "X3"], "lib": ".subckt MTXH y0 y2 y5 x3\nR1 y0 x3 45\nC1 y0 0 12.5p\nC2 x3 0 12.5p\nR2 y2 y5 45\n"
                                                                              "C3 y2 0 12.5p\nC4 y5 0 12.5p\n.ends"}}
        ac = {"ac": {"from": "10k", "to": "1G", "points": 100}, "sources": {**srcs, "M_IN2": "dc 2 ac 1", "M_IN": 5}, "probes": ["M_Y2"]}

        def f3(t):
            m = re.search(r"-3 dB at ([\d.]+) (k|M|G)?Hz", t)
            return float(m.group(1)) * {"k": 1e3, "M": 1e6, "G": 1e9, None: 1}[m.group(2)] if m else 0
        err, t = msim([["Y0", "X3"], ["Y2", "Y5"]], **ac)
        err2, t2 = msim([], models=hand, **ac)
        # 1 kΩ into 25 pF and 1045 Ω: about 12.5 MHz
        check(not err and not err2 and 11.5e6 < f3(t) < 13.5e6 and abs(f3(t) / f3(t2) - 1) < 0.02, f"bandwidth {f3(t) / 1e6:.2f} MHz, a subckt by hand {f3(t2) / 1e6:.2f} MHz")
        err, t = msim([["Y0", "X3"]], {"ron": 200, "con": "10p"})
        check(not err and abs(op_v(t, "M_X3") - 5 * 1000 / 1200) < 1e-3 and "\n    given: Ron 200 Ω, C 10 pF\n" in t and "from the index" not in t and "the 10 pF split" in t, "ron and con given")
        err, t = msim([["Y0", "X3"]], {"con": 0})
        check(not err and "no capacitance: it does not limit" in t, "con 0: none")
        check("analog switch (" + mtx + "): Ron vs signal and supply voltage, off leakage and feedthrough capacitance (no isolation to read from this), charge injection, crosstalk, switching time" in t,
              "what is not modelled is said")
        err, t = msim([])
        check(not err and "all open (models on)" in t and abs(op_v(t, "M_X3")) < 1e-3, "on []: all open")

        err, t = mcp.tool("simulate", {"refs": [mtx, rs, rl, rl2], "models": {mtx: {"ron": 60}}, "sources": {"M_IN2": 5}, "probes": ["M_Y2"]})
        line = next((ln for ln in t.splitlines() if ln.startswith("left out")), "")
        check(not err and f"models {{\"{mtx}\":{{\"on\":[[\"Y0\",\"X0\"]]}}}}" in line and "Y0, Y1, Y2, Y3, Y4, Y5, Y6, Y7, ... (37)" in line and "in its registers" in line and f"\n  {mtx} " not in t,
              "without on: left out, " + line[42:400])
        check(f"models.{mtx}: ron unused, {mtx} is left out" in t, "... its ron unused: said")
        for on, want in ((["Y9", "X3"], "no pin Y9 (closest: Y0, Y1, Y2)"), (["Y0", "x33"], "no pin x33 (closest: X3, "), (["Y0", 1], '["Y0",1] is one pin twice')):
            err, t = msim([on])
            check(err and f"models.{mtx}.on: " in t and want in t, "refused: " + t.strip()[:120])
        err, t = msim([["Y0", "X3"], ["12", "1"]])
        check(err and "is there twice" in t, "refused: " + t.strip()[:120])
        err, t = msim([["Y0", "X3", "X4"]])
        check(err and "pairs of pins" in t, "refused: " + t.strip()[:120])
        err, t = msim([["Y0", "X3"]], {"ron": 0})
        check(err and ".ron: over 0" in t, "ron 0: refused")
        lcsc(mtx, 61005, "NORON")
        err, t = mcp.tool("simulate", {"refs": [mtx, rs, rl, rl2], "models": {mtx: {"on": [["Y0", "X3"]]}}, "sources": {"M_IN2": 5}, "probes": ["M_Y2"]})
        check(f"no on-resistance in its data (models.{mtx}.ron)" in t, "no resistance: no model, and what to give")
        err, t = mcp.tool("simulate", {"refs": [mtx, rs, rl, rl2], "sources": {"M_IN2": 5}, "probes": ["M_Y2"]})
        check("Its on-resistance is not in the data either: ron" in t, "neither on nor a resistance: both asked for at once")
        lcsc(mtx, 61006, "CD74HC4051PWR")
        err, t = msim([["Y0", "X3"]], {"ron": 70})
        check(not err and abs(op_v(t, "M_X3") - 5 * 1000 / 1070) < 1e-3, "another class in the index: on makes it a switch")
        lcsc(mtx, None, "CH446Q")
        err, t = msim([["Y0", "X3"]], {"kind": "switch", "ron": 45})
        check(not err and abs(op_v(t, "M_X3") - 5 * 1000 / 1045) < 1e-3 and "in its data" in t, "no LCSC number: kind switch")
        err, t = msim([["Y0", "X3"]], {"ron": 45}, models={mtx: {"kind": "switch", "ron": 45}})
        check(f"{mtx} CH446Q (an analog switch: which of its pins" in t, "kind switch without on: asked for")
        # its usual names, other than X and Y; a pin name with an overbar; one on two pins
        err, t = mcp.tool("simulate", {"refs": [sno, r11], "models": {sno: {"kind": "switch", "ron": 5}}, "sources": {"N_IN": 5}, "probes": ["N_OUT"]})
        check('[["NO1","COM1"]]' in t and "Its pins: NO1, COM1, GND, IN1, 5, 6, V+" in t, "the line to copy has its own names: NO1, COM1")
        err, t = mcp.tool("simulate", {"refs": [sno, r11], "models": {sno: {"kind": "switch", "ron": 5, "on": [["NC", "COM1"]]}}, "sources": {"N_IN": 5}})
        check(err and "NC is 2 pins (5, 6): give the number" in t, "a name on two pins: refused")

        print("[analog switches: signals past the supply]")
        lcsc(mtx, 109471, "CH446Q")
        err, t = msim([["Y0", "X3"]], sources={**srcs, "M_IN": 6.5})
        check(not err and f"model check: {mtx}'s Y0 (1) over VDD (25) by up to 1.5 V at the operating point, 1 more of its closed pins past its supply too (limit: 0.3 V for 1%): the real part clamps there" in t,
              "over VDD: " + next((ln for ln in t.splitlines() if ln.startswith("model check")), "not said"))
        err, t = msim([["Y0", "X3"]], sources={**srcs, "M_IN": -3})
        check(not err and "Y0 (1) under VEE (26) by up to 3 V" in t, "under VEE")
        err, t = msim([["Y0", "X3"]], sources={**srcs, "M_IN": -3, "M_VEE": -5})
        check(not err and "model check" not in t, "-3 V with VEE at -5 V: fine")
        err, t = msim([["Y0", "X3"]], sources={"M_IN": "sin(2.5 4 1k)", "M_VDD": 5, "M_VEE": 0}, tran={"stop": "2m", "step": "5u"})
        check(not err and re.search(r"model check: \S+ Y0 \(1\) over VDD \(25\) by up to 1.5 V for .* of the run", t) is not None, "over time: how long")
        err, t = msim([["Y0", "X3"]], sources={"M_IN": 5})
        check(not err and "model check" not in t and f"note: {mtx}'s supply (VDD (25)) has no voltage here: its signals are not checked against it" in t, "no supply given: runs, not checked, said")
        err, t = msim([["Y0", "X3"]], sources={"M_IN": 5, "M_VDD": 0, "M_VEE": 0})
        check(not err and "over VDD (25) by up to 5 V" in t, "its supply at 0 V: said")
        err, t = sim({"refs": [sno, r11], "models": {sno: {"kind": "switch", "ron": 5, "on": [["NO1", "COM1"]]}}, "sources": {"N_IN": 6}, "probes": ["N_OUT"]})
        check(not err and "over V+ (7) by up to 1 V" in t and "+5V dc 5 (from its name)" in t, "a supply by its net's name: " + "; ".join(ln for ln in t.splitlines() if ln.startswith(("model check", "note:", "sources")))[:200])

        print("[a probe no model reaches]")
        sub = {chip: {"subckt": "THRU", "lib": ".subckt THRU a b g\nR1 a b 10\nR2 b g 1Meg\n.ends", "pins": ["IN", "OUT", "GND"]}}
        err, t = mcp.tool("simulate", {"refs": [chip, r10], "models": sub, "sources": {"H_IN": 5}, "probes": ["H_OUT", "H_AUX"]})
        check(err and "no such vector" not in t and f"probes: H_AUX cannot be measured: its only modelled part is there by a pin the model does not use ({chip}.4)" in t, "by a pin its subckt leaves out: " + t.splitlines()[0][:220])
        err, t = mcp.tool("simulate", {"refs": [chip, r10], "sources": {"H_OUT": 5}, "probes": ["H_IN"]})
        check(err and "H_IN cannot be measured: no part on it has a model" in t, "no model at all: " + t.splitlines()[0][:160])
        err, t = sim({"refs": [chip, r10], "models": sub, "sources": {"H_IN": 5}, "attach": "R9 {H_AUX} 0 1k", "probes": ["H_OUT", "H_AUX"]})
        check(not err and op_v(t, "H_AUX") is not None, "attach puts something on it: measured")

        # ---------------------------------------------------------------- four circuits
        def supply(typ, v):
            return v if typ == "npn" else -v

        def ref_model(typ, q):
            return {q: {"subckt": "KDREF", "lib": f".subckt KDREF c b e\nQ1 c b e REF\n{REF[typ]}\n.ends", "pins": ["C", "B", "E"]}}
        probe = {"switch": "S_C", "divider": "D_C", "follower": "F_E", "base resistor": "B_C"}
        # the voltage (its size) at an hFE of 100, 300 and 40, Vcc 10 / 12 / 10 / 12 V
        for typ in ("npn", "pnp"):
            p = typ[0].upper()
            for what, vcc, src in (("switch", 10, {"S_IN": 10}), ("divider", 12, {}), ("follower", 10, {"F_IN": 5}), ("base resistor", 12, {})):
                refs = list(C[typ, what])
                srcs = {f"{p}VCC": supply(typ, vcc), **{p + k: supply(typ, v) for k, v in src.items()}}
                net = p + probe[what]
                lcsc(refs[0], None)
                err, t = sim({"refs": refs, "models": ref_model(typ, refs[0]), "sources": srcs, "probes": [net]})
                ref = abs(op_v(t, net) or 0)
                got = {}
                for hfe in (40, 100, 300):
                    m = {refs[0]: {"kind": typ, "hfe": hfe, "ic": 0.2, "vceo": 40, "vce_sat": 0.3, "ft": "300Meg"}}
                    err, t = sim({"refs": refs, "models": m, "sources": srcs, "probes": [net]})
                    v = op_v(t, net)
                    got[hfe] = abs(v) if v is not None and (v > 0) == (typ == "npn") else None
                    if err or "model check:" in t or "hFE an estimate" in t:
                        check(False, f"{typ} {what} hFE {hfe}: " + t[:200])
                said = f"{typ} {what}: " + ", ".join(f"hFE {h} {v} V" for h, v in got.items()) + f"; the public model {ref} V"
                if None in got.values():
                    check(False, said)
                elif what == "switch":
                    check(all(abs(v - ref) < 0.05 for v in got.values()), said)
                elif what == "base resistor":
                    # Ic = hFE x 11.3 µA: from nearly off to saturated
                    check(got[40] > 9 and 5 < got[100] < 7.5 and got[300] < 0.4, said)
                else:
                    check(abs(got[100] - ref) < 0.08 * ref and got[40] != got[300], said)

        # ---------------------------------------------------------------- the low / high hFE
        print("[hFE estimated: low and high side by side]")
        refs = list(C["npn", "base resistor"])
        lcsc(refs[0], 20526, "MMBT3904")
        err, t = sim({"refs": refs, "sources": {"NVCC": 12}, "probes": ["NB_C"]}, show=True)
        m = re.search(r"hFE an estimate: \S+ \(100, unlabelled in the data\); the operating point: NB_C ([\d.]+) V \[hFE 50: ([\d.]+) V, hFE 200: ([\d.]+) (m?)V\]", t)
        check(m and float(m.group(2)) > 8.5 and 5 < float(m.group(1)) < 7.5 and float(m.group(3)) * (1e-3 if m.group(4) else 1) < 2.5, "a base resistor alone: " + (m.group(0) if m else "not said"))
        check(m and abs(op_v(t, "NB_C") - float(m.group(1))) < 1e-3, "its middle value is the result's")
        i, e, s = (t.find(x) for x in ("\n    from the index: ", "\n    estimated: ", "\n    assumed (typical, not in the data): "))
        check(0 < i < e < s, "three lines: from the index, estimated, assumed")
        check("bipolar transistor (" in t and "hFE vs current" in t, "what is not modelled is said")
        check(f"{refs[0]} Vce" in t and "/ 40 V" in t and f"{refs[0]} Ic" in t and f"{refs[0]} Pd" in t, "ratings: Vce, Ic, Pd against the data's")
        sw = list(C["npn", "switch"])
        lcsc(sw[0], 20526, "MMBT3904")
        err, t = sim({"refs": sw, "sources": {"NVCC": 10, "NS_IN": 10}, "probes": ["NS_C"]})
        check(not err and re.search(r"the probes move by [\d.]+ mV at most \(NS_C\) between hFE 50 and hFE 200", t) is not None, "a switch: one line, how little it moves")
        err, t = sim({"refs": refs, "models": {refs[0]: {"hfe": 150}}, "sources": {"NVCC": 12}, "probes": ["NB_C"]})
        check(not err and "hFE an estimate" not in t and "given: hFE 150" in t, "models.hfe: taken as given, one run")
        err, t = sim({"refs": sw + refs, "sources": {"NVCC": 10, "NS_IN": 10}, "probes": ["NS_C", "NB_C"]})
        check(not err and "all low together (50, 50), all high together (200, 200), not a worst case" in t and re.search(r"NB_C [\d.]+ V \[low: ", t) is not None,
              "two transistors: low together, high together")

        # ---------------------------------------------------------------- transient, model check
        print("[a switch, over time]")
        err, t = sim({"refs": sw, "sources": {"NVCC": 10, "NS_IN": "pulse(0 5 5u 10n 10n 10u 20u)"}, "tran": {"stop": "15u", "step": "5n", "window": "3u"},
                      "probes": ["NS_C"]})
        o = tran(t, "NS_C")
        check(not err and o and o["max"] > 9.9 and o["avg"] < 0.2 and o["min"] > 0 and "model check:" not in t, f"off {o and o['max']} V, on {o and o['avg']} V")
        check("before t = 0: off there at every hFE" in t, "off at the start: said, nothing compared")
        err, t = sim({"refs": sw, "sources": {"NVCC": 10, "NS_IN": 0}, "probes": ["NS_C"]})
        v = op_v(t, "NS_C")
        check(not err and v is not None and v > 9.999 and "off there at every hFE" in t, f"base at 0 V: off ({v} V)")
        err, t = sim({"refs": refs, "models": {refs[0]: {"ic": "5m", "hfe": 300}}, "sources": {"NVCC": 12}})
        check(not err and re.search(refs[0] + r" Pd [^\n]*", t) is not None, "ratings with a given Ic")
        err, t = sim({"refs": sw, "models": {sw[0]: {"ic": "5m"}}, "sources": {"NVCC": 10, "NS_IN": 10}})
        line = next((ln for ln in t.splitlines() if ln.strip().startswith(sw[0] + " Ic")), "")
        check(not err and "[over its rating]" in line, "10 mA through a 5 mA transistor: " + line.strip())

        # ---------------------------------------------------------------- pins
        print("[pins]")
        d = {dual: {"kind": "npn", "hfe": 100, "ic": 0.2}}
        err, t = sim({"refs": [dual, r1, r2, r3, r4], "models": d, "sources": {"UVCC": 5, "U_IN1": 5, "U_IN2": 0}, "probes": ["U_C1", "U_C2"]})
        c1, c2 = op_v(t, "U_C1"), op_v(t, "U_C2")
        check(not err and c1 is not None and c1 < 0.3 and c2 > 4.99 and "2 alike" in t, f"a dual by its pin names: 1 on ({c1} V), 2 off ({c2} V)")
        lcsc(dual, 17, "EMX1")
        err, t = sim({"refs": [dual, r1, r2, r3, r4], "sources": {"UVCC": 5, "U_IN1": 0, "U_IN2": 5}, "probes": ["U_C1", "U_C2"]})
        check(not err and op_v(t, "U_C1") > 4.99 and op_v(t, "U_C2") < 0.3 and "2 alike" in t, "a dual NPN from the index")
        err, t = mcp.tool("simulate", {"refs": [odd, r5], "models": {odd: {"kind": "npn", "hfe": 100}}, "sources": {"O_IN": 5}})
        check("transistor pins not named B / C / E" in t, "pins without names: no model, and why")
        err, t = sim({"refs": [tab, r6, r7], "models": {tab: {"kind": "npn", "hfe": 100}}, "sources": {"TVCC": 5, "T_IN": 5}, "probes": ["T_C"]})
        v = op_v(t, "T_C")
        check(not err and v is not None and v < 0.3 and "Ic(max) 200 mA" in t, f"collector on its tab only: conducts ({v} V); no Ic: assumed, said")
        err, t = mcp.tool("simulate", {"refs": [tab, r6, r7], "models": {tab: {"kind": "npn"}}, "sources": {"TVCC": 5, "T_IN": 5}})
        check(".hfe)" in t and "no hFE" in t, "kind npn without hfe: asked for")
    finally:
        mcp.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

"""Schematic editing end to end (headless): power symbols, sch_move, sch_wire, run_erc, lib_register.

usage: python3 -I sch_edit_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

Blank project (m5_e2e's: Device symbols, a 60 x 40 mm board, no power library):
  * sch_connect power: GND / +3V3 get power symbols (made here: no library), the nets are right,
    the #PWR symbols are not parts (summary, netlist); sch_add_part lib_id power:GND works too
  * sch_move dx/dy, rotation, x/y: the nets stay the same; sch_disconnect takes a power symbol off
  * sch_wire: an L to a pin joins that pin's net; a T onto its middle adds a junction
  * run_erc lists violations; lib_register adds a .kicad_sym and a .pretty to the project tables
  * save, restart: the same netlist from the file; sync_pcb brings no #PWR footprints
  * set_rules assign before the first sync: kept, said so, and GND is in the class after sync_pcb
"""

import argparse
import hashlib
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, check, make_project  # noqa: E402

FP = "fp:SolderJumper-2"


def netlist(mcp):
    err, text = mcp.tool("sch_netlist")
    nets = {}
    for line in text.splitlines()[1:]:
        if line.startswith(("unconnected", "no-connect")):
            continue
        name, _, pins = line.partition(":")
        nets[name.strip()] = set(pins.split())
    return nets


def pins_of(mcp, ref):
    err, t = mcp.tool("sch_part", {"ref": ref})
    out = {}
    for m in re.finditer(r"^\s+(\S+) .*?@(-?[\d.]+),(-?[\d.]+)(?: -> (\S+))?", t, re.M):
        out[m.group(1)] = (float(m.group(2)), float(m.group(3)), m.group(4))
    return out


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
    proj = make_project(a.kicad, work)

    pretty = os.path.join(proj, "fp.pretty")
    os.makedirs(pretty)
    src_fp = os.path.join(a.kicad, "demos", "pic_programmer", "libs", "pic_programmer_fp.pretty",
                          "SolderJumper-2_P1.3mm_Open_TrianglePad1.0x1.5mm.kicad_mod")
    shutil.copy(src_fp, os.path.join(pretty, "SolderJumper-2.kicad_mod"))
    open(os.path.join(proj, "fp-lib-table"), "w", encoding="utf-8").write(
        '(fp_lib_table\n  (version 7)\n  (lib (name "fp")(type "KiCad")(uri "${KIPRJMOD}/fp.pretty")'
        '(options "")(descr ""))\n)\n')
    # libraries on disk but not in the tables yet (lib_register)
    os.makedirs(os.path.join(proj, "mylib", "Mine.pretty"))
    shutil.copy(os.path.join(proj, "Device.kicad_sym"), os.path.join(proj, "mylib", "Mine.kicad_sym"))
    shutil.copy(src_fp, os.path.join(proj, "mylib", "Mine.pretty", "Jumper.kicad_mod"))

    sock = os.path.join(work, "s.sock")
    env = dict(os.environ, KICAD_RUN_FROM_BUILD_DIR="1", KICADD_LCSC_OFFLINE="1")
    server = Server(a.build, sock, os.path.join(proj, "blank.kicad_pcb"), env, os.path.join(work, "server.log"))
    mcp_cmd = [os.path.join(a.build, "kicadd-mcp"), "--socket", sock, "--stdio"]

    check(server.start(), "api-server up on the blank project")
    mcp = Mcp(mcp_cmd, env)
    try:
        print("[power symbols]")
        refs = {}
        for key, lib, value, x, y in (("R", "Device:R", "10k", 50.8, 50.8), ("C", "Device:C", "100n", 101.6, 50.8)):
            err, t = mcp.tool("sch_add_part", {"lib_id": lib, "value": value, "footprint": FP, "x": x, "y": y})
            refs[key] = re.match(r"added (\S+) ", t).group(1)
            check(not err, t.splitlines()[0][:90])
        r1, c1 = refs["R"], refs["C"]
        err, t = mcp.tool("sch_connect", {"nets": {"N1": [f"{r1}.2", f"{c1}.1"], "GND": [f"{c1}.2"],
                                                    "+3V3": [f"{r1}.1"]},
                                           "power": ["GND", "+3V3"]})
        check(not err and t.startswith("4 pin(s) connected"), "sch_connect with power: " + t[:60])
        nets = netlist(mcp)
        check(nets.get("/N1") == {f"{r1}.2", f"{c1}.1"}, f"N1 {nets.get('N1')}")
        check(nets.get("GND") == {f"{c1}.2"} and nets.get("+3V3") == {f"{r1}.1"},
              f"GND {nets.get('GND')}, +3V3 {nets.get('+3V3')} (power symbols)")
        err, t = mcp.tool("sch_summary")
        check("#PWR" not in t, "the power symbols are not listed as parts")
        err, t = mcp.tool("sch_add_part", {"lib_id": "power:GND", "x": 127, "y": 76.2})
        check(not err and t.startswith("added #PWR"), "sch_add_part power:GND: " + t.splitlines()[0][:70])
        before = netlist(mcp)

        print("[sch_move]")
        err, t = mcp.tool("sch_move", {"ref": r1, "dx": 25.4, "dy": 12.7})
        check(not err and t.startswith("moved"), t.splitlines()[0][:80])
        check(netlist(mcp) == before, "nets unchanged after dx/dy")
        p = pins_of(mcp, r1)
        check(abs(p["1"][0] - 76.2) < 0.01, f"R pin 1 moved with it {p['1'][:2]}")
        err, t = mcp.tool("sch_move", {"ref": r1, "rotation": 90})
        q = pins_of(mcp, r1)
        check(not err and netlist(mcp) == before, "nets unchanged after rotation 90")
        check(q["1"][1] == q["2"][1] and q["1"][0] != q["2"][0], f"rotated: pins side by side {q['1'][:2]} {q['2'][:2]}")
        err, t = mcp.tool("sch_move", {"ref": c1, "x": 152.4, "y": 101.6})
        check(not err and "@152.4,101.6" in t.splitlines()[0] and netlist(mcp) == before, "x/y: " + t.splitlines()[0][:80])
        err, t = mcp.tool("sch_move", {"ref": "Q9", "dx": 1})
        check(err and "no part or sheet Q9" in t, "unknown part refused")

        print("[sch_disconnect a power pin]")
        err, t = mcp.tool("sch_disconnect", {"pins": [f"{c1}.2"]})
        nets = netlist(mcp)
        check(not err and f"{c1}.2" not in set().union(*nets.values()), "C pin 2 off GND (its power symbol gone)")
        err, t = mcp.tool("sch_connect", {"nets": {"GND": [f"{c1}.2"]}, "power": ["GND"]})
        check(not err and netlist(mcp) == before, "reconnected")

        print("[sch_delete takes the part's power symbols]")
        def erc_count(check_name):
            _, t = mcp.tool("run_erc", {})
            return t.count(check_name)
        unconnected = erc_count("pin_not_connected")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "47", "footprint": FP, "x": 177.8, "y": 50.8})
        r7 = re.match(r"added (\S+) ", t).group(1)
        err, t = mcp.tool("sch_connect", {"nets": {"+5V": [f"{r7}.1"], "GND": [f"{r7}.2"]}, "power": ["+5V", "GND"]})
        check(not err, "connected to +5V / GND with power symbols")
        err, t = mcp.tool("sch_delete", {"refs": [r7]})
        check(not err and erc_count("pin_not_connected") == unconnected and "+5V" not in netlist(mcp),
              "deleted: its power symbols went with it (no new pin_not_connected, no +5V)")

        print("[sch_connect: all or none]")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "47", "footprint": FP, "x": 177.8, "y": 76.2})
        r8 = re.match(r"added (\S+) ", t).group(1)
        before = netlist(mcp)
        err, t = mcp.tool("sch_connect", {"nets": {"N7": [f"{r8}.1"], "N8": [f"{c1}.1"]}})
        check(err and f"{c1}.1 is already on net /N1" in t and "nothing connected (all or none)" in t,
              "one pin on another net: refused, with its net: " + t.replace("\n", " | ")[:140])
        check(netlist(mcp) == before, f"{r8}.1 not connected either")
        err, t = mcp.tool("sch_connect", {"nets": {"N7": [f"{r8}.1"], "N9": [f"{r8}.1"]}})
        check(err and "given for two nets: N7 and N9" in t, "a pin in two nets of one call: said")
        # partial: what fits is connected, only the pin at fault said (S1 / S2 lost 30-70 pins to one)
        err, t = mcp.tool("sch_connect", {"nets": {"N7": [f"{r8}.1"], "N8": [f"{c1}.1"], "N10": [f"{r8}.2"]}, "partial": True})
        print("      ", t.replace("\n", " | ")[:220])
        nl = netlist(mcp)
        check(not err and t.startswith("2 pin(s) connected") and f"error: {c1}.1 is already on net /N1" in t
              and "partial: 2 connected, 1 not" in t and nl.get("/N7") == {f"{r8}.1"} and nl.get("/N10") == {f"{r8}.2"},
              f"partial: {r8}.1 / {r8}.2 connected, {c1}.1 (on /N1) said and left")
        check("undo takes them back one edit at a time (2 edits)" in t, "the undo steps said")
        mcp.tool("undo", {"target": "schematic"})
        mcp.tool("undo", {"target": "schematic"})
        check(netlist(mcp) == before, "two undos: as before")
        mcp.tool("sch_delete", {"refs": [r8]})

        print("[sch_connect: a label's text over a part]")
        ra = re.match(r"added (\S+) ", mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "1", "x": 203.2, "y": 127, "rotation": 90})[1]).group(1)
        rb = re.match(r"added (\S+) ", mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "2", "x": 215.9, "y": 127, "rotation": 90})[1]).group(1)
        pa, pb = pins_of(mcp, ra), pins_of(mcp, rb)
        right = max(pa.values(), key=lambda v: v[0])   # ra's pin facing rb
        pin_r = next(k for k, v in pa.items() if v == right)
        err, t = mcp.tool("sch_connect", {"nets": {"A_RATHER_LONG_NET_NAME": [f"{ra}.{pin_r}"]}})
        check(not err and "overlaps other text or a part there" in t,
              f"{ra}.{pin_r}'s label would run over {rb}: connected, said: " + t.replace("\n", " | ")[:150])
        pin_l = next(k for k, v in pa.items() if v != right)
        err, t = mcp.tool("sch_connect", {"nets": {"S": [f"{ra}.{pin_l}"]}})
        check(not err and "overlaps" not in t, f"a short label on {ra}'s free side: no warning " + t.replace("\n", " | ")[:200])
        mcp.tool("sch_delete", {"refs": [ra, rb]})

        print("[sch_connect: a label moved out of another's way, no wire through a pin]")
        def add(value, x, y, rot):
            return re.match(r"added (\S+) ", mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": value, "x": x, "y": y,
                                                                        "rotation": rot})[1]).group(1)
        rh = add("3", 203.2, 152.4, 90)
        p1 = max(pins_of(mcp, rh).items(), key=lambda kv: kv[1][0])        # rh's right pin
        ri = add("4", p1[1][0] + 3.81, p1[1][1] - 7.62, 0)                # its bottom pin's label would cross AA's
        p2 = max(pins_of(mcp, ri).items(), key=lambda kv: kv[1][1])
        err, t = mcp.tool("sch_connect", {"nets": {"AA": [f"{rh}.{p1[0]}"], "BB": [f"{ri}.{p2[0]}"]}})
        mcp.tool("sch_save")
        doc = open(os.path.join(proj, "blank.kicad_sch"), encoding="utf-8").read()
        bb = re.search(r'\(label "BB"\s*\(at ([\d.-]+) ([\d.-]+)', doc)
        check(not err and "overlaps" not in t and bb and abs(float(bb.group(2)) - (p2[1][1] + 5.08)) < 0.01,
              f"BB's text would lie over AA's at 2.54 mm: put 5.08 mm out instead ({bb and bb.group(2)}, pin at {p2[1][1]})")
        re_ = add("5", 203.2, 177.8, 90)
        pe = max(pins_of(mcp, re_).items(), key=lambda kv: kv[1][0])
        rf = add("6", pe[1][0] + 2.54 + 3.81, pe[1][1], 90)               # its left pin where re_'s stub would end
        err, t = mcp.tool("sch_connect", {"nets": {"T": [f"{re_}.{pe[0]}"]}})
        check(err and "no free spot" in t and "T" not in netlist(mcp) and "/T" not in netlist(mcp),
              f"the stub's end on {rf}'s pin: refused, not run on through it (that would put {rf} on T)")
        mcp.tool("sch_delete", {"refs": [rh, ri, re_, rf]})

        print("[sch_connect: a stub made earlier in the same call is in the way]")
        rg = add("7", 203.2, 203.2, 90)
        pg = max(pins_of(mcp, rg).items(), key=lambda kv: kv[1][0])        # rg's right pin
        rk = add("8", pg[1][0] + 5.08 + 3.81, pg[1][1], 90)               # rk's left pin 5.08 mm across
        pk = min(pins_of(mcp, rk).items(), key=lambda kv: kv[1][0])
        before = netlist(mcp)
        err, t = mcp.tool("sch_connect", {"nets": {"P1": [f"{rg}.{pg[0]}"], "P2": [f"{rk}.{pk[0]}"]}})
        check(err and f"{rk}.{pk[0]} (P2): no free spot" in t and f"the stub of {rg}.{pg[0]} (P1) made in this call" in t
              and netlist(mcp) == before,
              "the second stub would end on the first's: refused at the root, named: " + t.replace("\n", " | ")[:220])
        mcp.tool("sch_delete", {"refs": [rg, rk]})
        before = netlist(mcp)

        print("[sch_wire]")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "1k", "footprint": FP, "x": 50.8, "y": 127})
        r2 = re.match(r"added (\S+) ", t).group(1)
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "2k", "footprint": FP, "x": 25.4, "y": 152.4})
        r3 = re.match(r"added (\S+) ", t).group(1)
        cp = pins_of(mcp, c1)["1"]
        rp = pins_of(mcp, r2)["1"]
        corner = (rp[0], cp[1])
        err, t = mcp.tool("sch_wire", {"points": [[rp[0], rp[1]], list(corner), [cp[0], cp[1]]]})
        print("      ", t.splitlines()[0][:110])
        check(not err and "net /N1" in t and f"{r2}.1" in t and f"{c1}.1" in t, "an L from R2.1 to C1.1 joins N1")
        # a T: from R3.1 up to the middle of the wire's first leg
        r3p = pins_of(mcp, r3)["1"]
        mid_y = round((rp[1] + corner[1]) / 2 / 1.27) * 1.27
        err, t = mcp.tool("sch_wire", {"points": [[r3p[0], r3p[1]], [r3p[0], mid_y], [rp[0], mid_y]]})
        print("      ", t.splitlines()[0][:110])
        check(not err and "1 junction" in t and f"{r3}.1" in t, "a T onto the wire: one junction, R3.1 on N1")
        nets = netlist(mcp)
        check({f"{r2}.1", f"{r3}.1"} <= nets.get("/N1", set()), f"N1 now {sorted(nets.get('N1', []))}")

        print("[wires off: sch_disconnect, sch_delete wires / dangling]")
        err, t = mcp.tool("sch_disconnect", {"pins": [f"{r2}.1"]})
        nets = netlist(mcp)
        on = {p for ps in nets.values() for p in ps}
        n1 = next((ps for ps in nets.values() if f"{c1}.1" in ps), set())
        check(not err and f"{r2}.1" not in on and f"{r3}.1" in n1,
              f"R2.1 off: its wire up to the T is gone, R3.1 and C1.1 still joined ({sorted(n1)})")
        err, t = mcp.tool("sch_delete", {"dangling": True})
        # (beta.23) the GND sch_add_part put down on nothing above is an island now: it goes, no wire does
        check(not err and t.startswith("1 deleted: 1 power symbol(s) on nothing") and "at (127, 76.2)" in t,
              "nothing left hanging but the lone GND symbol: " + t.replace("\n", " | ")[:120])
        err, t = mcp.tool("sch_wire", {"points": [[rp[0], rp[1]], [rp[0] - 5.08, rp[1]]]})
        check(not err, "a wire from R2.1 to nowhere: " + t.splitlines()[0][:60])
        err, t = mcp.tool("sch_delete", {"wires": [[rp[0] - 2.54, rp[1]]]})
        check(not err and "1 wire" in t, "sch_delete wires: a point on it deletes it: " + t[:60])
        err, t = mcp.tool("sch_delete", {"wires": [[rp[0] - 2.54, rp[1]]]})
        check(err and "no wire at" in t, "no wire there any more")
        mcp.tool("sch_wire", {"points": [[152.4, 152.4], [162.56, 152.4], [162.56, 160.02]]})
        err, t = mcp.tool("sch_delete", {"dangling": True})
        check(not err and "1 wire" in t, "dangling=true: a two-segment wire on nothing, one wire: " + t[:60])
        check(netlist(mcp) == nets, "the nets as before")
        after_wires = nets

        print("[islands: power symbols left on nothing (beta.23)]")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "1k", "footprint": FP, "x": 228.6, "y": 50.8})
        r9 = re.match(r"added (\S+) ", t).group(1)
        p2 = pins_of(mcp, r9)["2"]
        g1, g2 = (228.6, 76.2), (238.76, 76.2)
        for g in (g1, g2):
            err, t = mcp.tool("sch_add_part", {"lib_id": "power:GND", "x": g[0], "y": g[1]})
        mcp.tool("sch_wire", {"points": [[p2[0], p2[1]], [g1[0], g1[1]]]})
        err, t = mcp.tool("sch_wire", {"points": [[g1[0], g1[1]], [g2[0], g2[1]]]})
        check(f"{r9}.2" in netlist(mcp).get("GND", set()), f"{r9}.2 on GND through a wire to two GND symbols")
        err, t = mcp.tool("sch_delete", {"dangling": True, "dry_run": True})
        check(not err and "power symbol" not in t, "while a part's pin is on it: no island (" + t.splitlines()[0][:60] + ")")
        # (beta.24) a PWR_FLAG on a GND symbol by a short wire, on no part: put there on purpose to tell
        # ERC the net is driven. Not said as left by a disconnect, kept by dangling.
        flag = []
        for lib, y in (("power:PWR_FLAG", 63.5), ("power:GND", 71.12)):
            err, t = mcp.tool("sch_add_part", {"lib_id": lib, "x": 254.0, "y": y})
            flag.append(re.match(r"added (\S+) ", t).group(1))
        fp1, fp2 = (next(iter(pins_of(mcp, r).values())) for r in flag)
        err, t = mcp.tool("sch_wire", {"points": [[fp1[0], fp1[1]], [fp2[0], fp2[1]]]})
        check(not err, f"PWR_FLAG {flag[0]} and GND {flag[1]} joined by a short wire, on no part")
        err, t = mcp.tool("sch_disconnect", {"pins": [f"{r9}.2"]})
        check(not err and "left connected to no part" in t and "2 power symbol(s), 1 wire(s) (GND)" in t,
              "sch_disconnect says what it leaves on nothing: " + t.replace("\n", " | ")[:200])
        check(t.count("left connected to no part") == 1 and "PWR_FLAG" not in t,
              "the PWR_FLAG group, there before, is not said as left by the disconnect")
        err, t = mcp.tool("sch_delete", {"dangling": True, "dry_run": True})
        check(not err and "would delete" in t and "2 power symbol(s) on nothing" in t, "dry run: listed, " + t.splitlines()[0][:90])
        check("kept" in t and "PWR_FLAG" in t, "dry run: the PWR_FLAG group kept: "
              + next((l.strip() for l in t.splitlines() if "PWR_FLAG" in l), "(not said)")[:110])
        err, t = mcp.tool("sch_delete", {"dangling": True})
        check(not err and "2 power symbol(s) on nothing" in t and "1 wire(s)" in t, "dangling: the island goes: " + t.splitlines()[0][:90])
        check(all(not mcp.tool("sch_part", {"ref": r})[0] for r in flag), "the PWR_FLAG and its GND symbol still there")
        err, t = mcp.tool("sch_delete", {"dangling": True})
        check(not err and t.startswith("0 ") and "PWR_FLAG" in t, "again: nothing goes, the PWR_FLAG group said kept (" + t[:40] + ")")
        mcp.tool("sch_delete", {"refs": [r9] + flag})   # (their wire stub with them)
        err, t = mcp.tool("sch_delete", {"dangling": True})
        check(not err and t.startswith("0 ") and "PWR_FLAG" not in t, "the PWR_FLAG group gone with its wire: " + t[:50])
        check(netlist(mcp) == after_wires, "the nets as before")

        print("[sch_undo / sch_redo]")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "9k", "footprint": FP, "x": 177.8, "y": 177.8})
        r9 = re.match(r"added (\S+) ", t).group(1)
        err, t = mcp.tool("undo", {"target": "schematic"})
        check(not err and t.startswith(f"undid: add {r9}"), "undo the add: " + t.splitlines()[0])
        err, t = mcp.tool("sch_part", {"ref": r9})
        check(err, f"{r9} gone")
        err, t = mcp.tool("undo", {"target": "schematic", "redo": True})
        check(not err and t.startswith(f"redid: add {r9}"), "redo: " + t.splitlines()[0])
        err, t = mcp.tool("sch_part", {"ref": r9})
        check(not err, f"{r9} back")
        mcp.tool("sch_connect", {"nets": {"UNDO_ME": [f"{r9}.1", f"{r9}.2"]}})
        check("/UNDO_ME" in netlist(mcp) or "UNDO_ME" in netlist(mcp), "connected to UNDO_ME")
        err, t = mcp.tool("undo", {"target": "schematic"})
        check(not err and "undid: connect" in t and not any("UNDO_ME" in n for n in netlist(mcp)), "undo the connect: " + t.splitlines()[0])
        mcp.tool("undo", {"target": "schematic"})   # the add
        check(netlist(mcp) == after_wires, "undo the add again: the nets as before")
        err, t = mcp.tool("sch_disconnect", {"pins": [f"{c1}.1"]})
        check(f"{c1}.1" not in {p for ps in netlist(mcp).values() for p in ps}, "C1.1 off (its wire up to the junction)")
        err, t = mcp.tool("undo", {"target": "schematic"})
        print("      ", t.splitlines()[0][:100])
        check(not err and netlist(mcp) == after_wires, "undo the disconnect: wires and junction back, the nets as before")
        err, t = mcp.tool("undo", {"target": "schematic"})
        check(not err and "undid: delete" in t, "the edits before it are next: " + t.splitlines()[0][:60])
        mcp.tool("undo", {"target": "schematic", "redo": True})
        check(netlist(mcp) == after_wires, "redo it: the nets as before")

        print("[sch_set_fields]")
        err, before_c1 = mcp.tool("sch_part", {"ref": c1})
        err, t = mcp.tool("sch_set_fields", {"parts": {c1: {"Value": "220n", "LCSC": "C1525", "MPN": "CL05A224KO5NNNC",
                                                             "dnp": True, "exclude_from_bom": True}}})
        check(not err and t.startswith("1 part(s) changed"), "set: " + t[:60])
        err, t = mcp.tool("sch_part", {"ref": c1})
        head = t.splitlines()[0]
        check(" 220n " in head and "(C1525)" in head and "dnp" in head and "exclude_from_bom" in head,
              "value, LCSC, dnp, exclude_from_bom: " + head[:120])
        check("MPN=CL05A224KO5NNNC" in t, "a new user field MPN")
        # (beta.23) "DNP": false is dnp (any case, when true / false)
        err, t = mcp.tool("sch_set_fields", {"refs": [c1, r2], "set": {"MPN": None, "DNP": False}})
        err, t = mcp.tool("sch_part", {"ref": c1})
        check("MPN" not in t and " dnp" not in t.splitlines()[0] and "DNP=" not in t,
              "refs + set on two parts: MPN removed, \"DNP\": false turned dnp off (no field DNP)")
        err, t = mcp.tool("sch_set_fields", {"parts": {c1: {"DoNotPlace": True}}})
        check(err and "attributes are dnp" in t, "a true / false on no attribute: the attributes named: " + t.strip()[:80])
        err, t = mcp.tool("sch_set_fields", {"parts": {c1: {"Footprint": "fp:Nope"}}})
        check("has no Nope" in t, "a missing footprint is said: " + " ".join(t.split())[:90])
        err, t = mcp.tool("sch_set_fields", {"parts": {"X99": {"Value": "1"}}})
        check(err and "no part X99" in t, "an unknown part is refused")
        for _ in range(3):
            mcp.tool("undo", {"target": "schematic"})
        err, t = mcp.tool("sch_part", {"ref": c1})
        check(t == before_c1, "three sch_undo: C1 as it was")

        print("[sch_move / sch_add_part onto another net]")
        start = netlist(mcp)
        placed = []
        for x in (228.6, 254.0):
            err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "1k", "footprint": FP, "x": x, "y": 152.4})
            placed.append(re.match(r"added (\S+) ", t).group(1))
            check(not err and "placed on existing connections" not in t, "a part put down on nothing: no warning")
        ra, rb = placed
        mcp.tool("sch_connect", {"nets": {"NA1": [f"{ra}.1"], "NA2": [f"{ra}.2"], "NB1": [f"{rb}.1"]}})
        dense = netlist(mcp)
        err, t = mcp.tool("sch_move", {"ref": rb, "x": 228.6, "y": 152.4})
        print("      ", t.splitlines()[0][:160])
        check(err and "move refused" in t and f"{rb}.1: /NB1 ->" in t and f"{rb}.2: (none) -> /NA2" in t,
              "a move onto another part's pins is refused, with the per-pin diff")
        now = netlist(mcp)
        if now != dense:
            print("       before", sorted(dense.items()), "\n       after ", sorted(now.items()))
        check(now == dense, "refused: the nets as before")
        p = pins_of(mcp, rb)
        check(abs(p["1"][0] - 254.0) < 0.01, f"refused: {rb} where it was {p['1'][:2]}")
        err, t = mcp.tool("undo", {"target": "schematic"})
        check(not err and "undid: connect" in t, "the refused move is not in the history: " + t.splitlines()[0][:60])
        mcp.tool("undo", {"target": "schematic", "redo": True})
        err, t = mcp.tool("sch_move", {"ref": rb, "x": 228.6, "y": 152.4, "allow_rewire": True})
        check(not err and "rewired" in t and f"{rb}.2: (none) -> /NA2" in t, "allow_rewire: done, the diff said")
        check(netlist(mcp) != dense, "allow_rewire: the nets changed")
        mcp.tool("undo", {"target": "schematic"})
        check(netlist(mcp) == dense, "undo it")
        err, t = mcp.tool("sch_move", {"ref": rb, "dx": 25.4})
        check(not err and "rewired" not in t and netlist(mcp) == dense, "a move onto nothing goes through")
        err, t = mcp.tool("sch_wire", {"points": [[228.6, 148.59], [279.4, 148.59]]})
        print("      ", " ".join(t.split())[:200])
        check(not err and "joins named nets" in t and ("/NA1 -> /NB1" in t or "/NB1 -> /NA1" in t),
              f"sch_wire from {ra}.1 (NA1) to {rb}.1 (NB1): warned")
        mcp.tool("undo", {"target": "schematic"})
        check(netlist(mcp) == dense, "undo the wire")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "2k", "footprint": FP, "x": 228.6, "y": 152.4})
        print("      ", " ".join(t.split())[:200])
        check(not err and "placed on existing connections" in t and "-> /NA1" in t,
              "sch_add_part onto another part's pins warns")
        # sch_connect: two stubs of one call meeting (RX.2 down, RY.1 up, 5.08 mm apart)
        xy = []
        for y in (101.6, 114.3):
            err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "value": "1k", "footprint": FP, "x": 203.2, "y": y})
            xy.append(re.match(r"added (\S+) ", t).group(1))
        rx, ry = xy
        before_meet = netlist(mcp)
        err, t = mcp.tool("sch_connect", {"nets": {"MEET1": [f"{rx}.2"], "MEET2": [f"{ry}.1"]}})
        print("      ", " ".join(t.split())[:200])
        check(err and t.startswith("0 pin(s) connected") and "all or none" in t and "made in this call" in t,
              "sch_connect whose two stubs meet: refused (they would be one net), the first stub named")
        check(netlist(mcp) == before_meet, "refused: the nets as before")
        err, t = mcp.tool("sch_connect", {"nets": {"MEET1": [f"{rx}.2"]}})
        check(not err and t.startswith("1 pin(s) connected"), "one at a time: fine")
        err, t = mcp.tool("sch_connect", {"nets": {"MEET2": [f"{ry}.1"]}})
        check(err and "no free spot" in t and netlist(mcp).get("/MEET1") == {f"{rx}.2"},
              "the second alone: no room for its label there, said (not joined to MEET1)")
        for _ in range(8):   # the connect, the two adds; the add, the dx move, the connect, the two adds
            mcp.tool("undo", {"target": "schematic"})
        check(netlist(mcp) == start, "undone: the nets as before")

        print("[run_erc]")
        err, t = mcp.tool("run_erc", {"warnings": True})
        print("      ", " | ".join(t.splitlines()[:3])[:200])
        check(not err and t.startswith("ERC:"), "run_erc answers")
        check("power_pin_not_driven" in t, "the undriven power nets are reported (no PWR_FLAG)")

        print("[lib_register]")
        err, t = mcp.tool("lib_register", {"path": "mylib/Mine.kicad_sym"})
        print("      ", t.splitlines()[0][:100])
        check(not err and t.startswith("added Mine -> ${KIPRJMOD}/mylib/Mine.kicad_sym in sym-lib-table"), "symbol library added")
        check(re.search(r"\((\d+) symbol", t) and int(re.search(r"\((\d+) symbol", t).group(1)) > 10, "it has symbols")
        err, t = mcp.tool("sch_add_part", {"lib_id": "Mine:R", "footprint": FP})
        check(not err and t.startswith("added R"), "sch_add_part Mine:R: " + t.splitlines()[0][:60])
        err, t = mcp.tool("lib_register", {"path": "mylib/Mine.kicad_sym"})
        check(not err and "already" in t, "again: already there")
        err, t = mcp.tool("lib_register", {"path": "mylib/Mine.kicad_sym", "nickname": "Device"})
        check(err and "already has a library Device" in t, "a taken nickname is refused")
        err, t = mcp.tool("lib_register", {"path": os.path.join(proj, "mylib", "Mine.pretty")})
        check(not err and "fp-lib-table (1 footprint" in t, "footprint library added: " + t[:90])
        table = open(os.path.join(proj, "fp-lib-table"), encoding="utf-8").read()
        check('(name "Mine")' in table and "${KIPRJMOD}/mylib/Mine.pretty" in table, "fp-lib-table row on disk")
        err, t = mcp.tool("add_footprint", {"footprint": "Mine:Jumper", "ref": "JP?", "x": 10, "y": 10})
        check(not err and "from library table" in t, "add_footprint finds Mine:Jumper right away: " + t.splitlines()[0][:60])
        mcp.tool("undo")

        print("[save, restart, sync]")
        err, t = mcp.tool("sch_save")
        check(not err, "saved")
        mcp.close()
        server.stop()
        check(server.start(), "restarted")
        mcp = Mcp(mcp_cmd, env)
        nets = netlist(mcp)
        check(nets == after_wires, "the same nets from the file (power symbols and wires saved)")
        # S3-7: a net class assigned before the first sync is kept and applies to the synced nets
        err, t = mcp.tool("set_rules", {"classes": {"Power": {"track_width": 0.5}}, "assign": {"GND": "Power"}})
        check(not err and "GND -> Power: 0 net(s) (the board has no nets yet: the assignment is kept" in t,
              "set_rules assign before sync: kept, and said: " + next((l for l in t.splitlines() if l.startswith("assign")), t[:80]))
        err, t = mcp.tool("sync_pcb")
        print("      ", t.splitlines()[0][:110])
        err, s = mcp.tool("board_summary")
        n = int(re.search(r"footprints=(\d+)", s).group(1))
        check(not err and n == 5, f"sync_pcb: 5 parts, no #PWR footprints (footprints={n})")
        check("undo takes all of it back" in t, "the sync is one undoable edit")
        err, t = mcp.tool("set_rules")
        check(not err and re.search(r"Power: track 0\.5\S* \[1 net", t), "after sync_pcb GND is in Power: "
              + next((l.strip() for l in t.splitlines() if "Power" in l), t[:80]))
        # R-1..R-3: a bad regex refused; a pattern matching nothing kept; removed by an empty netclass
        err, t = mcp.tool("set_rules", {"assign": {"/US[B/": "Power"}})
        check(err and "not a valid regular expression" in t, "a bad /regex/ refused: " + t.strip()[:80])
        err, t = mcp.tool("set_rules")
        check("US[B" not in t, "and not written to the project")
        err, t = mcp.tool("set_rules", {"assign": {"/X[1]/*": "Power"}})
        check(not err, "a sheet path with wildcards (not a regex) is taken: " + t.strip()[:60])
        mcp.tool("set_rules", {"assign": {"/X[1]/*": ""}})
        err, t = mcp.tool("set_rules", {"assign": {"NOPE*": "Power"}})
        check(not err and "no net on the board matches now; the assignment is kept" in t and "empty netclass removes it" in t,
              "NOPE* matches nothing: kept, and how to remove it is said")
        err, t = mcp.tool("set_rules")
        check("NOPE*" in t, "NOPE* is in the rules")
        err, t = mcp.tool("set_rules", {"assign": {"NOPE*": ""}})
        check(not err and "NOPE*" not in mcp.tool("set_rules")[1], "an empty netclass removes NOPE*")
        err, t = mcp.tool("set_rules", {"assign": {"NOPE*": ""}})
        check(err and "no assignment for the pattern" in t, "removing it twice: " + t.strip()[:60])

        print("[sync_pcb: undo, a reference twice]")
        err, t = mcp.tool("sync_pcb")
        check(not err and "undo takes" not in t, "again: nothing changed, nothing to undo")
        err, t = mcp.tool("add_footprint", {"footprint": FP, "ref": "R77", "x": 120, "y": 120})
        check(not err and t.startswith("R77"), "R77 placed by hand on the board")
        err, s = mcp.tool("board_summary")
        nets0 = int(re.search(r"nets=(\d+)", s).group(1))
        err, t = mcp.tool("sch_add_part", {"lib_id": "Device:R", "ref": "R77", "value": "4k7", "footprint": FP,
                                           "x": 76.2, "y": 127})
        check(not err and t.startswith("added R77"), "a symbol R77 on the schematic: " + t.splitlines()[0][:50])
        err, t = mcp.tool("sch_connect", {"pin": "R77.1", "net": "NEWNET"})
        # beta.19 report: headless sync_pcb (a dry run too) saved the schematic to netlist it; now the
        # netlist comes from memory and no file is written (R77 is unsaved: the warning below shows
        # the sync sees it all the same)
        def sch_files():
            return {f: hashlib.md5(open(os.path.join(proj, f), "rb").read()).hexdigest()
                    for f in sorted(os.listdir(proj)) if f.endswith(".kicad_sch")}
        on_disk = sch_files()
        err, t = mcp.tool("sync_pcb", {"dry_run": True})
        check(sch_files() == on_disk, "sync_pcb dry run: the schematic files untouched")
        check("warning: R77 is already on the board, placed by hand" in t and "would add a second R77" in t,
              "dry run warns: " + next((ln for ln in t.splitlines() if "R77" in ln), t)[:120])
        check('pcb_set_fields {"R77": {"Reference": "..."}}' in t, "and says how to renumber the board's one")
        err, t = mcp.tool("sync_pcb")
        check("warning: R77 is already on the board" in t and "undo takes all of it back" in t,
              "the sync warns too, and is undoable")
        check(sch_files() == on_disk, "sync_pcb: the schematic files untouched (sch_save writes them)")
        err, t = mcp.tool("set_rules")
        check(re.search(r"Power: track 0\.5\S* \[1 net", t) and t.count("GND") == 1,
              "after a second sync (the schematic changed) GND is still in Power, one rule: "
              + next((l.strip() for l in t.splitlines() if "Power" in l), t[:80]))
        err, s = mcp.tool("board_summary")
        check(int(re.search(r"footprints=(\d+)", s).group(1)) == 7, "two R77 on the board now")
        err, t = mcp.tool("run_drc")
        check("same reference on more than one footprint" in t and "R77 x2" in t, "run_drc says R77 is there twice")
        err, t = mcp.tool("export", {"fab": {"dir": os.path.join(work, "fab")}})
        check("warning: the same reference on more than one footprint" in t and "R77 x2" in t,
              "export_fab warns about R77 first: " + " | ".join(t.splitlines()[:4])[:300])
        check("outside the board outline" in t, "and about the parts outside the board: "
              + next((ln for ln in t.splitlines() if "outside" in ln), "")[:110])
        err, t = mcp.tool("pcb_set_fields", {"parts": {"R77": {"Reference": "R78"}}})
        check(not err and "R77 is now R78" in t and "2 parts are R77: renumbered the one at 120,120 (placed by hand" in t,
              "of the two R77, the one placed by hand is renumbered: " + " | ".join(t.splitlines()[:2])[:200])
        err, t = mcp.tool("run_drc")
        check("same reference on more than one footprint" not in t, "run_drc: no reference twice any more")
        err, t = mcp.tool("undo")
        check(not err and t.startswith("undid: set fields"), "undo the renumbering: " + t.splitlines()[0])
        err, t = mcp.tool("undo")
        check(not err and t.startswith("undid: sync_pcb"), "undo: " + t.splitlines()[0])
        err, s = mcp.tool("board_summary")
        check(int(re.search(r"footprints=(\d+)", s).group(1)) == 6, "undo takes the new R77 off the board")
        check(int(re.search(r"nets=(\d+)", s).group(1)) == nets0, f"and the net it made (nets={nets0})")
        err, t = mcp.tool("undo", {"redo": True})
        err, s = mcp.tool("board_summary")
        check(not err and int(re.search(r"footprints=(\d+)", s).group(1)) == 7, "redo puts it back")
        mcp.tool("undo")

        # the way the warning says: renumber the board's one first, and the sync has nothing to warn of
        err, t = mcp.tool("pcb_set_fields", {"parts": {"R77": {"Reference": "R78"}}})
        check(not err and "R77 is now R78" in t and "note:" not in t, "the hand-placed R77 renumbered: " + t.splitlines()[0])
        err, t = mcp.tool("sync_pcb", {"dry_run": True})
        check("already on the board" not in t, "then the dry run has no warning")
        mcp.tool("undo")

        # a changed value: the sync changes the footprint, undo puts it back
        err, t = mcp.tool("delete_footprints", {"refs": ["R77"]})
        err, t = mcp.tool("sync_pcb")
        err, t = mcp.tool("sch_set_fields", {"parts": {"R77": {"Value": "10k"}}})
        fab = os.path.join(work, "fab2")

        def bom_value():
            mcp.tool("export", {"fab": {"dir": fab, "zip": False}})
            bom = [f for f in os.listdir(fab) if f.endswith("-bom.csv")][0]
            line = next(ln for ln in open(os.path.join(fab, bom), encoding="utf-8") if "R77" in ln)
            return line.split(",")[0].strip('"')

        v0 = bom_value()
        err, t = mcp.tool("sync_pcb")
        v1 = bom_value()
        err, t = mcp.tool("undo")
        v2 = bom_value()
        check("put back as they were" in t and (v0, v1, v2) == ("4k7", "10k", "4k7"),
              f"a value the sync changed comes back with undo: {v0} -> {v1} -> {v2}; "
              + " ".join(t.split())[:80])

        print("[islands with a global label are kept (beta.23)]")
        g1, g2 = (254.0, 101.6), (264.16, 101.6)
        for g in (g1, g2):
            mcp.tool("sch_add_part", {"lib_id": "power:GND", "x": g[0], "y": g[1]})
        mcp.tool("sch_wire", {"points": [[g1[0], g1[1]], [g2[0], g2[1]]]})
        mcp.tool("sch_save", {"overwrite": True})
        mcp.tool("save_board", {"overwrite": True})
        sch = os.path.join(proj, "blank.kicad_sch")
        doc = open(sch, encoding="utf-8").read()
        label = ('\t(global_label "WAITING"\n\t\t(shape input)\n\t\t(at %g %g 0)\n\t\t(effects\n\t\t\t(font\n'
                 '\t\t\t\t(size 1.27 1.27)\n\t\t\t)\n\t\t\t(justify left)\n\t\t)\n'
                 '\t\t(uuid "5a1e0000-0000-4000-8000-000000000001")\n\t)\n' % ((g1[0] + g2[0]) / 2, g1[1]))
        i = doc.rfind("\t(sheet_instances")
        open(sch, "w", encoding="utf-8").write(doc[:i] + label + doc[i:])
        err, t = mcp.tool("project", {"reload": True})
        check(not err, "the file with a global label on the GND island, reloaded: " + t.strip()[:60])
        err, t = mcp.tool("sch_delete", {"dangling": True, "dry_run": True})
        check(not err and "kept, no part's pin on it but global label(s) WAITING" in t and "power symbol(s) on nothing" not in t,
              "an island with a global label: kept and listed: " + t.replace("\n", " | ")[:160])
    finally:
        mcp.close()
        server.stop()
    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

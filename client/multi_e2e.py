"""Sheets used more than once (multi-instance) end to end, on KiCad's own demos.

usage: python3 -I multi_e2e.py --build BUILD --demos KICAD/demos --work DIR [--ngspice NGSPICE]

complex_hierarchy (ampli_ht.kicad_sch x2):
  * sch_summary says "file ampli_ht.kicad_sch: 2 instances"; parts and local nets carry the
    instance path; a short net name on two instances is asked back; GND / +12V are one net
  * sch_render / simulate sheet by file name: the instances to choose from
  * simulate around R201: only /ampli_ht_vertical/ nets; a region over both instances names the
    nets with their paths (with --ngspice)
  * lcsc_match: R201 and R301 in one group; sch_set_fields LCSC on R201 reaches R301, the file
    has one LCSC field; the reply counts both and says "all 2 instances"
  * sch_add_sheet file=ampli_ht.kicad_sch: a third instance, numbered, its own local nets, ERC
    clean; undo / redo; saved and reloaded: the same netlist; PDF one page per instance
multichannel (channel_strip.kicad_sch x4, the unrouted board):
  * sch_add_part on CH2: R100 there, the other instances numbered (no "R?")
  * sch_connect in the shared file: a local label is a net per instance, a power symbol one net
  * sch_set_fields Value: 4 parts and the note; Reference: that instance only
  * sch_move / sch_wire / sch_disconnect / sch_delete / sch_title_block: "all 4 instances"
  * sch_annotate sheet CH2 reset: only CH2 renumbered
  * sync_pcb: a footprint per instance; auto_place groups sheets: one block per instance
  * sch_delete CH2: that instance only, the file stays in the other 3 (paths pruned on save)
  * sch_connect a net name with "/": refused
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def nets_of(mcp):
    err, text = mcp.tool("sch_netlist")
    nets = {}
    for line in text.splitlines()[1:]:
        if line.startswith(("unconnected", "no-connect")):
            continue
        name, _, pins = line.partition(":")
        nets[name.strip()] = set(pins.split())
    return nets


def start(build, board, work, env):
    sock = os.path.join(work, "s.sock")
    server = Server(build, sock, board, env, os.path.join(work, "server.log"))
    ok = server.start()
    mcp = Mcp([binaries(build)[1], "--socket", sock, "--stdio"], env) if ok else None
    return server, mcp, ok


def complex_hierarchy(a, env):
    work = os.path.join(a.work, "ch")
    shutil.copytree(os.path.join(a.demos, "complex_hierarchy"), work)
    board = os.path.join(work, "complex_hierarchy.kicad_pcb")
    server, mcp, ok = start(a.build, board, work, env)
    check(ok, "api-server up on complex_hierarchy")
    if not ok:
        return
    try:
        print("[complex_hierarchy: reading]")
        err, t = mcp.tool("sch_summary")
        check("file ampli_ht.kicad_sch: 2 instances (/ampli_ht_horizontal/ /ampli_ht_vertical/)" in t,
              "sch_summary: the file and its 2 instances")
        err, t = mcp.tool("sch_part", {"ref": "R301"})
        check("on /ampli_ht_horizontal/" in t, "sch_part R301: on its instance")
        err, t = mcp.tool("sch_netlist", {"net": "PIEZO_IN"})
        check(err and "/ampli_ht_horizontal/PIEZO_IN" in t and "/ampli_ht_vertical/PIEZO_IN" in t,
              "sch_netlist PIEZO_IN: both instances' nets offered")
        nets = nets_of(mcp)
        check(nets.get("/ampli_ht_vertical/PIEZO_IN") == {"P201.1", "R201.2"}
              and nets.get("/ampli_ht_horizontal/PIEZO_IN") == {"P301.1", "R301.2"},
              "local nets: one per instance")
        check({"U201.8", "U301.8"} <= nets.get("+12V", set()) and {"P201.2", "P301.2"} <= nets.get("GND", set()),
              "power nets: one across the instances")
        err, t = mcp.tool("run_erc")
        check("0 error(s)" in t, "run_erc: clean")
        err, t = mcp.tool("sch_render", {"sheet": "ampli_ht.kicad_sch"})
        check(err and "2 instances" in t and "/ampli_ht_vertical/" in t, "sch_render sheet=file: the instances to choose")
        err, t = mcp.tool("sch_render", {"refs": ["R301"]})
        check(not err and "picture of /ampli_ht_horizontal/" in t, "sch_render refs: R301's instance")

        if a.ngspice:
            err, t = mcp.tool("simulate", {"around": ["R201"], "hops": 1, "netlist": True})
            check(not err and "ampli_ht_vertical" in t and "ampli_ht_horizontal" not in t,
                  "simulate around R201: only its instance's nets")
            err, t = mcp.tool("simulate", {"refs": ["R201", "R301"], "sources": {
                "/ampli_ht_vertical/PIEZO_IN": "1", "/ampli_ht_horizontal/PIEZO_IN": "2"}})
            check(not err and "/ampli_ht_vertical/PIEZO_IN source" in t and "/ampli_ht_horizontal/PIEZO_IN source" in t,
                  "simulate over both instances: the nets named with their paths")
            err, t = mcp.tool("simulate", {"around": ["PIEZO_IN"]})
            check(err and "which part or net" in t, "simulate around a short name on two instances: asked back")

        print("[complex_hierarchy: shared fields]")
        err, t = mcp.tool("lcsc_match", {"refs": ["R201", "R301"], "live": False})
        check(re.search(r"^R201 R301 \(1K", t, re.M) is not None, "lcsc_match: R201 and R301 one group")
        err, t = mcp.tool("sch_set_fields", {"parts": {"R201": {"LCSC": "C21190"}}})
        check(not err and t.startswith("2 part(s) changed") and "all 2 instances (R201 R301)" in t,
              "sch_set_fields on a shared part: both instances, said")
        err, t = mcp.tool("sch_part", {"ref": "R301"})
        check("(C21190)" in t, "R301 has the LCSC number set on R201")

        print("[complex_hierarchy: another instance]")
        before = nets_of(mcp)
        err, t = mcp.tool("sch_add_sheet", {"name": "ampli3", "file": "ampli_ht.kicad_sch"})
        check(not err and "another instance of ampli_ht.kicad_sch, now 3" in t, "sch_add_sheet existing file: a third instance")
        nets = nets_of(mcp)
        third = nets.get("/ampli3/PIEZO_IN", set())
        check(len(third) == 2 and not third & (before["/ampli_ht_vertical/PIEZO_IN"] | before["/ampli_ht_horizontal/PIEZO_IN"]),
              "the new instance: its own local net with new references (%s)" % sorted(third))
        check(len(nets.get("+12V", set())) == len(before["+12V"]) + 1, "the new instance's op amp on +12V")
        err, t = mcp.tool("sch_summary")
        check("3 instances" in t and not re.search(r"^\S+\? ", t, re.M), "3 instances, every part numbered")
        err, t = mcp.tool("run_erc")
        check("0 error(s)" in t, "run_erc after the new instance: clean")
        err, t = mcp.tool("undo", {"target": "schematic"})
        check("add sheet ampli3" in t and "/ampli3/PIEZO_IN" not in nets_of(mcp), "undo: the instance gone")
        err, t = mcp.tool("undo", {"target": "schematic", "redo": True})
        check("/ampli3/PIEZO_IN" in nets_of(mcp), "redo: back")
        err, t = mcp.tool("sch_add_sheet", {"name": "x", "file": "complex_hierarchy.kicad_sch"})
        check(err and "root schematic" in t, "the root file as a sheet: refused")
        shutil.copy(os.path.join(work, "ampli_ht.kicad_sch"), os.path.join(work, "stray.kicad_sch"))
        err, t = mcp.tool("sch_add_sheet", {"name": "x", "file": "stray.kicad_sch"})
        check(err and "no sheet of this schematic" in t and "ampli_ht.kicad_sch" in t,
              "a file on disk that is no sheet: refused, the sheet files named")
        err, t = mcp.tool("export", {"schematic_pdf": {}})
        check("4 page(s)" in t and "/ampli3/" in t, "PDF: a page per instance")
        saved = nets_of(mcp)
        err, t = mcp.tool("sch_save")
        check(not err, "sch_save")
        content = open(os.path.join(work, "ampli_ht.kicad_sch"), encoding="utf-8").read()
        check(content.count('(property "LCSC"') == 1, "one LCSC field in the shared file")
    finally:
        mcp.close()
        server.stop()

    server, mcp, ok = start(a.build, board, work, env)
    try:
        check(ok and nets_of(mcp) == saved, "reloaded from disk: the same netlist, 3 instances")
    finally:
        if mcp:
            mcp.close()
        server.stop()


def multichannel(a, env):
    work = os.path.join(a.work, "mc")
    shutil.copytree(os.path.join(a.demos, "multichannel"), work)
    os.replace(os.path.join(work, "multichannel_mixer-unrouted.kicad_pcb"), os.path.join(work, "multichannel_mixer.kicad_pcb"))
    # the symbols name Altium-style libraries: all of them are the project's one .pretty
    rows = "".join('  (lib (name "%s")(type "KiCad")(uri "${KIPRJMOD}/multichannel_mixer.pretty")(options "")(descr ""))\n' % n
                   for n in ("Resistors SMD", "Capacitors SMD", "Capacitors THD", "ICs And Semiconductors SMD",
                             "Connector_Audio", "Potentiometer_THT", "Miscellaneous THD"))
    table = open(os.path.join(work, "fp-lib-table"), encoding="utf-8").read().rstrip()
    open(os.path.join(work, "fp-lib-table"), "w", encoding="utf-8").write(table[:-1] + rows + ")\n")
    board = os.path.join(work, "multichannel_mixer.kicad_pcb")

    server, mcp, ok = start(a.build, board, work, env)
    check(ok, "api-server up on multichannel")
    if not ok:
        return
    try:
        print("[multichannel: a part in the shared file]")
        err, t = mcp.tool("sch_add_part", {"lib_id": "multichannel_mixer:R1206_10K_1%_0.25W_100PPM", "ref": "R100",
                                           "sheet": "CH2", "value": "1k", "x": 38.1, "y": 30.48})
        m = re.search(r"each instance of channel_strip.kicad_sch \(4\): (\S+) on /CH1/, (\S+) on /CH3/, (\S+) on /CH4/", t)
        check(not err and "on /CH2/" in t and m is not None, "sch_add_part on CH2: R100 there, the others numbered")
        twins = [m.group(i).rstrip(",") for i in (1, 2, 3)] if m else []
        err, t = mcp.tool("sch_connect", {"nets": {"MIXTEST": ["R100.1"]}})
        check(not err and "connected in channel_strip.kicad_sch: all 4 instances" in t,
              "sch_connect in the shared file: every instance, said")
        err, t = mcp.tool("sch_connect", {"nets": {"GND": ["R100.2"]}, "power": ["GND"]})
        check(not err, "sch_connect power in the shared file")
        nets = nets_of(mcp)
        check(nets.get("/CH2/MIXTEST") == {"R100.1"} and len(twins) == 3
              and all(nets.get("/CH%d/MIXTEST" % n) == {r + ".1"} for n, r in zip((1, 3, 4), twins)),
              "a local label: a net per instance")
        check({"R100.2"} | {r + ".2" for r in twins} <= nets.get("GND", set()), "a power symbol: one GND for all")
        check(not any(p.startswith(("R.", "R?")) for pins in nets.values() for p in pins), "no unnumbered part")
        err, t = mcp.tool("sch_netlist", {"net": "MIXTEST"})
        check(err and "/CH4/MIXTEST" in t, "a short name on 4 instances: asked back")
        err, t = mcp.tool("sch_connect", {"nets": {"/CH1/OUT": ["CH1.OUT"]}})
        check(err and 'has a "/"' in t, "a net name with \"/\": refused")

        print("[multichannel: edits in the shared file]")
        err, t = mcp.tool("sch_set_fields", {"refs": ["R15"], "set": {"Value": "22k"}})
        check(t.startswith("4 part(s) changed") and "all 4 instances (R4 R15 R26 R37)" in t, "sch_set_fields Value: 4 parts")
        err, t = mcp.tool("sch_part", {"ref": "R37"})
        check(" 22k " in t, "R37 took the value")
        err, t = mcp.tool("sch_set_fields", {"refs": ["R15"], "set": {"Reference": "R99"}})
        check(t.startswith("1 part(s) changed") and "R15 -> R99" in t, "Reference: that instance only")
        err, t = mcp.tool("sch_part", {"ref": "R4"})
        check(not err and "on /CH1/" in t, "R4 keeps its reference")
        err, t = mcp.tool("sch_move", {"ref": "R100", "dx": 2.54})
        check(not err and "moved in channel_strip.kicad_sch: all 4 instances" in t, "sch_move: said")
        err, t = mcp.tool("sch_wire", {"sheet": "CH3", "points": [[30.48, 20.32], [40.64, 20.32]]})
        check(not err and "all 4 instances" in t, "sch_wire: said")
        err, t = mcp.tool("sch_delete", {"dangling": True, "sheet": "CH3"})
        check(not err and "all 4 instances" in t, "sch_delete dangling: said")
        err, t = mcp.tool("sch_disconnect", {"pins": ["R100.1"]})
        check(not err and "all 4 instances" in t and not any(k.endswith("/MIXTEST") for k in nets_of(mcp)),
              "sch_disconnect: every instance")
        err, t = mcp.tool("sch_title_block", {"sheet": "CH2", "title": "Channel"})
        check("set on 4 sheet(s)" in t and "all 4 instances" in t, "sch_title_block: the file's 4 sheets")
        err, t = mcp.tool("sch_render", {"sheet": "channel_strip.kicad_sch"})
        check(err and "4 instances" in t, "sch_render sheet=file: the instances to choose")

        err, t = mcp.tool("sch_annotate", {"sheet": "CH3", "reset": True, "start": 300, "dry_run": True})
        changes = re.findall(r"^  (\S+) -> (\S+) \(.*, (/\S+/)\)$", t, re.M)
        check(changes and all(p == "/CH3/" for _, _, p in changes), "sch_annotate sheet CH3: only CH3")

        print("[multichannel: board]")
        err, t = mcp.tool("sync_pcb")
        added = re.search(r"(\d+) footprint\(s\) added: (.*?);", t)
        check(added is not None and int(added.group(1)) == 4 and "R100" in added.group(2), "sync_pcb: a footprint per instance")
        err, t = mcp.tool("auto_place", {"refs": ["R100"] + twins, "groups": "sheets"})
        check(not err and "5 blocks (sheets)" in t, "auto_place groups sheets: root + 4 instances")

        print("[multichannel: deleting]")
        err, t = mcp.tool("sch_delete", {"refs": ["R100"]})
        check(t.startswith("4 deleted: 4 part(s)") and "all 4 instances" in t, "sch_delete a shared part: 4 parts")
        err, t = mcp.tool("sch_delete", {"refs": ["CH2"]})
        check(not err and "1 sheet(s)" in t and "its 27 part(s) went with it" in t and "stays in the other 3" in t,
              "sch_delete CH2: that instance")
        err, t = mcp.tool("sch_summary")
        check("3 instances (/CH1/ /CH3/ /CH4/)" in t, "3 instances left")
        err, t = mcp.tool("sch_save")
        content = open(os.path.join(work, "channel_strip.kicad_sch"), encoding="utf-8").read()
        sheets = open(os.path.join(work, "multichannel_mixer.kicad_sch"), encoding="utf-8").read()
        ch2 = re.search(r'\(property "Sheetname" "CH2"', sheets)
        check(ch2 is None and content.count("(reference \"R4\")") == 1, "saved: CH2 gone, the file kept")
    finally:
        mcp.close()
        server.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--demos", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--ngspice", default="")
    a = ap.parse_args()
    a.work = os.path.abspath(a.work)
    if os.path.exists(a.work):
        shutil.rmtree(a.work)
    os.makedirs(a.work)

    env = dict(os.environ, KICADD_LCSC_OFFLINE="1")
    if os.path.isfile(os.path.join(a.build, "kicad-cli")) or os.path.isfile(os.path.join(a.build, "kicad-cli.exe")):
        env["KICAD_RUN_FROM_BUILD_DIR"] = "1"
    if a.ngspice:
        env["KICADD_NGSPICE"] = os.path.abspath(a.ngspice)
    else:
        print("  (no --ngspice: the simulate checks are skipped)")

    complex_hierarchy(a, env)
    multichannel(a, env)

    print("multi_e2e: %s" % ("FAIL (%d)" % len(FAILS) if FAILS else "PASS"))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

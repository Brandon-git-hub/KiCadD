"""Edits that used to need the files changed by hand (headless; ka2433a-vt feedback B1-B3, B9).

usage: python3 -I gaps_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

Blank project (m5_e2e's):
  * zones      outline / rect reshapes the one zone chosen, remove deletes it; undo puts each back
  * ids        delete_tracks ids: the one track named goes, the others stay; an unknown id is refused
  * sheet      sch_move a hierarchical sheet: dx/dy and x/y, the wires on its pins dragged, no pin
               changes net; rotation refused
  * title      sch_title_block sets title / revision / date / comments, all_sheets, reads back;
               sch_save writes them
  * fab        (C1, C2) export fab: a through-hole header without an LCSC number is called out as
               maybe hand-soldered; excluded from the BOM it is no "nobody buys" check; with --index
               the BOM's JLCPCB classes are counted
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402


def netlist(m):
    err, text = m.tool("sch_netlist")
    nets = {}
    for line in text.splitlines()[1:]:
        if line.startswith(("unconnected", "no-connect")):
            continue
        name, _, pins = line.partition(":")
        nets[name.strip()] = set(pins.split())
    return nets


def zone_list(m):
    err, t = m.tool("zones", {})
    return re.findall(r"^\s+(\S+) (\S+) (\S+)", t, re.M), t


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--index", help="an unpacked parts index (the fab section counts JLCPCB classes)")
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
    if a.index:
        env["KICADD_PARTS_DB"] = os.path.abspath(a.index)
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up on the blank project")
    m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        print("[zones: reshape, remove]")
        err, t = m.tool("lib_create_footprint", {"kind": "chip", "size": "0805"})
        fp = re.search(r"made (kicadd:\S+?):", t or "")
        fp = fp.group(1) if fp else "kicadd:R_0805"
        for ref, x, y in (("R1", 110, 110), ("R2", 150, 110), ("R3", 110, 130), ("R4", 150, 130)):
            err, t = m.tool("add_footprint", {"footprint": fp, "ref": ref, "x": x, "y": y,
                                              "nets": {"1": "GND", "2": "SIG" if ref in ("R1", "R2") else "OTHER"}})
            check(not err, f"{ref} placed")
        err, t = m.tool("zones", {"create": {"net": "GND", "layers": ["B.Cu"]}})
        check(not err, "GND pour on B.Cu: " + t.splitlines()[0][:80])
        zones, t = zone_list(m)
        check(len(zones) == 1, "one zone: " + t.strip()[:120])
        zid = zones[0][0] if zones else ""
        err, t = m.tool("zones", {"ids": [zid], "rect": [105, 105, 130, 135]})
        check(not err and "new outline for zone GND on B.Cu" in t, "rect: reshaped: " + t.splitlines()[0][:100])
        err, t = m.tool("zones", {"rect": [105, 105, 130, 135]})
        check(err and "which zones" in t, "rect without a zone chosen: refused: " + t.strip()[:80])
        err, t = m.tool("zones", {"ids": [zid], "outline": [[105, 105], [130, 105]]})
        check(err and "at least 3 points" in t, "a 2-point outline refused: " + t.strip()[:80])
        m.tool("save_board", {})
        board = open(pcb, encoding="utf-8").read()
        poly = re.search(r"\(zone\b.*?\(polygon\s*\(pts(.*?)\)\s*\)", board, re.S)
        xs = [float(v) for v in re.findall(r"\(xy (-?[\d.]+) -?[\d.]+\)", poly.group(1))] if poly else []
        check(xs and min(xs) == 105 and max(xs) == 130, f"the saved zone outline spans x 105..130: {xs}")
        err, t = m.tool("undo", {})
        check(not err, "undo: " + t.splitlines()[0][:80])
        m.tool("save_board", {})
        board = open(pcb, encoding="utf-8").read()
        poly = re.search(r"\(zone\b.*?\(polygon\s*\(pts(.*?)\)\s*\)", board, re.S)
        xs = [float(v) for v in re.findall(r"\(xy (-?[\d.]+) -?[\d.]+\)", poly.group(1))] if poly else []
        check(xs and min(xs) == 100 and max(xs) == 160, f"undo: the board-wide outline back: x {min(xs) if xs else '-'}..{max(xs) if xs else '-'}")
        err, t = m.tool("zones", {"ids": [zid], "remove": True})
        check(not err and "removed zone GND on B.Cu" in t, "remove: " + t.splitlines()[0][:80])
        zones, t = zone_list(m)
        check(len(zones) == 0, "no zone left: " + t.strip()[:80])
        err, t = m.tool("undo", {})
        zones, t = zone_list(m)
        check(len(zones) == 1 and zones[0][0] == zid, "undo: the zone back, same id: " + t.strip()[:120])

        print("[delete_tracks ids]")
        err, t = m.tool("route", {"from": "R1.2", "to": "R2.2"})
        check(not err, "SIG routed: " + t.strip()[:80])
        err, t = m.tool("route", {"from": "R3.2", "to": "R4.2"})
        check(not err, "OTHER routed: " + t.strip()[:80])
        err, t = m.tool("query_net", {"net": "SIG"})
        sig = re.findall(r"TRK (\S+) ", t)
        err, t = m.tool("query_net", {"net": "OTHER"})
        other = re.findall(r"TRK (\S+) ", t)
        check(sig and other, f"track ids: SIG {sig}, OTHER {other}")
        err, t = m.tool("delete_tracks", {"ids": sig[:1]})
        check(not err, "deleted one SIG track by id: " + t.strip()[:120])
        err, t = m.tool("query_net", {"net": "SIG"})
        left = re.findall(r"TRK (\S+) ", t)
        check(sig[0] not in left and len(left) == len(sig) - 1, f"SIG: {sig[0]} gone, {len(left)} left")
        err, t = m.tool("query_net", {"net": "OTHER"})
        check(re.findall(r"TRK (\S+) ", t) == other, "OTHER untouched")
        err, t = m.tool("delete_tracks", {"ids": ["ffffffff"]})
        check(err and "no track or via" in t, "an unknown id refused: " + t.strip()[:80])

        print("[route from the middle of a track]")
        # D3: from a point on a track of the net, the router laid a second copy over the track
        # (from its end to the point) and counted it: 2.6x / 5x the straight line
        err, t = m.tool("route", {"from": "R1.1", "to": [110, 120]})
        check(not err, "GND: R1.1 down to 110,120: " + t.strip()[:80])
        err, t = m.tool("query_net", {"net": "GND"})
        before = re.findall(r"TRK (\S+) ", t)
        err, t = m.tool("route", {"from": [108.99, 115], "to": [114.99, 115]})
        # at right angles off the track: nothing of the way runs along it (the halves the router
        # lays again either side of the start are no part of it: beta.18 report 1b)
        check(not err and "routed on F.Cu, 6 mm" in t and "on that track" not in t,
              "from the track's middle: only the 6 mm new, nothing said along it: " + t.strip()[:200])
        err, t = m.tool("query_net", {"net": "GND"})
        segs = re.findall(r"TRK (\S+) \[GND\] \S+ (\S+)>(\S+) ", t)
        check(len(segs) == len(before) + 1 and all(i in [x[0] for x in segs] for i in before),
              f"one track more, the old ones kept as they were: {segs}")
        m.tool("undo", {})
        err, t = m.tool("query_net", {"net": "GND"})
        check(re.findall(r"TRK (\S+) ", t) == before, "undo: as before")

        # beta.18 report 1a/1b: from (or to) the track's middle on to R3.1 below it, the way runs
        # along the track first: the new track starts (ends) where the old one ends, no copy over
        # it; the length is the new copper's only
        def overlaps():
            _, q = m.tool("query_net", {"net": "GND"})
            segs = [tuple(map(float, re.split("[,>]", f"{a}>{b}"))) + (ly,)
                    for ly, a, b in re.findall(r"TRK \S+ \[GND\] (\S+) (\S+)>(\S+) ", q)]
            bad = []
            for i, (x1, y1, x2, y2, l1) in enumerate(segs):
                for (u1, v1, u2, v2, l2) in segs[i + 1:]:
                    if l1 == l2 and x1 == x2 == u1 == u2:   # vertical, same x
                        lo, hi = max(min(y1, y2), min(v1, v2)), min(max(y1, y2), max(v1, v2))
                        if hi - lo > 0.01:
                            bad.append((x1, lo, hi))
            return bad, segs

        for name, args in (("from the middle", {"from": [108.99, 113], "to": "R3.1", "layer": "F.Cu"}),
                           ("to the middle", {"from": "R3.1", "to": [108.99, 113], "layer": "F.Cu"})):
            err, t = m.tool("route", args)
            got = re.search(r"routed on F\.Cu, ([\d.]+) mm,.*\(([\d.]+) mm of its way is on that track", t or "")
            check(not err and got and abs(float(got.group(1)) - 11.01) < 0.05 and abs(float(got.group(2)) - 5.99) < 0.05,
                  f"{name}, on past the track's end (118.99): 11.01 mm new, 5.99 mm on the track: " + (t or "").strip()[:200])
            bad, segs = overlaps()
            check(not bad, f"{name}: no new copper over the old track: {bad or segs}")
            m.tool("undo", {})

        m.tool("undo", {})

        print("[net class by pattern, parts added after]")
        # beta.13 finding (beta.19 R-10): a net a class pattern matches, made by add_footprint
        # after set_rules, was routed at the board's minimum width (its composite class was not
        # in the DRC engine, which the router takes widths from)
        err, t = m.tool("set_rules", {"classes": {"Fat": {"track_width": 0.6}}, "assign": {"PWR*": "Fat"}})
        check(not err, "PWR* -> Fat (0.6 mm): " + (t or "").splitlines()[0][:80])
        for ref, x in (("R20", 112), ("R21", 127)):
            err, t = m.tool("add_footprint", {"footprint": fp, "ref": ref, "x": x, "y": 102.5, "nets": {"1": "PWR_T", "2": "X" + ref}})
            check(not err, f"{ref} on the new net PWR_T")
        err, t = m.tool("route", {"from": "R20.1", "to": "R21.1", "layer": "F.Cu"})
        check(not err and "width 0.6 (netclass 'Fat')" in t, "routed at Fat's 0.6 mm: " + " ".join((t or "").split())[:200])
        for _ in range(4):
            m.tool("undo", {})

        print("[audit lengths: a branch to a TVS left out]")
        # beta.10 leftover (beta.19 R-12): a branch off a USB pair to its ESD part was counted in
        # the member's length, so the skew looked off
        for ref, x, y, net in (("R40", 150, 150, "USB_D+"), ("R41", 180, 150, "USB_D+"),
                               ("R42", 150, 154, "USB_D-"), ("R43", 180, 154, "USB_D-")):
            m.tool("add_footprint", {"footprint": fp, "ref": ref, "x": x, "y": y, "nets": {"1": net, "2": "X" + ref}})
        m.tool("route", {"from": "R40.1", "to": "R41.1"})
        m.tool("route", {"from": "R42.1", "to": "R43.1"})
        def lengths(args):
            err, t = m.tool("audit", dict({"sections": ["diff_pair"], "length_nets": ["USB_D*"]}, **args))
            row = next((ln.strip() for ln in t.splitlines() if ln.strip().startswith("info: USB_D+/- (pair):") or ln.strip().startswith("USB_D+/- (pair):")), "")
            mm = re.search(r"([\d.]+) / ([\d.]+) mm, skew ([\d.]+)", row)
            return err, row, tuple(float(v) for v in mm.groups()) if mm else None
        def summary(args):
            err, t = m.tool("audit", dict({"sections": ["diff_pair"]}, **args))
            left = next((ln.strip() for ln in t.splitlines() if "left out of length" in ln), "")
            order = next((ln.strip() for ln in t.splitlines() if "pair order" in ln), "")
            unc = re.search(r"most uncoupled ([\d.]+) mm", t)
            return left, order, float(unc.group(1)) if unc else None
        err, row, base = lengths({})
        check(not err and base is not None and "left out" not in row, "the pair, no branch: " + row[:120])
        _, t = m.tool("audit", {"sections": ["diff_pair"]})
        base_unc = float(re.search(r"most uncoupled ([\d.]+) mm", t).group(1))
        _, q = m.tool("query_net", {"net": "USB_D+"})
        segs = [tuple(float(v) for v in re.split("[,>]", f"{a_},{b_}")) for a_, b_ in re.findall(r"TRK \S+ \[USB_D\+\] \S+ (\S+)>(\S+) ", q)]
        seg = max(segs, key=lambda s_: abs(s_[2] - s_[0]) + abs(s_[3] - s_[1])) if segs else (150, 150, 180, 150)
        mid = [round((seg[0] + seg[2]) / 2, 3), round((seg[1] + seg[3]) / 2, 3)]
        m.tool("add_footprint", {"footprint": fp, "ref": "D40", "value": "ESD5V", "x": mid[0], "y": mid[1] - 6, "nets": {"1": "USB_D+", "2": "GND"}})
        err, t = m.tool("route", {"from": "D40.1", "to": mid})
        check(not err, "a branch D40.1 (ESD) to the D+ track's middle: " + " ".join((t or "").split())[:120])
        err, row, got = lengths({})
        check(got is not None and abs(got[0] - base[0]) < 0.05 and abs(got[2] - base[2]) < 0.05 and "USB_D+ D40.1" in summary({})[0],
              "the branch left out, named; length and skew as before: " + row[:220])
        err, row, kept = lengths({"keep_stubs": True})
        check(kept is not None and kept[0] > base[0] + 1 and "left out" not in row, f"keep_stubs: counted ({kept[0] if kept else '?'} mm)")
        err, row, named = lengths({"stub_parts": ["U*"]})
        check(named is not None and abs(named[0] - kept[0]) < 0.05 and "left out" not in row, "stub_parts names other parts: D40's branch counted")
        m.tool("pcb_set_fields", {"refs": ["D40"], "set": {"Value": "LED_red"}})
        err, row, led = lengths({})
        check(led is not None and abs(led[0] - kept[0]) < 0.05, "an LED (D40 valued LED_red): its branch counted")
        m.tool("undo", {})
        # beta.19 test report: the "left out" note missing from the diff_pair answer; a branch through
        # two vias, and one to a USBLC with its two I/O pads joined by a track, stayed in; a protection
        # part with both P and N pads counted as an end of the pair (a false P/N swap); uncoupled counted
        # the branch (beta.20 plan)
        left, _, unc = summary({})
        check("USB_D+ D40.1" in left, "diff_pair alone says the branch left out: " + left[:140])
        check(unc is not None and abs(unc - base_unc) < 0.05, f"uncoupled without the branch: {unc} (no branch: {base_unc})")
        _, q = m.tool("query_net", {"net": "USB_D-"})
        segs = [tuple(float(v) for v in re.split("[,>]", f"{a_},{b_}")) for a_, b_ in re.findall(r"TRK \S+ \[USB_D-\] \S+ (\S+)>(\S+) ", q)]
        seg = max(segs, key=lambda s_: abs(s_[2] - s_[0]) + abs(s_[3] - s_[1])) if segs else (150, 154, 180, 154)
        mid_n = [round((seg[0] + seg[2]) / 2, 3), round((seg[1] + seg[3]) / 2, 3)]
        edits = 0
        m.tool("add_footprint", {"footprint": fp, "ref": "D41", "value": "ESD5V", "x": mid_n[0], "y": mid_n[1] + 8, "nets": {"1": "USB_D-", "2": "GND"}})
        err, t = m.tool("route", {"from": "D41.1", "to": mid_n, "waypoints": [[mid_n[0] - 1.5, mid_n[1] + 6, "B.Cu"], [mid_n[0] - 1.5, mid_n[1] + 3, "F.Cu"]]})
        edits += 2
        check(not err and "via" in (t or ""), "a branch D41.1 -> D- through two vias: " + " ".join((t or "").split())[:140])
        err, row, got = lengths({})
        left, _, _ = summary({})
        check(got is not None and abs(got[1] - base[1]) < 0.05 and "USB_D- D41.1" in left,
              f"the branch through vias left out: D- {got[1] if got else '?'} (no branch {base[1]}); " + left[:160])
        err, row, kept2 = lengths({"keep_stubs": True})
        check(kept2 is not None and kept2[1] > base[1] + 3, f"keep_stubs: the via branch counted ({kept2[1] if kept2 else '?'})")
        # a USBLC-like part: its two D+ pads joined by a track, the branch to one of them
        m.tool("add_footprint", {"footprint": fp, "ref": "D42", "value": "USBLC6-2SC6", "x": mid[0] + 8, "y": mid[1] - 6, "nets": {"1": "USB_D+", "2": "USB_D+"}})
        e1, _ = m.tool("route", {"from": "D42.1", "to": "D42.2"})
        e2, t = m.tool("route", {"from": "D42.1", "to": [mid[0] + 8, mid[1]]})
        edits += 3
        check(not e1 and not e2, "D42's pads joined, a branch to the D+ track: " + " ".join((t or "").split())[:120])
        err, row, got = lengths({})
        left, _, _ = summary({})
        check(got is not None and abs(got[0] - base[0]) < 0.05 and "D42.1/2" in left,
              f"the branch to both pads left out: D+ {got[0] if got else '?'} (no branch {base[0]}); " + left[:160])
        # a protection part on both members, turned both ways, between two parts carrying the pair
        # in one order: never a P/N swap of the pair (before: one of the turns was)
        for ref, x in (("J50", mid[0] - 25), ("U50", mid[0] + 25)):
            m.tool("add_footprint", {"footprint": fp, "ref": ref, "x": x, "y": mid[1] + 12, "rotate": 90, "nets": {"1": "USB_D+", "2": "USB_D-"}})
            edits += 1
        m.tool("add_footprint", {"footprint": fp, "ref": "D43", "value": "USBLC6-2SC6", "x": mid[0] - 8, "y": mid[1] + 2, "rotate": 90, "nets": {"1": "USB_D+", "2": "USB_D-"}})
        edits += 1
        counted = []
        for rot in (90, 270):
            m.tool("move_footprints", {"parts": {"D43": {"rotation": rot}}})
            edits += 1
            _, order, _ = summary({})
            check("swapped" not in order and "D43" in order, f"pair order at {rot} deg: D43 not an end ({order[:160]})")
            counted.append(summary({"keep_stubs": True})[1])
        check(any("swapped" in o and "D43" in o for o in counted), "keep_stubs counts D43: one of the turns a swap (as beta.19 said)")
        for _ in range(edits + 7):
            m.tool("undo", {})

        print("[sch_move a sheet]")
        err, t = m.tool("sch_add_sheet", {"name": "Power", "x": 25.4, "y": 25.4})
        check(not err, t.splitlines()[0][:80])
        err, t = m.tool("sch_add_part", {"lib_id": "Device:R", "value": "100", "sheet": "Power"})
        inner = re.match(r"added (\S+) ", t).group(1) if not err else "R?"
        err, t = m.tool("sch_connect", {"nets": {"VIN": [f"{inner}.1"], "GND": [f"{inner}.2"]},
                                        "ports": ["VIN:input", "GND:passive"]})
        check(not err, "Power: ports VIN, GND")
        err, t = m.tool("sch_add_part", {"lib_id": "Device:R", "value": "1k", "x": 127, "y": 50.8})
        outer = re.match(r"added (\S+) ", t).group(1) if not err else "R?"
        err, t = m.tool("sch_connect", {"nets": {"VIN": ["Power.VIN", f"{outer}.1"], "GND": ["Power.GND", f"{outer}.2"]}})
        check(not err, "root: the sheet's pins wired to " + outer + ": " + t.strip()[:60])
        before = netlist(m)
        err, t = m.tool("sch_move", {"ref": "Power", "dx": 12.7, "dy": 5.08})
        check(not err and t.startswith("moved sheet Power @"), "dx/dy: " + " ".join(t.split())[:160])
        check(netlist(m) == before, "the nets are the same")
        err, t = m.tool("sch_move", {"ref": "Power", "x": 50.8, "y": 76.2})
        check(not err and "@(50.8,76.2)" in t.replace(" ", ""), "x/y: " + " ".join(t.split())[:160])
        check(netlist(m) == before, "the nets are still the same")
        err, t = m.tool("sch_move", {"ref": "Power", "rotation": 90})
        check(err and "not rotated" in t, "rotation refused: " + t.strip()[:80])

        print("[sch_title_block]")
        err, t = m.tool("sch_title_block", {})
        check(not err and t.startswith("title block of /"), "read: " + t.strip()[:100])
        err, t = m.tool("sch_title_block", {"title": "Test board", "revision": "B", "date": "2026-12-06",
                                            "comments": {"1": "first", "3": "third"}})
        check(not err and 'rev "B"' in t and "comment 3: third" in t, "set: " + " ".join(t.split())[:160])
        err, t = m.tool("sch_title_block", {"comments": {"10": "x"}})
        check(err and "1" in t and "9" in t, "comment 10 refused: " + t.strip()[:80])
        err, t = m.tool("sch_title_block", {"revision": "C", "all_sheets": True})
        check(not err and "on 2 sheet(s)" in t, "all_sheets: " + t.splitlines()[0][:80])
        err, t = m.tool("sch_title_block", {"sheet": "Power"})
        check(not err and 'rev "C"' in t and 'title ""' in t, "Power has rev C, its own (empty) title: " + " ".join(t.split())[:120])
        err, t = m.tool("sch_save", {})
        check(not err, "saved")
        root = open(sch, encoding="utf-8").read()
        check('(rev "C")' in root and '(title "Test board")' in root and '(comment 3 "third")' in root,
              "the root file has title, rev C, comment 3")
        check('(rev "C")' in open(os.path.join(proj, "Power.kicad_sch"), encoding="utf-8").read(), "Power.kicad_sch has rev C")
        print("[fab: hand-soldered headers, JLCPCB classes]")
        err, t = m.tool("lib_create_footprint", {"kind": "header", "pins": 2, "rows": 1, "pitch": 2.54})
        hdr = re.search(r"made (kicadd:\S+?):", t or "")
        check(not err and hdr, "a 1x2 header footprint: " + (t or "").strip()[:80])
        err, t = m.tool("add_footprint", {"footprint": hdr.group(1) if hdr else "", "ref": "J1", "x": 140, "y": 120,
                                          "nets": {"1": "SIG", "2": "GND"}})
        check(not err, "J1 placed (no LCSC number)")
        # R1 and R2: one LCSC number on two BOM lines (their values differ); J1 a through-hole extended part
        m.tool("pcb_set_fields", {"parts": {"R1": {"LCSC": "C25804", "Value": "10k"}, "R2": {"LCSC": "C25804", "Value": "10k 1%"},
                                            "R3": {"LCSC": "C1525"}}})
        err, t = m.tool("export", {"fab": {"refill": False, "drc": False}})
        j1 = next((ln.strip() for ln in t.splitlines() if "J1" in ln), "")
        check(not err and "through-hole: soldered by hand?" in j1, "J1 without a number: maybe hand-soldered: " + j1[:160])

        def hand_list(t):
            """the hand-solder file's rows (None: not written)"""
            d = re.search(r"fabrication files in (.+?):\n", t or "")
            f = re.search(r"hand-solder list: (\S+) \((\d+) part", t or "")
            if not d or not f:
                return None
            return open(os.path.join(d.group(1), f.group(1)), encoding="utf-8").read().splitlines()
        rows = hand_list(t)
        check(rows is not None and rows[0] == "Designator,Value,Footprint,Quantity" and any(r.startswith('"J1"') or r.startswith("J1,") for r in rows),
              "hand-solder.csv lists J1 (no LCSC number): " + str(rows)[:160])
        check(rows is not None and not any(r.split(",")[0].strip('"') in ("R1", "R2", "R3") for r in rows[1:]),
              "the parts with an LCSC number are not in it")
        if a.index:
            cls = next((ln.strip() for ln in t.splitlines() if "JLCPCB part classes" in ln), "")
            check("2 basic" in cls and "0 extended" in cls,
                  "the BOM's classes counted per LCSC number (C25804 on two lines once): " + (cls or t[-300:])[:200])
            m.tool("pcb_set_fields", {"parts": {"J1": {"LCSC": "C492401"}}})
            err, t = m.tool("export", {"fab": {"refill": False, "drc": False}})
            cls = next((ln.strip() for ln in t.splitlines() if "JLCPCB part classes" in ln), "")
            check("0 extended" in cls and "Through-hole extended types, not counted" in cls and "C492401 (J1)" in cls,
                  "J1's extended header: through-hole, apart from the SMT fee: " + cls[:240])
            m.tool("pcb_set_fields", {"parts": {"J1": {"LCSC": ""}}})
        err, t = m.tool("pcb_set_fields", {"parts": {"J1": {"exclude_from_bom": True, "exclude_from_pos": True}}})
        err, t = m.tool("export", {"fab": {"refill": False, "drc": False}})
        check(not err and "nobody buys" not in t and "J1" in t, "J1 excluded: left out, no 'mark them DNP' check: "
              + next((ln.strip() for ln in t.splitlines() if "J1" in ln), "")[:120])
        rows = hand_list(t)
        check(rows is not None and any(r.split(",")[0].strip('"') == "J1" for r in rows[1:]),
              "J1 through-hole and out of the BOM: still in hand-solder.csv: " + str(rows)[:120])
        m.tool("pcb_set_fields", {"parts": {"J1": {"dnp": True}}})
        err, t = m.tool("export", {"fab": {"refill": False, "drc": False}})
        rows = hand_list(t)
        check(not err and (rows is None or not any(r.split(",")[0].strip('"') == "J1" for r in rows[1:])),
              "J1 DNP: not in the hand-solder list: " + str(rows)[:120])
        m.tool("pcb_set_fields", {"parts": {"J1": {"dnp": False}}})
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

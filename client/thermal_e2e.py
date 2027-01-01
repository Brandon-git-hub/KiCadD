"""refill_zones {fix_thermals}: starved thermal reliefs (beta.25; headless).

usage: python3 -I thermal_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

A tiny board, GND poured on F.Cu and on part of B.Cu, pads with one spoke of the two asked:
  U1  three sides taken, the corners free    a short track into the pour
  U2  its one spoke ends in a pocket of the pour cut off from the rest: a via in it, so joined too
  U3  the corners taken too, GND below       a via beside it
  U4  as U3, no GND below                    nothing; the reason and what is in the way
  U6  VCC, its other layer's pour is not under its own: a via, but DRC still lists the pad (said)
Two more on a board of their own, a strip of a VCC pour beside the GND pad (B2, 2027-01-01: the short track
cut the 3.3 V pour in two and DRC had nothing to say):
  U1  the strip 0.4 mm wide, GND past it: no track over it, a via on the pad's other side; VCC stays one piece
  U2  the same without GND below: nothing added, the VCC pour named
One undo for all of it, no new DRC, nothing added by a second run, the pour's connection kept.
Then demo boards, more spokes asked by a rule: as many starved thermals found as KiCad's DRC
reports, fewer after, no other violation more.
"""

import argparse
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402
from route_e2e import drc_kinds, tracks  # noqa: E402

GND = ("1", (0, 0), (1, 1), "GND")
SIDES = [(0, -0.9), (0, 0.9), (0.9, 0)]
CORNERS = [(-0.9, -0.9), (-0.9, 0.9), (0.9, -0.9), (0.9, 0.9)]


def kinds(t):
    """drc_kinds, warnings too"""
    out = drc_kinds(t)
    m = re.search(r"warnings: (.*)", t)
    for k, n in re.findall(r"(\w+) (\d+)", m.group(1)) if m else []:
        out[k] = out.get(k, 0) + int(n)
    return out


def dots(places, first=2):
    return [(str(first + i), p, (0.3, 0.3), "X") for i, p in enumerate(places)]


def head(t):
    return t.splitlines()[0] if t else ""


def rows(t, ref):
    return [ln.strip() for ln in t.splitlines() if ln.startswith(f"  {ref}.")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    a.build, work = os.path.abspath(a.build), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)

    pcb = os.path.join(work, "thermal.kicad_pcb")
    # U2's pocket: walls above, below and right of it
    pocket = [("9", (2.4, -1.15), (3.2, 0.5), "X"), ("10", (2.4, 1.15), (3.2, 0.5), "X"), ("11", (4.2, 0), (0.4, 2.8), "X")]
    tiny_board.write(pcb, [
        ("U1", (88, 90), "F", [GND] + dots(SIDES)),
        ("U2", (97, 90), "F", [GND] + dots(SIDES[:2] + [(-0.9, 0)] + CORNERS[:2]) + pocket),
        ("U3", (110, 90), "F", [GND] + dots(SIDES + CORNERS)),
        ("U4", (130, 90), "F", [GND] + dots(SIDES + CORNERS)),
        ("U5", (85, 97), "F", [GND]),
        ("U6", (100, 115), "F", [("1", (0, 0), (1, 1), "VCC")] + dots(SIDES[:2] + CORNERS[:2])),
    ])

    cli, kicadd_mcp, env = binaries(a.build)

    def session(board, name):
        sock = os.path.join(work, name + ".sock")
        server = Server(a.build, sock, board, env, os.path.join(work, name + ".log"))
        check(server.start(), f"{name}: api-server up")
        return server, Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)

    server, mcp = session(pcb, "tiny")
    try:
        print("[tiny board]")
        for net, layer, rect in (("GND", "F.Cu", [80, 80, 140, 100]), ("GND", "B.Cu", [80, 80, 118, 100]),
                                 ("VCC", "F.Cu", [90, 112, 100.3, 118]), ("VCC", "B.Cu", [101, 105, 110, 125])):
            mcp.tool("zones", {"create": {"net": net, "layers": [layer], "rect": rect}})
        err, t = mcp.tool("refill_zones")
        check(not err and "starved" not in t, "a plain refill: nothing about thermals: " + head(t))
        err, t = mcp.tool("run_drc")
        base = drc_kinds(t)
        check(base.get("starved_thermal") == 5, f"five starved pads by DRC: {base}")
        check('"fix_thermals": true' in t, "run_drc names fix_thermals")

        n0 = tracks(mcp)
        err, t = mcp.tool("refill_zones", {"fix_thermals": True})
        print("       " + "\n       ".join(t.splitlines()))
        check(not err and head(t).startswith("all zones refilled in") and "starved thermals 5 -> 2 (1 short track(s), 3 via(s) with a track added; one undo)" in head(t),
              "the first line: 5 -> 2, what was added")
        check(rows(t, "U1") == ["U1.1 [GND] F.Cu: 1 track(s) into the pour"], "U1: a track")
        check(len(rows(t, "U2")) == 1 and re.match(r"U2\.1 \[GND\] F\.Cu: via to B\.Cu @9[789]\.", rows(t, "U2")[0]), "U2: a via in the pocket")
        check(len(rows(t, "U3")) == 1 and "F.Cu: via to B.Cu @" in rows(t, "U3")[0], "U3: a via beside it, in both pours")
        check(len(rows(t, "U6")) == 1 and "1 of 2 spokes; joined by a new via to B.Cu @" in rows(t, "U6")[0]
              and "DRC still lists the pad" in t, "U6: a via outside its pour, still listed, said why")
        check(len(rows(t, "U4")) == 1 and "[X]" in rows(t, "U4")[0] and "no free spot for a via" in rows(t, "U4")[0], "U4: left, with the reason")
        check("warning: still starved (2)" in t, "the warning (batch shows it)")

        err, t = mcp.tool("run_drc")
        after = drc_kinds(t)
        check(after.get("starved_thermal") == 2 and not re.search(r"starved_thermal.*U[123]\.1", t), f"DRC agrees: {after}")
        check(not {k for k, n in after.items() if n > base.get(k, 0)}, "no other violation more")
        err, t = mcp.tool("zones")
        check("solid" not in t, "the pours still have thermal reliefs")

        n1 = tracks(mcp)
        err, t = mcp.tool("refill_zones", {"fix_thermals": True})
        check(not err and "2 -> 2 (0 short track(s), 0 via(s) with a track added)" in head(t) and "joined by its via to B.Cu" in t and tracks(mcp) == n1,
              "again: nothing more added: " + head(t))

        err, t = mcp.tool("undo")
        check(not err and tracks(mcp) == n0, "one undo takes it all back: " + head(t))
        mcp.tool("refill_zones")
        err, t = mcp.tool("run_drc")
        check(drc_kinds(t) == base, "the board as before")
        err, t = mcp.tool("undo", {"redo": True})
        check(not err and tracks(mcp) == n1, "redo puts it all back: " + head(t))

        err, t = mcp.tool("batch", {"steps": [{"tool": "refill_zones", "args": {"fix_thermals": True}}]})
        check(not err and "starved thermals" in t and "warning: still starved" in t, "batch: the count and the warning")

        mcp.tool("undo")
        mcp.tool("zones", {"nets": ["GND", "VCC"], "connection": "solid"})
        err, t = mcp.tool("refill_zones", {"fix_thermals": True})
        check(not err and head(t).endswith("; no starved thermals"), "a solid pour: none: " + head(t))
    finally:
        mcp.close()
        server.stop()

    print("[another net's pour in the way]")
    pcb2 = os.path.join(work, "strip.kicad_pcb")
    walls = dots(SIDES[:2] + CORNERS[:2] + [(0.8, -0.9), (0.8, 0.9)])
    tiny_board.write(pcb2, [
        ("U1", (100, 90), "F", [GND] + walls + [("20", (1.4, -5), (0.4, 0.4), "VCC"), ("21", (1.4, 5), (0.4, 0.4), "VCC")]),
        ("U2", (100, 110), "F", [GND] + walls + [("20", (1.4, -5), (0.4, 0.4), "VCC"), ("21", (1.4, 5), (0.4, 0.4), "VCC")]),
    ])
    server, mcp = session(pcb2, "strip")

    def vcc():
        """pieces of the VCC pour's copper on F.Cu"""
        mcp.tool("save_board")
        s = open(pcb2, encoding="utf-8").read()
        return [len(re.findall(r"\(filled_polygon", z)) for z in re.findall(r"\n\t\(zone\n(.*?)\n\t\)", s, re.S) if '"VCC"' in z]

    try:
        for y, below in ((90, True), (110, False)):
            mcp.tool("zones", {"create": {"net": "GND", "layers": ["F.Cu"], "rect": [92, y - 8, 108, y + 8]}})
            mcp.tool("zones", {"create": {"net": "VCC", "layers": ["F.Cu"], "rect": [101.2, y - 6, 101.6, y + 6], "priority": 5, "connection": "solid",
                                          "clearance": 0.2}})
            if below:
                mcp.tool("zones", {"create": {"net": "GND", "layers": ["B.Cu"], "rect": [92, y - 8, 108, y + 8]}})
        err, t = mcp.tool("run_drc")
        check(vcc() == [1, 1] and drc_kinds(t).get("starved_thermal") == 2, f"two starved pads, each strip one piece: {vcc()} {drc_kinds(t)}")
        err, t = mcp.tool("refill_zones", {"fix_thermals": True})
        print("       " + "\n       ".join(t.splitlines()))
        check(vcc() == [1, 1], f"each strip still one piece: {vcc()}")
        check(any("via to B.Cu" in r for r in rows(t, "U1")), "U1: a via instead")
        check(any("VCC pour" in r for r in rows(t, "U2")), "U2: left, the VCC pour named")
    finally:
        mcp.close()
        server.stop()

    total = 0

    for name in ("interf_u", "pic_programmer", "video", "kit-dev-coldfire-xilinx_5213", "stickhub"):
        src = os.path.join(a.kicad, "demos", name)
        board = next((f for f in sorted(os.listdir(src)) if f.lower().endswith(".kicad_pcb")), None) if os.path.isdir(src) else None

        if not board:
            continue

        print(f"[{board}]")
        shutil.copytree(src, os.path.join(work, name))
        with open(os.path.join(work, name, board[:-10] + ".kicad_dru"), "a", encoding="utf-8") as f:
            f.write(('' if f.tell() else "(version 1)\n") + "(rule spokes (constraint min_resolved_spokes 4))\n")
        server, mcp = session(os.path.join(work, name, board), name[:8])
        try:
            mcp.tool("refill_zones")
            err, t = mcp.tool("run_drc")
            base, n0 = kinds(t), tracks(mcp)
            err, t = mcp.tool("refill_zones", {"fix_thermals": True})
            print("       " + "\n       ".join(ln[:200] for ln in t.splitlines()[:30]))
            m = re.search(r"starved thermals (\d+) -> (\d+)", head(t))
            found, left = (int(m.group(1)), int(m.group(2))) if m else (0, 0)
            total += found
            check(not err and found == base.get("starved_thermal", 0), f"found {found}, DRC {base.get('starved_thermal', 0)}")
            err, t = mcp.tool("run_drc")
            after = kinds(t)
            check(after.get("starved_thermal", 0) == left, f"left {left}, DRC {after.get('starved_thermal', 0)}")
            more = {k: (base.get(k, 0), n) for k, n in after.items() if n > base.get(k, 0)}
            check(not more, f"no other violation more {more or ''}")
            if tracks(mcp) != n0:
                mcp.tool("undo")
                check(tracks(mcp) == n0, "one undo")
        finally:
            mcp.close()
            server.stop()

    check(total > 50, f"the demo boards had {total} starved thermals to fix")
    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

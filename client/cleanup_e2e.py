"""cleanup_tracks on pic_programmer (headless), with copper made untidy in the file first:

  * a segment twice (the same ends), a segment split into two collinear halves, a dangling stub
    off a track's end
  * dry run: counts per kind, nothing changed (board_diff against the file: no changes)
  * the run: the duplicate and the split go, the stub stays (remove_dangling off), the unrouted
    count is unchanged; remove_dangling then takes the stub
  * undo twice: the board is as loaded again

usage: python3 -I cleanup_e2e.py --build BUILD --demos KICAD/demos --work DIR
"""

import argparse
import os
import re
import shutil
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--demos", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    shutil.copytree(os.path.join(a.demos, "pic_programmer"), os.path.join(work, "p"))
    pcb = os.path.join(work, "p", "pic_programmer.kicad_pcb")

    # the untidy copper: three straight segments of the board, each on its own net
    text = open(pcb, encoding="utf-8").read()
    segs = list(re.finditer(r'\t\(segment\n\t\t\(start ([-\d.]+) ([-\d.]+)\)\n\t\t\(end ([-\d.]+) ([-\d.]+)\)\n\t\t\(width ([\d.]+)\)\n'
                            r'\t\t\(layer "([^"]+)"\)\n\t\t\(net "([^"]*)"\)\n\t\t\(uuid "[^"]+"\)\n\t\)\n', text))
    straight = [s for s in segs if (s.group(1) == s.group(3) or s.group(2) == s.group(4))
                and abs(float(s.group(1)) - float(s.group(3))) + abs(float(s.group(2)) - float(s.group(4))) > 4]
    picked, nets = [], set()
    for s in straight:
        if s.group(7) not in nets and s.group(7):
            picked.append(s)
            nets.add(s.group(7))
        if len(picked) == 3:
            break
    check(len(picked) == 3, "three straight segments on three nets: " + ", ".join(p.group(7) for p in picked))

    def seg(x0, y0, x1, y1, w, layer, net):
        return (f'\t(segment\n\t\t(start {x0} {y0})\n\t\t(end {x1} {y1})\n\t\t(width {w})\n\t\t(layer "{layer}")\n'
                f'\t\t(net "{net}")\n\t\t(uuid "{uuid.uuid4()}")\n\t)\n')

    dup, split, stub = picked
    x0, y0, x1, y1 = (float(dup.group(i)) for i in range(1, 5))
    extra = seg(x0, y0, x1, y1, dup.group(5), dup.group(6), dup.group(7))
    x0, y0, x1, y1 = (float(split.group(i)) for i in range(1, 5))
    xm, ym = round((x0 + x1) / 2, 4), round((y0 + y1) / 2, 4)
    halves = seg(x0, y0, xm, ym, split.group(5), split.group(6), split.group(7)) + seg(xm, ym, x1, y1, split.group(5), split.group(6), split.group(7))
    # a 1 mm stub at right angles from the segment's middle (a T: its own end touches nothing)
    x0, y0 = round((float(stub.group(1)) + float(stub.group(3))) / 2, 4), round((float(stub.group(2)) + float(stub.group(4))) / 2, 4)
    horizontal = stub.group(2) == stub.group(4)
    sx, sy = (x0, round(y0 + 1.0, 4)) if horizontal else (round(x0 + 1.0, 4), y0)
    dangling = seg(x0, y0, sx, sy, stub.group(5), stub.group(6), stub.group(7))
    text = text.replace(split.group(0), halves, 1)
    text = text.replace(dup.group(0), dup.group(0) + extra, 1)
    text = text.replace(stub.group(0), stub.group(0) + dangling, 1)
    open(pcb, "w", encoding="utf-8").write(text)
    print(f"  untidy: {dup.group(7)} twice, {split.group(7)} split in two, {stub.group(7)} with a 1 mm stub to {sx:g},{sy:g}")

    sock = os.path.join(work, "s.sock")
    _, kicadd_mcp, env = binaries(os.path.abspath(a.build))
    server = Server(a.build, sock, pcb, env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up on the untidy board")
    m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)
    try:
        err, t = m.tool("refill_zones", {})
        check(not err, "zones refilled (the file's fill predates the stub)")
        err, t = m.tool("board_summary", {})
        tracks0 = int(re.search(r"tracks=(\d+)", t).group(1))
        unc0 = int(re.search(r"unconnected=(\d+)", t).group(1))
        print("[dry run]")
        err, t = m.tool("cleanup_tracks", {"dry_run": True})
        print("      " + " | ".join(t.strip().splitlines())[:240])
        check(not err and "would clean:" in t and "1 duplicate track(s)" in t and "collinear pair(s) merged" in t
              and "dangling" not in t, "counts per kind, no dangling (off by default)")
        err, t = m.tool("board_diff", {})
        check(not err and t.startswith("no changes against "), "dry run: the board unchanged")

        print("[clean]")
        err, t = m.tool("cleanup_tracks", {})
        print("      " + " | ".join(t.strip().splitlines())[:240])
        check(not err and "cleaned:" in t and "undo: \"cleanup tracks\"" in t, "cleaned, one undo")
        err, s = m.tool("board_summary", {})
        tracks1 = int(re.search(r"tracks=(\d+)", s).group(1))
        unc1 = int(re.search(r"unconnected=(\d+)", s).group(1))
        check(tracks1 <= tracks0 - 2, f"the duplicate and one half gone: tracks {tracks0} -> {tracks1}")
        check(unc1 == unc0, f"connectivity the same: unconnected {unc0} -> {unc1}")
        err, n = m.tool("query_net", {"net": stub.group(7)})
        tip = f"{sx:g},{sy:g}"
        err, q = m.tool("query_area", {"x": sx, "y": sy, "radius": 0.6})
        check(q.count("PAD ") == 0 and q.count("VIA ") == 0, "nothing else at the stub's end: " + " | ".join(q.splitlines()[1:4]))
        check(tip in n, f"the stub (to {tip}) is still there (remove_dangling off)")
        err, t = m.tool("cleanup_tracks", {"remove_dangling": True, "nets": [stub.group(7)]})
        print("      " + " | ".join(t.strip().splitlines())[:200])
        check(not err and "dangling track(s)" in t, "remove_dangling on its net: the stub goes")
        err, n = m.tool("query_net", {"net": stub.group(7)})
        check(tip not in n, "the stub is gone")
        err, t = m.tool("cleanup_tracks", {"nets": ["NO_SUCH_NET"]})
        check(err and "no net NO_SUCH_NET" in t, "an unknown net is refused")

        print("[undo]")
        for _ in range(2):
            err, t = m.tool("undo", {})
            check(not err, "undo: " + t.strip().splitlines()[0][:80])
        err, s = m.tool("board_summary", {})
        check(int(re.search(r"tracks=(\d+)", s).group(1)) == tracks0, "the track count as loaded")
        err, t = m.tool("board_diff", {})
        check(not err and t.startswith("no changes against "), "the board as loaded: " + t.splitlines()[0][:100])
    finally:
        m.close()
        server.stop()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

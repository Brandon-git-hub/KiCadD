"""auto_place's decoupling capacitors, and near rules to a pin (beta.25; headless).

usage: python3 -I decap_e2e.py --build BUILD --work DIR

Tiny boards, the small parts off the board, the ICs fixed on it:
  one IC       four VDD pins, four 0402 caps, a bulk one and a crowd of resistors: one small cap
               per pin, each close to it, though all of them share one net
  two ICs      a regulator with one pin on the rail gets its cap too
  near         to a pin ("U1.17"): met and measured there; a pin that is not there, or on another
               net, refused with the pins that would do; between centres and too small: says the
               least that fits and points at the pin form
  fine pitch   the escape room said as the reason; back_decaps gets under the pin
  BGA          a ball inside: the least that fits from the top
  no types     a board without pin types: the net alone, said
"""

import argparse
import math
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402


def quad(per_side, pitch, half, size, power, rail="3V3", typed=True, extra=()):
    """A QFP / QFN ring: pads 1.. counter-clockwise from the top of the left side; power: the numbers on the rail."""
    pads, n = [], 0
    long, short = size
    for side in range(4):
        for k in range(per_side):
            n += 1
            t = (k - (per_side - 1) / 2) * pitch
            at, box = [((-half, t), (long, short)), ((t, half), (short, long)), ((half, -t), (long, short)), ((-t, -half), (short, long))][side]
            net = rail if n in power else f"S{n}"
            pads.append((str(n), at, box, net) + ((("power_in" if n in power else "bidirectional"),) if typed else ()))
    return pads + list(extra)


def two(net, w=0.5, gap=0.96):
    return [("1", (-gap / 2, 0), (w, 0.6), net, "passive"), ("2", (gap / 2, 0), (w, 0.6), "GND", "passive")]


def resistors(count, nets):
    return [(f"R{k + 1}", (20 + 2 * (k % 10), 20 + 2 * (k // 10)), "F",
             [("1", (-0.48, 0), (0.5, 0.6), nets[k % len(nets)], "passive"), ("2", (0.48, 0), (0.5, 0.6), f"X{k}", "passive")])
            for k in range(count)]


class Board:
    def __init__(self, a, work, name, parts):
        self.pcb = os.path.join(work, name + ".kicad_pcb")
        tiny_board.write(self.pcb, parts)
        _, kicadd_mcp, env = binaries(a.build)
        sock = os.path.join(work, name + ".sock")
        self.server = Server(a.build, sock, self.pcb, env, os.path.join(work, name + ".log"))
        check(self.server.start(), f"api-server up on {name}")
        self.m = Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)

    def place(self, **args):
        err, t = self.m.tool("auto_place", dict({"time_limit": 3, "silk_room": False, "detail": True}, **args))
        return err, t

    def pad(self, name, net):
        err, t = self.m.tool("query_net", {"net": net, "limit": 200} if False else {"net": net})
        m = re.search(rf"^PAD {re.escape(name)} \S+ \S+ @([\d.]+),([\d.]+)", t, re.M)
        return (float(m.group(1)), float(m.group(2)))

    def close(self):
        self.m.close()
        self.server.stop()


def pins(t):
    """{"C5": ("U1.17", 1.9)} from the reply's decoupling line"""
    m = re.search(r"decoupling, pad to pin[^:]*: (.*)", t)
    return {c: (p, float(d)) for c, p, d in re.findall(r"(C\d+) (\S+) ([\d.]+) mm", m.group(1))} if m else {}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    a.build, work = os.path.abspath(a.build), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)

    gnd = ("P0", (130, 125), "F", [(str(k), (0.8 * k, 0), (0.5, 0.5), "GND", "passive") for k in range(8)])   # ground: the largest net
    small = [(f"C{k}", (20 + 2 * k, 10), "F", two("3V3")) for k in range(1, 5)]
    bulk = ("C5", (40, 10), "F", two("3V3", 1.2, 2.4))
    lqfp = quad(11, 0.8, 5.7, (1.5, 0.5), {6, 17, 28, 39})

    print("[one IC, four supply pins]")
    b = Board(a, work, "one", [("U1", (110, 105), "F", lqfp), gnd, bulk] + small + resistors(20, [f"S{n}" for n in range(1, 21)]))
    try:
        err, t = b.place()
        got = pins(t)
        print("      ", got)
        check(not err and {got[f"C{k}"][0] for k in range(1, 5)} == {"U1.6", "U1.17", "U1.28", "U1.39"}, "one small cap per VDD pin")
        check(all(got[f"C{k}"][1] <= 3 for k in range(1, 5)), "each within 3 mm of its pin")
        d = math.dist(b.pad("C1.1", "3V3"), b.pad(got["C1"][0], "3V3"))
        check(abs(d - got["C1"][1]) < 0.06, f"the distance said is the one on the board ({d:.2f})")
        check("C5" in got, "the bulk one has a pin as well")

        print("[near, to a pin]")
        b.m.tool("undo")
        err, t = b.place(rules={"near": [{"refs": ["C1", "U1.17"], "max": 2.6}]})
        print("      ", t.strip()[:300]) if "C1" not in pins(t) else None
        check(not err and "rules not met" not in t and pins(t).get("C1", ("",))[0] == "U1.17", f"met, and it is that pin: {pins(t).get('C1')}")
        check(len({p for p, _ in (pins(t)[f'C{k}'] for k in range(1, 5))}) == 4, "the others go round it, one per pin")
        b.m.tool("undo")
        err, t = b.place(rules={"near": [{"refs": ["C1", "U1.99"], "max": 2}]})
        check(err and "no pad U1.99" in t and "U1.17 (3V3)" in t, "a pin that is not there: " + t.strip()[:160])
        err, t = b.place(rules={"near": [{"refs": ["C1", "U1.5"], "max": 2}]})
        check(err and "U1.5 is on S5" in t and "C1 has no pad there" in t and "U1.6 (3V3)" in t, "a pin on another net: " + t.strip()[:200])
        err, t = b.place(rules={"near": [{"refs": ["C*.1", "U1"], "max": 2}]})
        check(err and "a pin of one part" in t, "a pin of a pattern: refused")

        print("[near, between centres, too small]")
        err, t = b.place(rules={"near": [{"refs": ["C1", "U1"], "max": 5}]})
        row = next((ln for ln in t.splitlines() if "mm apart" in ln), "")
        print("      ", row.strip()[:260])
        check(re.search(r"C1 U1: [\d.]+ mm apart \(max 5\.0\); [\d.]+ mm is the least that fits here", row) and '"U1.<pin>"' in row,
              "says the least that fits, and the pin form")
        b.m.tool("undo")
    finally:
        b.close()

    print("[two ICs on one rail]")
    reg = [("1", (-1.1, -0.95), (0.6, 0.5), "VIN", "power_in"), ("2", (-1.1, 0), (0.6, 0.5), "GND", "power_in"), ("3", (-1.1, 0.95), (0.6, 0.5), "S1", "input"),
           ("4", (1.1, 0.95), (0.6, 0.5), "NC4", "no_connect"), ("5", (1.1, -0.95), (0.6, 0.5), "3V3", "power_out")]
    b = Board(a, work, "two", [("U1", (120, 110), "F", lqfp), ("U2", (90, 90), "F", reg), gnd, bulk,
                               ("J1", (100, 125), "F", [(str(k), (1.27 * k, 0), (0.8, 1.5), "3V3", "passive") for k in range(8)])] + small)
    try:
        err, t = b.place()
        got = pins(t)
        print("      ", got)
        check(sum(p == "U2.5" for p, _ in got.values()) == 1 and not any(p.startswith("J1") for p, _ in got.values()),
              "the regulator's output has one, the connector none")
        check(len({p for p, _ in got.values()}) == 5, "five caps, five pins")
        check(max(d for _, d in got.values()) <= 4, "all close")
    finally:
        b.close()

    print("[fine pitch: escape room, the bottom side]")
    qfn = quad(14, 0.4, 3.45, (0.8, 0.2), {7, 21, 35, 49}, extra=[("57", (0, 0), (4, 4), "GND", "power_in")])
    b = Board(a, work, "qfn", [("U1", (110, 105), "F", qfn), gnd] + small)
    try:
        err, t = b.place(rules={"near": [{"refs": ["C1", "U1.7"], "max": 0.8}]})
        row = next((ln for ln in t.splitlines() if "mm apart" in ln), "")
        print("      ", row.strip()[:260])
        check("C1 U1.7: " in row and "is the least that fits here" in row and "escape_room" in row and "back_decaps=true" in row, "why not, and the ways out")
        top = pins(t)["C1"][1]
        check(all(p != "U1.57" for p, _ in pins(t).values()), "no cap for the exposed pad")
        b.m.tool("undo")
        err, t = b.place(back_decaps=True)
        got = pins(t)
        print("      ", got)
        check(max(d for _, d in got.values()) < top, f"under the IC: {max(d for _, d in got.values())} mm at most, {top} from the top")
    finally:
        b.close()

    print("[BGA]")
    balls = [(f"{chr(65 + r)}{c + 1}", ((c - 4.5) * 0.8, (r - 4.5) * 0.8), (0.4, 0.4), "3V3" if (r, c) in ((4, 4), (5, 5)) else "GND" if (r, c) in ((4, 5), (5, 4)) else f"S{r}{c}",
              "power_in" if 4 <= r <= 5 and 4 <= c <= 5 else "bidirectional") for r in range(10) for c in range(10)]
    b = Board(a, work, "bga", [("U1", (110, 105), "F", balls), gnd] + small[:2])
    try:
        err, t = b.place(rules={"near": [{"refs": ["C1", "U1.E5"], "max": 2}]})
        row = next((ln for ln in t.splitlines() if "mm apart" in ln), "")
        print("      ", row.strip()[:260])
        m = re.search(r"([\d.]+) mm is the least that fits here", row)
        check(m and float(m.group(1)) > 3.5 and "back_decaps" in row, "a ball in the middle: the body's edge is as near as the top allows")
        check(len({p for p, _ in pins(t).values()}) == 2, f"a ball each: {pins(t)}")
    finally:
        b.close()

    print("[no pin types]")
    plain = [(r, at, s, [p[:4] for p in pads]) for r, at, s, pads in [("U1", (110, 105), "F", lqfp), gnd] + small]
    b = Board(a, work, "plain", plain)
    try:
        err, t = b.place()
        check(len({p for p, _ in pins(t).values()}) == 4 and "4 by net alone" in t, "still one per pin, by the net, and said")
    finally:
        b.close()

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

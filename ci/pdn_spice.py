"""The README's impedance picture: pdn against ngspice with the capacitor maker's SPICE models.

pdn runs on the board; its capacitors' mounting, planes, regulator and load vias go into an ngspice
netlist twice: with pdn's own C / ESR / ESL (must give pdn's curve: checks the arithmetic) and with
the maker's models in their place (shows what pdn's estimates are worth). Not a measurement. The
values are read from pdn's answer (3 digits), so its line is within about 1 % of the tool's own.

usage: python3 -I ci/pdn_spice.py --build ../build-lean --board X.kicad_pcb --net +3V3 --at U1
         --models DIR --ngspice NGSPICE --work DIR [--target 0.2] [--title T] [--maker Samsung]

--models: one plain .lib per part number, at the rail's DC bias. They are not in this repository.
  Samsung: weblib.samsungsem.com, MLCC, pick the part, set the DC bias (3.3 V, 25 °C), Download >
  SPICE > Precise Model > Pspice(.lib). (The "interactive" library is encrypted: ngspice cannot.)
  A file is found by the start of the capacitor's "Manufacturer Part" field.
"""

import argparse
import math
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "client"))
from m5_e2e import Mcp, Server, binaries  # noqa: E402

UNIT = {"G": 1e9, "M": 1e6, "k": 1e3, "": 1, "m": 1e-3, "µ": 1e-6, "n": 1e-9, "p": 1e-12, "f": 1e-15}


def si(text):
    m = re.match(r"~?([-\d.e+]+) ?([GMkmµnpf]?)", text)
    return float(m[1]) * UNIT[m[2]]


def pdn_text(a, board):
    _, mcp, env = binaries(a.build)
    env = dict(env, KICADD_LCSC_OFFLINE="1")
    sock = os.path.join(a.work, "s.sock")
    srv = Server(a.build, sock, board, env, os.path.join(a.work, "server.log"))
    if not srv.start():
        sys.exit("the api-server did not start: " + os.path.join(a.work, "server.log"))
    m = Mcp([mcp, "--socket", sock, "--stdio"], env)
    try:
        err, t = m.tool("pdn", {"net": a.net, "at": a.at, "target": a.target, "detail": True})
    finally:
        m.close()
        srv.stop()
    if err:
        sys.exit(t)
    return t


def network(t):
    caps = []
    for g in re.split(r"\n  (?=\d+x )", t)[1:]:
        c, r, l = (si(re.search(p, g)[1]) for p in (r"C_eff ([\d.]+ .?)F", r"ESR (~?[\d.]+ .?)Ω", r", L ([\d.]+ .?)H"))
        for ref, mount in re.findall(r"\n    (\S+) .*?: mount ([\d.]+ .?)H", g):
            caps.append((ref, c, r, l, si(mount)))
    planes = re.search(r"\nplanes: .*?: ([\d.]+ .?)F", t)
    vrm = re.search(r"\nregulator: ([\d.]+ .?)Ω \+ ([\d.]+ .?)H", t)
    load = re.search(r"its vias ([\d.]+ .?)H", t)
    return caps, si(planes[1]) if planes else 0, si(vrm[1]), si(vrm[2]), si(load[1])


def makers_parts(board):
    out = {}
    text = open(board, encoding="utf-8").read()
    for b in re.split(r"\n\t\(footprint ", text)[1:]:
        p = dict(re.findall(r'\(property "([^"]+)" "([^"]*)"', b))
        out[p.get("Reference")] = p.get("Manufacturer Part", "")
    return out


def models(folder):
    """{part number: (subckt name, its lines)}"""
    out = {}
    for f in sorted(os.listdir(folder)):
        if not f.lower().endswith(".lib"):
            continue
        lines = [x for x in open(os.path.join(folder, f), encoding="utf-8", errors="replace").read().splitlines() if x and x[0] != "*"]
        name = next(x.split()[1] for x in lines if x.lower().startswith(".subckt"))
        out[name.split("_")[0]] = (name, lines)
    return out


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    for x in ("build", "board", "net", "at", "models", "ngspice", "work"):
        ap.add_argument("--" + x, required=True)
    ap.add_argument("--target", type=float, default=0.2)
    ap.add_argument("--title", default="")
    ap.add_argument("--maker", default="Samsung")
    a = ap.parse_args()
    for x in ("build", "board", "models", "ngspice", "work"):
        setattr(a, x, os.path.abspath(getattr(a, x)))
    os.makedirs(a.work, exist_ok=True)

    src = os.path.dirname(a.board)   # work on a copy: the server may write beside the board
    copy = os.path.join(a.work, "board")
    shutil.rmtree(copy, ignore_errors=True)
    shutil.copytree(src, copy)
    t = pdn_text(a, os.path.join(copy, os.path.basename(a.board)))
    open(os.path.join(a.work, "pdn.txt"), "w", encoding="utf-8").write(t)
    caps, cp, vr, vl, ll = network(t)
    parts, lib = makers_parts(a.board), models(a.models)
    used = {}
    for ref, *_ in caps:
        used[ref] = next((k for k in lib if parts.get(ref, "").startswith(k)), None)
        if not used[ref]:
            sys.exit(f"no model for {ref} ({parts.get(ref)}) in {a.models}")

    def spice(name, makers):
        n = [f"* {a.net} at {a.at}: {name}", "I1 0 load dc 0 ac 1", f"Lload load rail {ll:g}", f"Rvrm rail vrm {vr:g}", f"Lvrm vrm 0 {vl:g}"]
        if cp:   # (pdn also has their loss, tan δ 0.02: nothing to see here)
            n.append(f"Cplane rail 0 {cp:g}")
        if makers:
            for k in sorted(set(used.values())):
                n += lib[k][1]
        for ref, c, r, l, mount in caps:
            n.append(f"Lm{ref} rail {ref}m {mount:g}")
            if makers:
                n.append(f"X{ref} {ref}m 0 {lib[used[ref]][0]}")
            else:
                n += [f"Lb{ref} {ref}m {ref}l {l:g}", f"Rb{ref} {ref}l {ref}r {r:g}", f"Cb{ref} {ref}r 0 {c:g}"]
        n += [".control", "set wr_singlescale", "ac dec 400 10k 1g", f"wrdata {name}.txt vm(load)", ".endc", ".end"]
        open(os.path.join(a.work, name + ".cir"), "w", encoding="utf-8").write("\n".join(n) + "\n")
        p = subprocess.run([a.ngspice, "-b", name + ".cir"], cwd=a.work, capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=60)
        rows = [x.split() for x in open(os.path.join(a.work, name + ".txt"), encoding="utf-8")]
        if p.returncode not in (0, 1) or not rows:
            sys.exit(p.stdout + p.stderr)
        return [float(x[0]) for x in rows], [float(x[1]) for x in rows]

    def formula(f):
        w = 2 * math.pi * f
        y = complex(w * cp * 0.02, w * cp) + 1 / complex(vr, w * vl)
        for _, c, r, l, mount in caps:
            y += 1 / complex(r, w * (l + mount) - 1 / (w * c))
        return abs(1 / y + 1j * w * ll)

    f, same = spice("same", False)
    _, maker = spice("maker", True)
    est = [formula(x) for x in f]
    worst = max((abs(s / e - 1), x) for s, e, x in zip(same, est, f))
    print(f"{len(caps)} capacitors, models {', '.join(sorted(set(used.values())))}")
    print(f"the same network in ngspice: within {worst[0] * 100:.3f} % of pdn's formula (worst at {worst[1]:.3g} Hz)")
    for name, z in (("pdn", est), (a.maker, maker)):
        print(f"{name}: " + ", ".join(f"{z[i] * 1e3:.0f} mΩ at {f[i] / 1e6:.3g} MHz" for i in range(1, len(z) - 1) if z[i] > z[i - 1] and z[i] >= z[i + 1]))
    for lo, hi in ((1e4, 3e5), (3e5, 1e7), (1e7, 1e9)):
        q = sorted((max(m / e, e / m), x) for m, e, x in zip(maker, est, f) if lo <= x <= hi)
        print(f"{lo / 1e6:g} - {hi / 1e6:g} MHz: apart by {q[len(q) // 2][0]:.2f}x in the middle, {q[-1][0]:.2f}x at most (at {q[-1][1] / 1e6:.3g} MHz)")

    csv = os.path.join(a.work, "z.csv")
    with open(csv, "w", encoding="utf-8") as o:
        o.write(f"Hz,KiCadD pdn (estimated capacitor data),ngspice with {a.maker}'s capacitor models\n")
        o.writelines(f"{x:.7g},{e:.6g},{m:.6g}\n" for x, e, m in zip(f, est, maker))
    exe = os.path.join(a.work, "plot_csv")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O2", "-I" + os.path.join(ROOT, "mcp"), os.path.join(ROOT, "ci", "plot_csv.cpp"),
                    os.path.join(ROOT, "mcp", "plot.cpp"), "-lz", "-o", exe], check=True)
    png = os.path.join(a.work, "pdn.png")
    subprocess.run([exe, csv, png, a.title or f"Impedance of {a.net} at {a.at}", str(a.target), f"Target {a.target * 1e3:g} mΩ"], check=True,
                   env=dict(os.environ, KICADD_PLOT_SCALE="2"))
    print(png)


main()

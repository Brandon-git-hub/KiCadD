"""The PDF tools (pdf_open, pdf_find, pdf_render, pdf_nets) on KiCad's demos, exported to PDF by
kicad-cli here (no PDF is kept in the repository): the netlist pdf_nets reads off the drawing is
scored against the one kicad-cli exports from the schematic. Floors, not exact numbers: the
reading is geometric and each fix moves it a little; a fall below a floor is a regression.

  pin pairs   two numbered pins on one net: precision (a wrong join) and recall (a missed one)
  names       true named nets whose pins land on a net of that name ("~{X}", "X-" and a "-" the
              font maps to nothing read alike: a quirk of KiCad's PDF fonts)

usage: python3 -I pdf_e2e.py --build BUILD --demos DEMOS_DIR --work DIR

BUILD: a build tree, or an installed folder (the Windows zip's bin/). Built with KICADD_NO_PDF:
the test says so and passes nothing else."""
import argparse, collections, itertools, os, re, shutil, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import Mcp, binaries, png_pixels

ap = argparse.ArgumentParser(); ap.add_argument("--build", required=True); ap.add_argument("--demos", required=True)
ap.add_argument("--work", required=True)
a = ap.parse_args()
work = os.path.abspath(a.work)
shutil.rmtree(work, ignore_errors=True); os.makedirs(work)
kicad_cli, kicadd_mcp, env = binaries(os.path.abspath(a.build))
fails = []

# demo, schematic, floors: (pin-pair precision, recall, named nets right)
DEMOS = [
    ("pic_programmer", "pic_programmer.kicad_sch", 0.97, 0.40, 9),
    ("complex_hierarchy", "complex_hierarchy.kicad_sch", 0.85, 0.90, 11),
    ("video", "video.kicad_sch", 0.95, 0.50, 240),
    ("interf_u", "interf_u.kicad_sch", 0.97, 0.35, 90),
]


def check(c, label):
    print(("  ok   " if c else "  FAIL ") + label, flush=True); c or fails.append(label)


def truth_nets(path):
    """name -> {ref.pin} from a kicadsexpr netlist."""
    t = open(path, encoding="utf-8").read()
    out = {}
    for chunk in re.split(r'\(net\s*\(code', t[t.index("(nets"):])[1:]:
        name = re.search(r'\(name "([^"]*)"\)', chunk).group(1)
        pins = set(f"{r}.{p}" for r, p in re.findall(r'\(ref "([^"]+)"\)\s*\(pin "([^"]+)"\)', chunk))
        if pins:
            out[name] = pins
    return out


def read_netlist(text):
    """[(name, {ref.pin})] from pdf_nets show "netlist" ("name<TAB>pins")."""
    return [(n, set(ps.split())) for n, ps in (l.split("\t", 1) for l in text.splitlines() if "\t" in l)]


def map_hidden(T, E):
    """Hidden pin numbers ("R7.~1": the numbers were not drawn) to the truth's, the way that agrees
    most with the numbered pins they share a net with (a 2-pin part's two ends)."""
    truth_net = {p: n for n, ps in T.items() for p in ps}
    by_ref = collections.defaultdict(list)
    for i, (_, ps) in enumerate(E):
        for p in ps:
            if ".~" in p:
                by_ref[p.split(".")[0]].append((p, i))
    ren = {}
    for ref, lst in by_ref.items():
        hid = sorted(set(p for p, _ in lst))
        known = set(p.split(".")[1] for _, ps in E for p in ps if p.startswith(ref + ".") and ".~" not in p)
        cands = sorted(set(p.split(".")[1] for p in truth_net if p.split(".")[0] == ref) - known)
        if not cands or len(hid) > 6:
            continue
        best, bs = None, -1
        for perm in itertools.permutations(cands, min(len(hid), len(cands))):
            m = dict(zip(hid, perm)); sc = 0
            for p, i in lst:
                if p in m:
                    tn = truth_net.get(ref + "." + m[p])
                    sc += sum(1 for q in E[i][1] if ".~" not in q and truth_net.get(q) == tn and q != p)
            if sc > bs:
                bs, best = sc, m
        for h, r in (best or {}).items():
            ren[h] = ref + "." + r
    return [(n, set(ren.get(p, p) for p in ps)) for n, ps in E]


def norm(x):
    return re.sub(r"~\{([^}]*)\}", r"\1", x).replace("{slash}", "/").replace("�", "-").rstrip("-")


def score(T, E):
    def pairs(nets):
        s = set()
        for ps in nets:
            s |= set(itertools.combinations(sorted(p for p in ps if ".~" not in p), 2))
        return s
    seen = set(p for _, ps in E for p in ps if ".~" not in p)
    t = set(x for x in pairs(T.values()) if x[0] in seen and x[1] in seen)
    e = pairs([ps for _, ps in E])
    tp = len(t & e)
    right = 0
    for name, pins in T.items():
        short = name.split("/")[-1]
        if short.startswith(("Net-(", "unconnected-")) or len(pins) < 2:
            continue
        best = max(E, key=lambda x: len(x[1] & pins), default=None)
        if best and best[1] & pins and norm(short) in [norm(n) for n in best[0].split("=")]:
            right += 1
    return tp / max(1, len(e)), tp / max(1, len(t)), right


m = Mcp([kicadd_mcp, "--stdio", "--socket", os.path.join(work, "none.sock")], env)
try:
    tools = [t["name"] for t in m.rpc("tools/list", {}).get("result", {}).get("tools", [])]
    if "pdf_open" not in tools:
        print("kicadd-mcp was built with KICADD_NO_PDF: no PDF tools to test")
        print("\nRESULT: PASS (no PDF tools in this build)")
        sys.exit(0)
    check(all(t in tools for t in ("pdf_open", "pdf_find", "pdf_render", "pdf_nets")), "pdf_open, pdf_find, pdf_render, pdf_nets listed")

    for demo, sch, fp, fr, fn in DEMOS:
        print(f"[{demo}]")
        src = os.path.join(a.demos, demo, sch)
        pdf, net = os.path.join(work, demo + ".pdf"), os.path.join(work, demo + ".net")
        subprocess.run([kicad_cli, "sch", "export", "pdf", "-o", pdf, src], env=env, capture_output=True)
        subprocess.run([kicad_cli, "sch", "export", "netlist", "--format", "kicadsexpr", "-o", net, src], env=env, capture_output=True)
        if not (os.path.isfile(pdf) and os.path.isfile(net)):
            check(False, f"kicad-cli exported {demo} to PDF and netlist")
            continue

        err, t = m.tool("pdf_open", {"path": pdf})
        check(not err and "wire #009600" in t and "pin #840000" in t, "pdf_open: KiCad's wire and pin colours guessed")

        err, t = m.tool("pdf_nets", {"path": pdf, "show": "netlist"})
        if err:
            check(False, "pdf_nets netlist: " + t[:120]); continue
        T = truth_nets(net)
        E = map_hidden(T, read_netlist(t))
        p, r, n = score(T, E)
        print(f"       pin pairs precision {p:.2f} recall {r:.2f}, {n} named nets right")
        check(p >= fp, f"pin-pair precision {p:.2f} >= {fp}")
        check(r >= fr, f"pin-pair recall {r:.2f} >= {fr}")
        check(n >= fn, f"named nets right {n} >= {fn}")

    # pic_programmer: the other tools, and what an agent does with them (find, then look closer)
    print("[pic_programmer: find, render, parts]")
    pdf = os.path.join(work, "pic_programmer.pdf")
    err, t = m.tool("pdf_find", {"path": pdf, "text": "VPP", "exact": True})
    check(not err and re.search(r"VPP\s+p1 \(", t) is not None, "pdf_find VPP: on page 1 with its place")
    err, t = m.tool("pdf_find", {"text": "/^D[0-9]+$/"})
    check(not err and "hit(s)" in t, "pdf_find /regex/")
    err, t, imgs = m.tool_images("pdf_render", {"page": 1, "around": "VPP", "size": [40, 30]})
    w = png_pixels(imgs[0])[0] if imgs else 0
    check(not err and len(imgs) == 1 and 400 < w < 600, f"pdf_render around VPP: one PNG, {w} px wide at 300 dpi")
    err, t, imgs = m.tool_images("pdf_render", {"page": 2})
    check(not err and len(imgs) == 1, "pdf_render a whole page")
    err, t = m.tool("pdf_nets", {"parts": ["U1"]})
    check(not err and re.search(r"^U1 .*\(p\d\): ", t, re.M) is not None, "pdf_nets parts U1: its pins and their nets")
    err, t = m.tool("pdf_nets", {"nets": ["VCC"]})
    check(not err and re.search(r"^VCC \(\d+\): ", t, re.M) is not None, "pdf_nets nets VCC")

    # bad input: an error the agent can act on, and the server goes on
    print("[bad input]")
    bad = os.path.join(work, "bad.pdf"); open(bad, "w").write("not a PDF")
    for args, want in (({"path": bad}, "not a PDF"), ({"path": os.path.join(work, "none.pdf")}, "no such file"),
                       ({"path": pdf, "page": 99}, "page"), ({"text": ""}, "empty"), ({"text": "/[/"}, "regular expression")):
        tool = "pdf_find" if "text" in args else "pdf_render"
        err, t = m.tool(tool, args)
        check(err and want in t, f"{tool} {args}: an error ({t.splitlines()[0][:70] if t else ''})")
    err, t = m.tool("pdf_nets", {"path": pdf, "roles": {"wire": "#123456"}})
    check(not err and "warning: nothing on these pages is drawn in #123456" in t, "a role colour nothing is drawn in: a warning")
    err, t = m.tool("pdf_open", {"path": pdf})
    check(not err, "the server still answers")
finally:
    m.close()

print("\nRESULT:", "PASS" if not fails else f"FAIL ({len(fails)})")
sys.exit(1 if fails else 0)

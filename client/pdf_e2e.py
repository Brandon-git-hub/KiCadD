"""The PDF tools (pdf_open, pdf_find, pdf_render, pdf_nets) on KiCad's demos, exported to PDF by
kicad-cli here (no PDF is kept in the repository): the netlist pdf_nets reads off the drawing is
scored against the one kicad-cli exports from the schematic. Floors, not exact numbers: the
reading is geometric and each fix moves it a little; a fall below a floor is a regression.

  pin pairs   two pins on one net: precision (a wrong join) and recall (a missed one) over every
              pair of the truth, read or not; hidden numbers ("R7.~1") are matched to the truth's
              the way that agrees most with their net. Parts the truth lacks (a DNP part left
              out of the netlist) count neither way
  names       true named nets whose pins land on a net of that name ("~{X}", "X-" and a "-" the
              font maps to nothing read alike: a quirk of KiCad's PDF fonts)
  references  the truth's references read (a part whose reference KiCad hides, a test point's,
              is missed)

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

# demo, schematic, floors: (pin-pair precision, recall, named nets right, share of references read)
DEMOS = [
    ("pic_programmer", "pic_programmer.kicad_sch", 0.97, 0.78, 9, 0.95),
    ("complex_hierarchy", "complex_hierarchy.kicad_sch", 0.85, 0.84, 11, 0.95),
    ("video", "video.kicad_sch", 0.95, 0.82, 240, 0.95),
    ("interf_u", "interf_u.kicad_sch", 0.97, 0.50, 90, 0.95),
    ("cm5_minima", "CM5_MINIMA_3.kicad_sch", 0.94, 0.58, 44, 0.85),
    ("royalblue54L_feather", "RoyalBlue54L-Feather.kicad_sch", 0.95, 0.50, 11, 0.75),
    ("ecc83", "ecc83-pp.kicad_sch", 0.95, 0.85, 0, 0.75),
    ("openair-max", "One-Air-Max.kicad_sch", 0.95, 0.81, 63, 0.93),
    ("multichannel", "multichannel_mixer.kicad_sch", 0.90, 0.71, 3, 0.85),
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
    tref = {p.split(".")[0] for ps in T.values() for p in ps}
    eref = {p.split(".")[0] for _, ps in E for p in ps}
    t = pairs(T.values())
    e = pairs([{p for p in ps if p.split(".")[0] in tref} for _, ps in E])
    tp = len(t & e)
    right = 0
    for name, pins in T.items():
        short = name.split("/")[-1]
        if short.startswith(("Net-(", "unconnected-")) or len(pins) < 2:
            continue
        best = max(E, key=lambda x: len(x[1] & pins), default=None)
        if best and best[1] & pins and norm(short) in [norm(n) for n in best[0].split("=")]:
            right += 1
    return tp / max(1, len(e)), tp / max(1, len(t)), right, len(tref & eref) / max(1, len(tref))


m = Mcp([kicadd_mcp, "--stdio", "--socket", os.path.join(work, "none.sock")], env)
try:
    tools = [t["name"] for t in m.rpc("tools/list", {}).get("result", {}).get("tools", [])]
    if "pdf_open" not in tools:
        print("kicadd-mcp was built with KICADD_NO_PDF: no PDF tools to test")
        print("\nRESULT: PASS (no PDF tools in this build)")
        sys.exit(0)
    check(all(t in tools for t in ("pdf_open", "pdf_find", "pdf_render", "pdf_nets")), "pdf_open, pdf_find, pdf_render, pdf_nets listed")

    for demo, sch, fp, fr, fn, fref in DEMOS:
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
        p, r, n, rf = score(T, E)
        print(f"       pin pairs precision {p:.2f} recall {r:.2f}, {n} named nets right, references {rf:.2f}")
        check(p >= fp, f"pin-pair precision {p:.2f} >= {fp}")
        check(r >= fr, f"pin-pair recall {r:.2f} >= {fr}")
        check(n >= fn, f"named nets right {n} >= {fn}")
        check(rf >= fref, f"references read {rf:.2f} >= {fref}")

    # the cases a tester's sheet showed, in the demos: a dual op-amp's supply pins drawn upright with
    # their numbers turned (multichannel), an upright capacitor straight onto +12V and GND, a row
    # of capacitors each with its reference between two bodies, DNP parts faded (cm5_minima)
    print("[multichannel, cm5_minima: op-amp supply pins, capacitors, DNP]")
    err, t = m.tool("pdf_nets", {"path": os.path.join(work, "multichannel.pdf"), "parts": ["IC2", "C12"]})
    check(not err and re.search(r"^IC2 .*\b8=\+12V\b.*\b4=GND\b", t, re.M) is not None, "IC2: turned pin numbers 8 and 4 read, on +12V and GND")
    check(not err and re.search(r"^C12 .*\b1=GND 2=\+12V\b", t, re.M) is not None, "C12: on GND and +12V (the +12V word is no value of it)")
    err, t = m.tool("pdf_nets", {"path": os.path.join(work, "cm5_minima.pdf"), "parts": ["C709", "C710", "C711"]})
    check(not err and all(re.search(rf"^{r} .*GND", t, re.M) for r in ("C709", "C710", "C711")), "C709, C710, C711: each reference on its own capacitor")
    check(not err and re.search(r"\(\d+ DNP: faded\)", t) is not None, "DNP parts counted")
    err, t = m.tool("pdf_nets", {"path": os.path.join(work, "cm5_minima.pdf"), "show": "issues"})
    wends = re.search(r"(\d+) wire end\(s\) on nothing", t)
    check(not err and wends is not None and int(wends.group(1)) <= 10, f"wire ends on labels, buses and no-connects not listed ({wends.group(1) if wends else '?'})")
    check(not err and "pin(s) alone on a wire" in t, "pins alone on a wire counted")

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
    # (beta.23) around a text with no page: the page it is on, not page 1 only
    err, t = m.tool("pdf_find", {"text": "/^[A-Z]+[0-9]+$/", "limit": 400})
    where = {}
    for word, pg in re.findall(r"^\s*(\S+)\s+p(\d+) \(", t, re.M):
        where.setdefault(word, set()).add(int(pg))
    only2 = sorted(w for w, p in where.items() if p == {2})
    if only2:
        err, t, imgs = m.tool_images("pdf_render", {"around": only2[0]})
        check(not err and len(imgs) == 1 and "is not on page" not in t, f"pdf_render around {only2[0]} (page 2 only), no page given: found")
        err, t, imgs = m.tool_images("pdf_render", {"around": only2[0], "page": 1})
        check(err and "not on page 1" in t, "with page 1 given: not there, said")
    else:
        check(False, "a reference only on page 2 of pic_programmer")
    err, t, imgs = m.tool_images("pdf_render", {"around": "ZZQQ_NOWHERE"})
    check(err and "on none of the" in t, "around a text on no page: said (" + t.strip()[:60] + ")")
    # (beta.23) a PCRE-style (?i) is taken off, not refused; other inline flags: ECMAScript said
    err, t = m.tool("pdf_find", {"text": "/(?i)^vpp$/"})
    check(not err and "hit(s)" in t, "pdf_find /(?i)^vpp$/: works (" + t.splitlines()[0][:50] + ")")
    err, t = m.tool("pdf_find", {"text": "/(?s)VPP/"})
    check(err and "ECMAScript" in t, "pdf_find /(?s).../: refused, ECMAScript said")
    err, t = m.tool("pdf_nets", {"parts": ["U1"]})
    check(not err and re.search(r"^U1 .*\(p\d\): ", t, re.M) is not None, "pdf_nets parts U1: its pins and their nets")
    err, t = m.tool("pdf_nets", {"nets": ["VCC"]})
    check(not err and re.search(r"^VCC \(\d+\): ", t, re.M) is not None, "pdf_nets nets VCC")

    # bad input: an error the agent can act on, and the server goes on
    print("[bad input]")
    bad = os.path.join(work, "bad.pdf"); open(bad, "w", encoding="utf-8").write("not a PDF")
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

"""lcsc_search end to end (headless): the parts index is downloaded (from a local HTTP server
here, KICADD_PARTS_URL), unpacked into the user cache, searched by value / package / tolerance /
dielectric / voltage / keyword, the first hits checked live (EasyEDA, needs the network). With
an index that has part parameters (ci/part_params.py): each MOSFET / LDO hit lists them, `where`
filters on them (every hit within), a bad name lists the parameters, a bad condition is
refused; with an older index `where` is refused with update=true advice. Then the same search on a server with only a schematic open,
and on one with nothing open.

usage: python3 -I search_e2e.py --build BUILD --demos DEMOS_DIR --work DIR --index PARTS_DB_GZ [--no-live]

PARTS_DB_GZ: ci/build_parts_index.py's parts.db.gz. """
import argparse, functools, gzip, http.server, os, re, shutil, sqlite3, sys, threading
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m5_e2e import Mcp, Server
ap = argparse.ArgumentParser(); ap.add_argument("--build", required=True); ap.add_argument("--demos", required=True)
ap.add_argument("--work", required=True); ap.add_argument("--index", required=True); ap.add_argument("--no-live", action="store_true")
a = ap.parse_args()
build, work = os.path.abspath(a.build), os.path.abspath(a.work)
shutil.rmtree(work, ignore_errors=True)
os.makedirs(os.path.join(work, "www"))
shutil.copy(a.index, os.path.join(work, "www", "parts.db.gz"))
shutil.copytree(os.path.join(a.demos, "pic_programmer"), os.path.join(work, "p"))

handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=os.path.join(work, "www"))
handler.log_message = lambda *x: None
httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
threading.Thread(target=httpd.serve_forever, daemon=True).start()
url = f"http://127.0.0.1:{httpd.server_address[1]}/parts.db.gz"

sock = os.path.join(work, "s.sock")
env = dict(os.environ, KICAD_RUN_FROM_BUILD_DIR="1", KICADD_PARTS_URL=url, XDG_CACHE_HOME=os.path.join(work, "cache"))
env.pop("KICADD_PARTS_DB", None)
srv = Server(build, sock, os.path.join(work, "p", "pic_programmer.kicad_pcb"), env, os.path.join(work, "server.log"))
assert srv.start()
fails = []


def check(c, label):
    print(("  ok   " if c else "  FAIL ") + label); c or fails.append(label)


def hits(t):
    return re.findall(r"^(C\d+) (BASIC|preferred|extended) ", t, re.M)


try:
    m = Mcp([os.path.join(build, "kicadd-mcp"), "--socket", sock, "--stdio"], env)
    print("[first search downloads the index]")
    err, t = m.tool("lcsc_search", {"value": "10k", "package": "0603", "tolerance": 1, "live": 0})
    print("      ", " | ".join(t.splitlines()[:3])[:200])
    check(not err and "parts index downloaded" in t, "downloaded from KICADD_PARTS_URL")
    check(any(f == "parts.db" for _, _, fs in os.walk(os.path.join(work, "cache")) for f in fs), "unpacked into the user cache")
    h = hits(t)
    check(h and h[0] == ("C25804", "BASIC"), f"10k 0603 1%: the basic C25804 first {h[:2]}")

    print("[parameters]")
    err, t = m.tool("lcsc_search", {"value": "100nF", "package": "0402", "dielectric": "X5R", "voltage_min": 16, "live": 0})
    h = hits(t)
    descr = re.findall(r"^    (\d+nF .*)$", t, re.M)
    check(not err and h and all("X5R" in d and "0402" in d for d in descr), f"100nF 0402 X5R >=16V: {len(h)} shown, all X5R 0402")
    check("parts index downloaded" not in t, "the second search uses the cached index")
    err, t = m.tool("lcsc_search", {"category": "capacitor", "value": "100n", "package": "0402", "basic_only": True, "live": 0})
    h = hits(t)
    check(not err and h and all(k == "BASIC" for _, k in h), f"basic_only: {h[:3]}")
    err, t = m.tool("lcsc_search", {"keyword": "AMS1117 qqzzxx", "live": 0})
    check(not err and '"qqzzxx" 0' in t and 'relaxed: dropped "qqzzxx", this is "AMS1117"' in t and hits(t),
          "keyword with a word nothing has: said, searched without it")
    err, t = m.tool("lcsc_search", {"keyword": "AMS1117 3.3", "live": 0})
    check(not err and "AMS1117" in t and hits(t), "keyword AMS1117 3.3: " + (t.splitlines()[1][:80] if len(t.splitlines()) > 1 else t))
    err, t = m.tool("lcsc_search", {"keyword": "C25804 C1525", "live": 0})
    h = dict(hits(t))
    check(not err and h.get("C25804") == "BASIC" and "C1525" in h and len(h) == 2,
          f"keyword of part numbers: both looked up, with their class {h}")
    def total(args):
        e, x = m.tool("lcsc_search", dict(args, live=0))
        g = re.match(r"(\d+) match", x)
        return int(g.group(1)) if g and not e else -1
    n16p, n16pin = total({"keyword": "TYPE-C 16P"}), total({"keyword": "TYPE-C 16PIN"})
    check(n16p > 0 and n16pin >= n16p, f"'16PIN' finds the catalogue's '16P' too: {n16pin} vs {n16p}")
    check(total({"keyword": "TYPE C 16P"}) > 0 and total({"keyword": "TYPEC 16P"}) >= 0,
          "Type-C written with a space finds parts too")
    err, t = m.tool("lcsc_search", {"value": "4k7", "package": "0402", "live": 0})
    check(not err and "4.7kΩ" in t, "4k7 means 4.7 kΩ")
    err, t = m.tool("lcsc_search", {"value": "banana", "live": 0})
    check(err and "not understood" in t, "a bad value is refused")
    # a frequency, a current: no column of their own, matched as the catalogue writes them
    err, t = m.tool("lcsc_search", {"category": "crystal", "value": "12MHz", "live": 0, "limit": 3})
    check(not err and hits(t) and "12MHz" in t, "crystal 12MHz: " + (t.splitlines()[1][:80] if len(t.splitlines()) > 1 else t))
    err, t = m.tool("lcsc_search", {"category": "crystal", "value": "32.768kHz", "live": 0, "limit": 3})
    check(not err and hits(t) and "32.768kHz" in t, "crystal 32.768kHz")
    err, t = m.tool("lcsc_search", {"category": "fuse", "value": "500mA", "live": 0, "limit": 3})
    check(not err and hits(t), "fuse 500mA: " + t.splitlines()[0][:80])
    err, t = m.tool("lcsc_search", {"category": "inductor", "value": "2A", "live": 0, "limit": 3})
    check(not err and hits(t) and re.search(r"\b2(\.0)?A\b", t), "inductor 2A (an inductor, rated 2 A)")
    # a package name with more words after it: LQFP-48(7x7), SSOP-28-150mil
    err, t = m.tool("lcsc_search", {"keyword": "STM32", "package": "LQFP-48", "live": 0, "limit": 2})
    check(not err and "LQFP-48(7x7)" in t, "package LQFP-48 finds LQFP-48(7x7)")

    # (beta.26) a quarter of the parts have no category in the data: a category matches the class
    # their description ends in, and only that (a gate driver's text says MOSFET too)
    print("[category: parts with none in the data]")
    with gzip.open(a.index) as src, open(os.path.join(work, "parts.db"), "wb") as dst:
        shutil.copyfileobj(src, dst)
    db = sqlite3.connect(os.path.join(work, "parts.db"))
    cls = lambda w: db.execute("SELECT count(*) FROM parts WHERE stock > 0 AND (lower(category) LIKE ? OR lower(subcategory) LIKE ?)",
                               (f"%{w}%", f"%{w}%")).fetchone()[0]
    for word, ends in (("mosfet", ("MOSFETs", "(MOSFET)")), ("bipolar", ("Bipolar (BJT)",))):
        free = sum(db.execute("SELECT count(*) FROM parts WHERE stock > 0 AND subcategory = '' AND (description LIKE ? OR description LIKE ?)",
                              ("% " + e, "% " + e + " ROHS")).fetchone()[0] for e in ends)
        g = total({"category": word})
        check(free > 0 and g == cls(word) + free, f"{word}: {g} = {cls(word)} with a category + {free} by the end of their description")
    one = db.execute("SELECT lcsc, mfr FROM parts WHERE stock > 0 AND subcategory = '' AND description LIKE '% MOSFETs ROHS' AND length(mfr) > 6 "
                     "ORDER BY stock DESC LIMIT 1").fetchone()
    err, t = m.tool("lcsc_search", {"category": "MOSFET", "keyword": one[1], "live": 0})
    check(not err and f"C{one[0]}" in dict(hits(t)), f"C{one[0]} {one[1]}, no category in the data: found as a MOSFET")
    drv = db.execute("SELECT lcsc, mfr FROM parts WHERE stock > 0 AND subcategory = '' AND description LIKE '%MOSFET%' AND description LIKE '% Gate Drivers ROHS' "
                     "ORDER BY stock DESC LIMIT 1").fetchone()
    err, t = m.tool("lcsc_search", {"category": "MOSFET", "keyword": drv[1], "live": 0})
    check(f"C{drv[0]}" not in dict(hits(t)), f"C{drv[0]} {drv[1]}, a gate driver whose text says MOSFET: not a MOSFET")
    err, t = m.tool("lcsc_search", {"category": "Gate Driver", "keyword": drv[1], "live": 0})
    check(f"C{drv[0]}" in dict(hits(t)), "found as a gate driver")
    err, t = m.tool("lcsc_search", {"like": f"C{one[0]}", "live": 0})
    check(not err and '(by its description)' in t.splitlines()[0], "like one of them: its class by the description: " + t.splitlines()[0][:120])

    print("[part parameters: where]")
    q = {"category": "MOSFET", "where": {"rds_on": "<=20m", "vds": ">=30", "vgs_th": "1..2.5"}, "limit": 10, "live": 0}
    err, t = m.tool("lcsc_search", q)
    if err and "predates them" in t:
        check("update=true" in t, "an index without parameters: where refused, update=true advised")
    else:
        rows = re.findall(r"^    (Vds .*)$", t, re.M)
        print("      ", rows[0][:160] if rows else t[:300])
        SI = {"": 1, "m": 1e-3, "µ": 1e-6, "k": 1e3}

        def val(row, label, unit):
            g = re.search(re.escape(label) + r" ([\d.e+-]+) (m|µ|k|)" + unit, row)
            return float(g.group(1)) * SI[g.group(2)] if g else None
        ok = rows and len(rows) == len(hits(t)) and all(
            val(r, "Rds(on)", "Ω") <= 0.02 and val(r, "Vds", "V") >= 30 and 1 <= val(r, "Vgs(th)", "V") <= 2.5 for r in rows)
        check(not err and ok, f"MOSFETs Rds(on) <= 20 mΩ, Vds >= 30 V, Vgs(th) 1..2.5 V: {len(rows)} hits, every one within")
        check(rows and re.search(r"Rds\(on\) [\d.]+ mΩ @[\d.]+V", rows[0]), "Rds(on) with its test condition (@Vgs)")
        n = int(re.match(r"(\d+) match", t).group(1)) if re.match(r"(\d+) match", t) else 0
        _, t2 = m.tool("lcsc_search", dict(q, where={"rds_on": "<=20m", "vds": ">=30"}))
        n2 = int(re.match(r"(\d+) match", t2).group(1)) if re.match(r"(\d+) match", t2) else 0
        check(0 < n < n2, f"each condition narrows: {n2} -> {n}")
        check(re.search(r"\n  where: \d+ more of this category have no parameters in the index", t2) is not None,
              "where: the parts without parameters are counted")
        err, t = m.tool("lcsc_search", {"category": "LDO", "where": {"vout": "3.3", "dropout": "<=300mV", "iout": ">=500m"}, "live": 0})
        rows = re.findall(r"^    (Vin max .*)$", t, re.M)
        check(not err and rows and all("Vout 3.3 V" in r for r in rows), f"LDOs Vout 3.3 V (= within 0.1%), dropout <= 300 mV: {len(rows)}")
        # (beta.26) a few rejections are negative in the data: compared by their size
        n_neg = db.execute("SELECT count(*) FROM params q JOIN parts p ON p.lcsc = q.lcsc WHERE q.name = 'psrr' AND q.value <= -60 AND p.stock > 0").fetchone()[0]
        n_all = db.execute("SELECT count(*) FROM params q JOIN parts p ON p.lcsc = q.lcsc WHERE q.name = 'psrr' AND abs(q.value) >= 60 AND p.stock > 0").fetchone()[0]
        g = total({"where": {"psrr": ">=60"}})
        check(n_neg > 0 and g == n_all, f"psrr >= 60: {g} parts, the {n_neg} written as a negative number too")
        err, t = m.tool("lcsc_search", {"where": {"psrr": "<=-60"}, "live": 0})
        check(err and "compared by its size" in t, "a negative psrr condition: refused, with why")
        err, t = m.tool("lcsc_search", {"category": "MOSFET", "where": {"rdson": "<1"}, "live": 0})
        check(err and "no parameter rdson" in t and "mosfet: vds (V), id (A), rds_on (Ω)" in t, "a bad name lists the parameters")
        err, t = m.tool("lcsc_search", {"category": "MOSFET", "where": {"vds": "<=lots"}, "live": 0})
        check(err and "is not a number" in t, "a bad condition is refused")
        err, t = m.tool("lcsc_search", {"value": "10k", "package": "0603", "limit": 1, "live": 0})
        check(not err and not re.search(r"^    Vds", t, re.M), "a resistor has no parameter line")
        err, t = m.tool("lcsc_search", {"category": "inductor", "where": {"i_sat": ">=1"}, "basic_only": True, "live": -1})
        check(not err and "few basic parts have these parameters in the data (inductor Isat: none" in t,
              "Isat with basic_only: nothing, and why (no basic inductor has Isat in the data)")

        print("[like: an IC's key parameters]")
        # beta.18 report 3: like OPA2333 (dual, 1.8-5.5 V, rail to rail in and out) listed OPA189
        # (4.5 V min, not rail-to-rail in) and OP07 (no supply data) among the first
        err, t = m.tool("lcsc_search", {"like": "C38732", "live": 0, "limit": 50})
        first = t.splitlines()[0] if t else ""
        rows = re.findall(r"^(C\d+) (?:BASIC|preferred|extended) .*$", t, re.M)
        lines = {r: next(ln for ln in t.splitlines() if ln.startswith(r + " ")) for r in rows}
        check(not err and "supply min <= 1.8 V" in first and "supply max >= 5.5 V" in first and "rail-to-rail in" in first
              and "channels dual by the descriptions" in first, "the conditions taken said: " + first[:200])
        # beta.19 report: OPA333 (single, another pinout) listed like the dual OPA2333; the count is
        # a bare number in jlcparts' description ("17uA 2 350kHz")
        chan = [r for r in rows if "[channels: single vs dual" in lines[r]]
        check(chan and all(rows.index(r) > rows.index(k) for r in chan for k in rows if k not in chan),
              f"the single-channel parts marked, after the others: {len(chan)} of {len(rows)}: " + (lines[chan[0]][:120] if chan else ""))
        check("C781811" not in rows, "OPA189 (supply min 4.5 V, not rail-to-rail in) left out")
        marked = [r for r in rows if "[no data:" in lines[r]]
        check(all(rows.index(r) > rows.index(k) for r in marked for k in rows if k not in marked and k not in chan),
              f"the parts without the data after the others: {len(rows) - len(marked)} known, {len(marked)} marked")
        check("C18212281" not in rows or "[no data: " in lines["C18212281"] and "supply_min" in lines["C18212281"],
              "OP07 (no supply data), if listed, marked: " + lines.get("C18212281", "(not in the first 50)")[:120])
        err, t = m.tool("lcsc_search", {"like": "C38732", "where": {"supply_max": ">=30"}, "live": 0})
        check(not err and "supply max >=" not in t.splitlines()[0] and not re.search(r"^C38732 ", t, re.M),
              "the agent's own where for a key wins: " + t.splitlines()[0][:120])

    if not a.no_live:
        print("[live check]")
        err, t = m.tool("lcsc_search", {"value": "10k", "package": "0603", "tolerance": 1, "limit": 2, "live": 1})
        print("      ", " | ".join(t.splitlines()[1:4])[:200])
        check(not err and re.search(r"now: LCSC stock \d+", t), "the first hit checked live")
    m.close()
    srv.stop()

    # the search is the server's own (KICADD_LCSC_RELAY): no board needed
    for what, doc in (("schematic only", os.path.join(work, "p", "pic_programmer.kicad_sch")), ("nothing open", None)):
        print(f"[{what}]")
        srv = Server(build, sock, doc or "", env, os.path.join(work, "server.log"))
        if doc is None:
            srv.cmd = srv.cmd[:-1]
        check(srv.start(), f"server with {what}")
        m = Mcp([os.path.join(build, "kicadd-mcp"), "--socket", sock, "--stdio"], env)
        err, t = m.tool("lcsc_search", {"value": "10k", "package": "0603", "tolerance": 1, "live": 0})
        h = hits(t)
        check(not err and h and h[0] == ("C25804", "BASIC"), f"lcsc_search with {what}: {h[:1] or t[:120]}")
        m.close()
        srv.stop()
finally:
    srv.stop()
    httpd.shutdown()
print("\nRESULT:", "PASS" if not fails else f"FAIL ({len(fails)})")
sys.exit(1 if fails else 0)

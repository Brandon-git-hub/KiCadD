"""easyeda.com's rate limit (beta.30, headless; a local server stands in for it, nothing leaves this computer).

usage: python3 -I limit_e2e.py --build BUILD --kicad KICAD_SRC --cache LCSC_CACHE --work DIR

The stand-in answers 3 part requests (from the cached answers), then refuses with 403 until told
otherwise. Checked:
  a refusal is said with the time to ask again, and no request goes out meanwhile
  chip resistor / capacitor / LED: symbol and footprint drawn here from the parts index (value,
    maker, part and LCSC numbers, polarity: pin 1 = K on pad 1), said so, credited to nobody else;
    the two-colour LED and the IC are not
  after the wait it is asked again; the project keeps the symbol drawn here, refresh=true replaces it
  lcsc_search's own lookup takes today's answer from the cache, and stops at 6 requests
"""

import argparse
import http.server
import os
import re
import shutil
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bjt_e2e  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check, make_project  # noqa: E402

RETRY = 6
CHIP, MLCC, LED = "Chip Resistor - Surface Mount", "Multilayer Ceramic Capacitors MLCC - SMD/SMT", "LED Indication - Discrete"
ROWS = [
    (25804, CHIP, "0603WAF1002T5E", "0603", "UNI-ROYAL", 1e4, "Ω", "100mW 10kΩ 75V Thick Film Resistor ±1% ±100ppm/℃ 0603 " + CHIP),
    (14663, MLCC, "CC0603KRX7R9BB104", "0603", "YAGEO", 1e-7, "F", "100nF 50V X7R ±10% 0603 " + MLCC),
    (15850, MLCC, "CL21A106KAYNNNE", "0805", "Samsung", 1e-5, "F", "X5R 0805 " + MLCC),     # value only as a number
    (2286, LED, "KT-0603R", "0603", "KENTO", None, None, "1.8V~2.4V 20mA Discrete Diode Red Water Clear 0603 " + LED),
    (900010, LED, "TWO-0603", "0603", "KENTO", None, None, "Discrete Diode Red Green Water Clear 0603 " + LED),
    (80670, "Voltage Regulators - Linear, Low Drop Out (LDO) Regulators", "LP5907MFX-3.3/NOPB", "SOT-23-5", "TI", None, None, "3.3V 250mA SOT-23-5"),
    (900011, "Microcontrollers", "MCU9", "LQFP-48", "TEST", None, None, "MCU LQFP-48 Microcontrollers"),
]


class Easy(http.server.BaseHTTPRequestHandler):
    cache, left, asked = "", 3, []

    def do_GET(self):
        n = self.path.split("/")[3]
        Easy.asked.append(n)
        f = os.path.join(Easy.cache, n + ".json")
        ok = Easy.left > 0 and os.path.exists(f)
        Easy.left -= 1
        body = open(f, "rb").read() if ok else b"refused"
        body = body.replace(b"Linear Voltage Regulators (LDO)", b"Pre-ordered Chips")     # as some come: no class
        self.send_response(200 if ok else 403)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


def make_index(path):
    import sqlite3
    bjt_e2e.make_index(path)
    db = sqlite3.connect(path)
    for n, sub, mfr, pkg, maker, value, unit, desc in ROWS:
        db.execute("INSERT OR REPLACE INTO parts(lcsc, category, subcategory, mfr, package, manufacturer, basic, preferred, stock, value, unit, description) "
                   "VALUES(?,'',?,?,?,?,1,0,1000,?,?,?)", (n, sub, mfr, pkg, maker, value, unit, desc))
    db.execute("INSERT INTO fts(fts) VALUES('rebuild')")
    db.commit()
    db.close()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--build", required=True)
    p.add_argument("--kicad", required=True)
    p.add_argument("--cache", required=True)
    p.add_argument("--work", required=True)
    a = p.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    index = os.path.join(work, "parts.db")
    make_index(index)
    Easy.cache = os.path.abspath(a.cache)
    web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Easy)
    threading.Thread(target=web.serve_forever, daemon=True).start()

    env = dict(binaries(os.path.abspath(a.build))[2], KICADD_PARTS_DB=index, KICADD_LCSC_CACHE=os.path.join(work, "cache"),
               KICADD_LCSC_RETRY_S=str(RETRY), KICADD_LCSC_API="http://127.0.0.1:%d/api/products/%%s/components" % web.server_port)
    env.pop("KICADD_LCSC_OFFLINE", None)
    proj = make_project(a.kicad, work)
    sock = os.path.join(work, "s.sock")
    server = Server(a.build, sock, os.path.join(proj, "blank.kicad_pcb"), env, os.path.join(work, "server.log"))
    check(server.start(), "api-server up")
    mcp = Mcp([server.mcp, "--socket", sock, "--stdio"], env)
    try:
        print("[until the refusal]")
        for i, n in enumerate(("C23186", "C1525", "C25744")):
            err, t = mcp.tool("sch_add_part", {"lcsc": n, "x": 50 + 20 * i, "y": 50, "ref": "?"})
            check(not err and "drawn here" not in t, n + " fetched: " + t.splitlines()[0][:90])

        t0 = time.time()
        err, t = mcp.tool("lcsc_fetch", {"lcsc": "C900011", "model": False})
        check(err and re.search(r"asked again from \d\d:\d\d:\d\d, in %d s" % RETRY, t) and "chip resistors" in t,
              "the IC: refused, when to ask again: " + t[:200])
        n, t0 = len(Easy.asked), time.time()     # (refused from now on, for RETRY s)

        print("[drawn here]")
        for i, (ref, lcsc, value, fp, maker, mfr) in enumerate((("R", "C25804", "10k", "R_0603", "UNI-ROYAL", "0603WAF1002T5E"),
                                                 ("C", "C14663", "100nF", "C_0603", "YAGEO", "CC0603KRX7R9BB104"),
                                                 ("C", "C15850", "10uF", "C_0805", "Samsung", "CL21A106KAYNNNE"),
                                                 ("LED", "C2286", "KT-0603R", "LED_0603", "KENTO", "KT-0603R"))):
            err, t = mcp.tool("sch_add_part", {"lcsc": lcsc, "x": 50 + 25 * i, "y": 80, "ref": ref + "50" + lcsc[-1]})
            check(not err and "drawn here" in t, "%s drawn here: %s" % (lcsc, t[:160].replace("\n", " | ")))
            err, t = mcp.tool("sch_part", {"ref": ref + "50" + lcsc[-1]})
            check(not err and all(w in t for w in (value, "LCSC:" + fp, maker, mfr, lcsc)), "  its fields: " + t.replace("\n", " | ")[:330])
            if ref == "LED":
                check(re.search(r"\b1\b[^\n]*\bK\b", t) and re.search(r"\b2\b[^\n]*\bA\b", t), "  pin 1 is K, 2 is A")
        err, t = mcp.tool("lcsc_fetch", {"lcsc": "C25804"})
        check(not err and "drawn here" in t and "not EasyEDA's" in t and "official library" not in t.lower(), "said and credited so: " + t[-300:])
        for bad in ("C900010", "C900011"):
            err, t = mcp.tool("lcsc_fetch", {"lcsc": bad})
            check(err and "asked again" in t, bad + " is not drawn")
        check(len(Easy.asked) == n and time.time() - t0 < RETRY, "no request while refused (%s), %.1f s" % (Easy.asked[n:], time.time() - t0))
        lib = open(os.path.join(proj, "lcsc.pretty", "LED_0603.kicad_mod"), encoding="utf-8").read()
        x = {k: float(v) for k, v in re.findall(r'\(pad "([12])" smd roundrect\s*\(at (-?[\d.]+)', lib)}
        check(x.get("1", 0) < 0 < x.get("2", 0), "the LED's pad 1 (K) on the left, as EasyEDA's lie: %s" % x)

        err, t = mcp.tool("run_erc")
        check(not err and "lib_symbol" not in t, "no lib_symbol warning: " + t.splitlines()[0][:100])
        for args in ({"live": 1}, {}):
            err, t = mcp.tool("lcsc_search", dict({"keyword": "CC0603KRX7R9BB104"}, **args))
            check(not err and "C14663" in t and len(Easy.asked) == n, "a search meanwhile answers, asks nothing %s: %s" % (args, t[-160:].replace("\n", " | ")))
        svg = mcp.tool("sch_render", {"path": os.path.join(work, "sch.png")})
        check(not svg[0], "rendered")

        print("[after the wait]")
        time.sleep(max(0, RETRY + 0.5 - (time.time() - t0)))
        Easy.left = 100
        err, t = mcp.tool("sch_add_part", {"lcsc": "C25804", "x": 120, "y": 100, "ref": "R60"})
        check(not err and len(Easy.asked) == n + 1 and "KiCadD drew" in t, "asked again, the project's symbol kept: " + t.replace("\n", " ")[:300])
        t = mcp.tool("sch_part", {"ref": "R60"})[1]
        check("LCSC:R_0603" in t, "the same footprint as the first one")
        err, t = mcp.tool("lcsc_fetch", {"lcsc": "C25804", "refresh": True})
        check(not err and "footprint R0603" in t and "drawn here" not in t, "refresh takes EasyEDA's: " + t.splitlines()[0])

        err, t = mcp.tool("lcsc_fetch", {"lcsc": "C80670", "model": False})
        check(not err and "1 power_out" in t, "a regulator EasyEDA gives no class: OUT is power_out by the index's: "
              + next((ln for ln in t.splitlines() if "pin types" in ln), t)[:160])

        print("[the search's own lookup]")
        n = len(Easy.asked)
        t = mcp.tool("lcsc_search", {"keyword": "0603WAF1002T5E"})[1]
        check("C25804" in t and len(Easy.asked) == n, "today's cached answer is used: %s" % Easy.asked[n:])
        mcp.tool("lcsc_fetch", {"lcsc": "C25804", "refresh": True})      # the 6th or later within 3 minutes
        n = len(Easy.asked)
        t = mcp.tool("lcsc_search", {"keyword": "CC0603KRX7R9BB104"})[1]
        check("C14663" in t and len(Easy.asked) == n and "not looked up today" in t, "after %d requests none of its own: %s" % (n, t[-260:]))
        t = mcp.tool("lcsc_search", {"keyword": "CC0603KRX7R9BB104", "live": 1})[1]
        check(len(Easy.asked) == n + 1, "live=1 asks all the same")
    finally:
        mcp.close()
        server.stop()
        web.shutdown()
    print("RESULT:", "PASS" if not FAILS else "FAIL (%d)" % len(FAILS))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

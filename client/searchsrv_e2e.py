"""lcsc_search with no KiCad open (beta.26): kicadd-mcp starts a headless server for it, and ends it.

usage: python3 -I searchsrv_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

Needs no parts index: a small one is made (bjt_e2e's). Checked:
  alone      a search with nobody on the socket works; a second one uses the same process; other
             tools still say that no KiCad is open
  kicad      launch_kicad works next to it, the next search goes to that KiCad and the search
             server is gone; after close_kicad a search starts one again
  ends       with kicadd-mcp closed, and killed: no process, no folder left
  two        two kicadd-mcp at once: a server each; two searches at once in one: one server
  idle       stopped after the idle time (KICADD_SEARCH_IDLE_S), the next search starts another
  others     folders of that name: one whose process is gone goes, one of a living process or with
             something listening in it stays
  http       without --allow-launch: not started, said why
  download   two at once without an index: both get it, no part file left (Linux: the cache moves)
"""

import argparse
import functools
import gzip
import http.server
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bjt_e2e import make_index  # noqa: E402
from launch_e2e import free_port, gone, http_tool  # noqa: E402
from m5_e2e import FAILS, Mcp, binaries, check  # noqa: E402

NT = os.name == "nt"


def children(pid):
    """the kicad-cli processes pid has started"""
    if NT:
        out = subprocess.run(["powershell", "-NoProfile", "-Command",
                              f"Get-CimInstance Win32_Process -Filter 'ParentProcessId={pid}' | ForEach-Object {{ \"$($_.ProcessId) $($_.Name)\" }}"],
                             capture_output=True, text=True, encoding="utf-8", errors="replace").stdout
        return [int(ln.split()[0]) for ln in out.splitlines() if "kicad-cli" in ln]
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,stat=,comm="], capture_output=True, text=True, encoding="utf-8", errors="replace").stdout
    return [int(f[0]) for f in (ln.split(None, 3) for ln in out.splitlines()) if len(f) == 4 and int(f[1]) == pid and "kicad" in f[3] and not f[2].startswith("Z")]


def until(cond, seconds=8.0):
    t0 = time.time()
    while time.time() - t0 < seconds:
        if cond():
            return True
        time.sleep(0.1)
    return cond()


def folder(pid):
    """where the search server of kicadd-mcp pid has its socket"""
    t = tempfile.gettempdir()
    if not NT and len(t) > 60:
        t = "/tmp"
    return os.path.join(t, f"kicadd-search-{pid}")


def dead_pid():
    n = 98000 if NT else 32000     # (not in use, and in range for a pid)
    while not gone(n):
        n -= 4
    return n


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    pic = os.path.join(work, "pic")
    shutil.copytree(os.path.join(a.kicad, "demos", "pic_programmer"), pic)
    index = os.path.join(work, "parts.db")
    make_index(index)
    _, exe, env = binaries(os.path.abspath(a.build))
    env = dict(env, KICADD_LCSC_OFFLINE="1", KICADD_PARTS_DB=index)
    q = {"keyword": "MMBT3904", "live": 0}
    found = lambda r: not r[0] and "C20526 " in r[1]  # noqa: E731
    mcps = []

    def start(sock="s.sock", **more):
        m = Mcp([exe, "--socket", os.path.join(work, sock), "--stdio", "--timeout-ms", "60000"], dict(env, **more))
        mcps.append(m)
        return m

    try:
        print("[alone]")
        m = start()
        pid = m.p.pid
        check(not children(pid) and not os.path.exists(folder(pid)), "nothing started before a search")
        t0 = time.time()
        r = m.tool("lcsc_search", q)
        t1 = time.time() - t0
        kid = children(pid)
        check(found(r) and len(kid) == 1, f"found, through a server of its own (pid {kid}), {t1:.2f} s" + ("" if found(r) else ": " + r[1][:300]))
        check(os.path.isdir(folder(pid)), "its socket in a folder of its own: " + folder(pid))
        if not NT:
            check(os.stat(folder(pid)).st_mode & 0o077 == 0, "nobody else can enter it")
        t0 = time.time()
        r = m.tool("lcsc_search", q)
        check(found(r) and children(pid) == kid, f"a second search uses it: {time.time() - t0:.2f} s")
        check(found(m.tool("lcsc_search", {"like": "C20526", "live": 0})), "like (several requests) too")
        err, t = m.tool("board_summary")
        check(err and "launch_kicad starts one" in t, "the other tools still say that no KiCad is open")

        print("[a KiCad comes up]")
        err, t = m.tool("launch_kicad", {"path": pic})
        check(not err and "started the server" in t, "launch_kicad next to it: " + t.splitlines()[0][:90])
        real = int(re.search(r"pid (\d+)", t).group(1))
        check(until(lambda: gone(kid[0])), "the search server is gone (not two that count EasyEDA requests)")
        check(found(m.tool("lcsc_search", q)) and children(pid) == [real], "the search goes to that KiCad")
        check(not os.path.exists(folder(pid)), "its folder is gone")
        err, t = m.tool("close_kicad", {"discard": True})
        check(not err, "close_kicad")
        r = m.tool("lcsc_search", q)
        kid = children(pid)
        check(found(r) and len(kid) == 1, "after it, a search starts one again")

        print("[kicadd-mcp ends]")
        m.close()
        # (by kicadd-mcp itself before it returns, not by the server noticing later)
        check(gone(kid[0]) and not os.path.exists(folder(pid)), "closed: no process, no folder")
        for how in ("killed",) if NT else ("killed", "terminated"):
            m = start()
            pid = m.p.pid
            check(found(m.tool("lcsc_search", q)), "started")
            kid = children(pid)
            m.p.kill() if how == "killed" else m.p.send_signal(signal.SIGTERM)
            m.p.wait(10)
            check(kid and until(lambda: gone(kid[0])), f"{how}: the server ends by itself")
            # (Windows ends it with the job, its log stays until the next one starts)
            check(NT or until(lambda: not os.path.exists(folder(pid))), f"{how}: its folder is gone")
            if NT:
                n = start()
                check(found(n.tool("lcsc_search", q)) and not os.path.exists(folder(pid)), "the next one clears its folder away")
                n.close()

        print("[two at once]")
        two = [start("a.sock"), start("b.sock")]
        res = [None, None]
        ts = [threading.Thread(target=lambda i=i: res.__setitem__(i, two[i].tool("lcsc_search", q))) for i in (0, 1)]
        [x.start() for x in ts]
        [x.join() for x in ts]
        kids = [children(x.p.pid) for x in two]
        check(all(found(r) for r in res) and all(len(k) == 1 for k in kids) and kids[0] != kids[1], f"two kicadd-mcp: a server each {kids}")
        two[0].close()
        check(found(two[1].tool("lcsc_search", q)) and children(two[1].p.pid) == kids[1], "one ends, the other's is still there")
        two[1].close()

        port = free_port()
        h = subprocess.Popen([exe, "--socket", os.path.join(work, "h.sock"), "--http", f"127.0.0.1:{port}", "--allow-launch"], env=env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            until(lambda: not socket.socket().connect_ex(("127.0.0.1", port)))
            res = [None] * 4
            ts = [threading.Thread(target=lambda i=i: res.__setitem__(i, http_tool(port, "lcsc_search", q))) for i in range(4)]
            [x.start() for x in ts]
            [x.join() for x in ts]
            kid = children(h.pid)
            check(all(r and found(r) for r in res) and len(kid) == 1, f"four searches at once over HTTP: one server {kid}")
        finally:
            h.kill()
            h.wait(10)
        check(until(lambda: all(gone(k) for k in kid)), "and gone with it")

        print("[idle]")
        m = start(KICADD_SEARCH_IDLE_S="2")
        check(found(m.tool("lcsc_search", q)), "started")
        kid = children(m.p.pid)
        check(until(lambda: gone(kid[0]), 10) and not os.path.exists(folder(m.p.pid)), "2 s without a search: stopped")
        check(found(m.tool("lcsc_search", q)) and children(m.p.pid) != kid, "the next search starts another")
        m.close()

        print("[folders of others]")
        old, live = folder(dead_pid()), folder(os.getpid())
        for d in (old, live):
            os.makedirs(d, exist_ok=True)
            open(os.path.join(d, "search.log"), "w", encoding="utf-8").close()
        os.utime(old, (time.time() - 7200,) * 2)
        heard = None
        if not NT:
            n = dead_pid() - 4
            while not gone(n):
                n -= 4
            heard = folder(n)
            os.makedirs(heard, exist_ok=True)
            s = socket.socket(socket.AF_UNIX)
            s.bind(os.path.join(heard, "api.sock"))
            s.listen(5)
            os.utime(heard, (time.time() - 7200,) * 2)
        m = start()
        check(found(m.tool("lcsc_search", q)), "started")
        check(not os.path.exists(old), "one whose process is gone: removed")
        check(os.path.exists(live), "one of a living process: left alone")
        if heard:
            check(os.path.exists(heard), "one somebody listens in (another container's): left alone")
            s.close()
            shutil.rmtree(heard)
        shutil.rmtree(live)
        m.close()

        print("[http without --allow-launch]")
        port = free_port()
        h = subprocess.Popen([exe, "--socket", os.path.join(work, "h.sock"), "--http", f"127.0.0.1:{port}"], env=env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            until(lambda: not socket.socket().connect_ex(("127.0.0.1", port)))
            t0 = time.time()
            err, t = http_tool(port, "lcsc_search", q)
            check(err and "without --allow-launch" in t and time.time() - t0 < 2 and not children(h.pid), "not started, said at once: " + t.strip()[:140])
        finally:
            h.kill()
            h.wait(10)

        if sys.platform.startswith("linux"):
            print("[two downloads at once]")
            www = os.path.join(work, "www")
            os.makedirs(www)
            with open(index, "rb") as src, gzip.open(os.path.join(www, "parts.db.gz"), "wb") as dst:
                dst.write(src.read())

            class Slow(http.server.SimpleHTTPRequestHandler):
                def log_message(self, *x):
                    pass

                def do_GET(self):
                    time.sleep(1)     # both have asked before either is answered
                    super().do_GET()
            httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Slow, directory=www))
            threading.Thread(target=httpd.serve_forever, daemon=True).start()
            more = {"KICADD_PARTS_URL": f"http://127.0.0.1:{httpd.server_address[1]}/parts.db.gz", "XDG_CACHE_HOME": os.path.join(work, "cache"), "KICADD_PARTS_DB": ""}
            cache = os.path.join(work, "cache", "kicad", "10.99", "kicadd")
            os.makedirs(cache)
            left = os.path.join(cache, "parts.db.123.part")
            open(left, "w", encoding="utf-8").close()
            os.utime(left, (time.time() - 7200,) * 2)
            two = [start("a.sock", **more), start("b.sock", **more)]
            res = [None, None]
            ts = [threading.Thread(target=lambda i=i: res.__setitem__(i, two[i].tool("lcsc_search", q))) for i in (0, 1)]
            [x.start() for x in ts]
            [x.join() for x in ts]
            check(all(found(r) and "parts index downloaded" in r[1] for r in res), "both downloaded it and found the part" + ("" if all(found(r) for r in res) else f": {res}"))
            check(os.listdir(cache) == ["parts.db"], f"only the index left: {os.listdir(cache)}")
            [x.close() for x in two]
            httpd.shutdown()
    finally:
        for m in mcps:
            if m.p.poll() is None:
                m.p.kill()
                m.p.wait(10)

    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()

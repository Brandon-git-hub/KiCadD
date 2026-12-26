"""add_tracks: a router's result written as one checked batch (beta.25; headless).

usage: python3 -I tracks_e2e.py --build BUILD --kicad KICAD_SRC --work DIR

  round trip   every track, arc and via of a routed demo to a JSON file, ripped up, written back
               from the file: same unrouted count, same DRC as before
  refused      a tiny board: one batch with a short, a small gap, two tracks of the batch over each
               other, a hole too near another, the edge, a keepout, a thin track, outside the
               board: all listed at once, the board file unchanged
  force        the same batch written, all of it still listed, one undo
  malformed    unknown net / layer, bad points ...: all named, force or not
  replace      refused: old tracks untouched; accepted: only the given nets' unlocked tracks go,
               one undo brings them back
  long list    over 200 violations: 200 in the answer, all in the file it names
  batch        the first line carries the count
  size         5000 segments timed; 20000 fit, 20001 refused
"""

import argparse
import json
import os
import re
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tiny_board  # noqa: E402
from m5_e2e import FAILS, Mcp, Server, binaries, check  # noqa: E402
from route_e2e import drc_kinds, keepout_block, tracks, unconnected  # noqa: E402

KEEPOUT = (120, 85, 124, 89)


def up(a, work, name, pcb):
    _, kicadd_mcp, env = binaries(a.build)
    sock = os.path.join(work, name + ".sock")
    server = Server(a.build, sock, pcb, env, os.path.join(work, name + ".log"))
    check(server.start(), f"api-server up on {name}")
    return server, Mcp([kicadd_mcp, "--socket", sock, "--stdio"], env)


def board_tracks(pcb):
    """The file's tracks, arcs and through vias in add_tracks' shape."""
    text = open(pcb, encoding="utf-8").read()
    names = dict(re.findall(r'^\t\(net (\d+) "([^"]*)"\)', text, re.M))
    num = r"(-?[\d.]+)"
    out = {"tracks": [], "vias": []}
    for kind, body in re.findall(r"^\t\((segment|arc|via)\n(.*?)^\t\)", text, re.M | re.S):
        def pt(key):
            m = re.search(rf"\({key} {num} {num}\)", body)
            return [float(m.group(1)), float(m.group(2))]

        net = re.search(r'\(net (?:(\d+)|"([^"]*)")\)', body)
        net = names[net.group(1)] if net.group(1) else net.group(2)
        if kind == "via":
            out["vias"].append({"net": net, "at": pt("at"), "diameter": float(re.search(rf"\(size {num}\)", body).group(1)),
                                "drill": float(re.search(rf"\(drill {num}\)", body).group(1))})
            continue
        t = {"net": net, "layer": re.search(r'\(layer "([^"]+)"\)', body).group(1),
             "width": float(re.search(rf"\(width {num}\)", body).group(1))}
        if kind == "arc":
            t.update(start=pt("start"), mid=pt("mid"), end=pt("end"))
        else:
            t["points"] = [pt("start"), pt("end")]
        out["tracks"].append(t)
    return out


def round_trip(a, work, demo):
    print(f"[round trip: {demo}]")
    proj = os.path.join(work, demo)
    shutil.copytree(os.path.join(a.kicad, "demos", demo), proj)
    pcb = [os.path.join(proj, f) for f in os.listdir(proj) if f.endswith(".kicad_pcb")][0]
    every = board_tracks(pcb)
    path = os.path.join(work, demo + "-route.json")
    json.dump(every, open(path, "w", encoding="utf-8"), ensure_ascii=False)
    server, m = up(a, work, demo[:4], pcb)
    try:
        m.tool("refill_zones")
        err, t = m.tool("run_drc")
        base = drc_kinds(t)
        n0 = tracks(m)
        check(n0 == (len(every["tracks"]), len(every["vias"])), f"the file has all of the board's {n0} tracks, vias")
        err, t = m.tool("add_tracks", {"file": path, "replace": True, "dry_run": True})
        check(not err and tracks(m) == n0, "dry run: " + t.splitlines()[0][:150])
        clean = "no violations" in t.splitlines()[0]
        err, t = m.tool("delete_tracks", {"all": True, "include_locked": True})
        check(tracks(m) == (0, 0), "ripped up")
        err, t = m.tool("add_tracks", {"file": path, "force": not clean})
        print("      ", t.splitlines()[0][:200])
        check(not err and tracks(m) == n0, "written back")
        m.tool("refill_zones")
        err, t = m.tool("run_drc")
        now = drc_kinds(t)
        check(now == base, f"DRC as it was: {now} (was {base})")
        copper = {k: n for k, n in base.items() if k in ("clearance", "shorting_items", "hole_clearance", "edge_clearance",
                                                        "track_width", "hole_to_hole")}
        check(clean or copper, f"add_tracks finds nothing on a board whose own DRC is clean ({clean}, {copper})")
    finally:
        m.close()
        server.stop()


def batch_checks(a, work):
    pcb = os.path.join(work, "tiny.kicad_pcb")
    tiny_board.write(pcb, [
        ("R1", (88, 100), "F", [("1", (0, 0), (0.6, 0.6), "SIG")]),
        ("R2", (108, 100), "F", [("1", (0, 0), (0.6, 0.6), "SIG")]),
        ("R3", (88, 110), "F", [("1", (0, 0), (0.6, 0.6), "OTH")]),
        ("R4", (108, 110), "F", [("1", (0, 0), (0.6, 0.6), "OTH")]),
        ("R5", (88, 120), "F", [("1", (0, 0), (0.6, 0.6), "GND")]),
        ("W1", (98, 100), "F", [("1", (0, 0), (2, 1), "BLK")]),
    ])
    text = open(pcb, encoding="utf-8").read()
    i = text.rindex("\n)")
    open(pcb, "w", encoding="utf-8").write(text[:i + 1] + keepout_block(*KEEPOUT) + text[i + 1:])
    server, m = up(a, work, "tiny", pcb)

    def saved():
        m.tool("save_board")
        return open(pcb, "rb").read()

    try:
        print("[refused: everything wrong, at once]")
        m.tool("zones", {})
        before = saved()
        bad = {"tracks": [
            {"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[88, 100], [108, 100]]},           # 0 through W1: short
            {"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[92, 100.75], [104, 100.75]]},      # 1 0.15 from W1
            {"net": "OTH", "layer": "B.Cu", "width": 0.2, "points": [[90, 105], [100, 115]]},            # 2 crosses 3
            {"net": "SIG", "layer": "B.Cu", "width": 0.2, "points": [[90, 115], [100, 105]]},            # 3
            {"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[90, 80.3], [100, 80.3]]},          # 4 the edge
            {"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[118, 87], [126, 87]]},             # 5 the keepout
            {"net": "SIG", "layer": "F.Cu", "width": 0.05, "points": [[90, 90], [95, 90]]},              # 6 thin
            {"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[150, 90], [155, 90]]},             # 7 off the board
            {"net": "OTH", "layer": "F.Cu", "width": 0.2, "points": [[88, 110], [95, 112], [108, 110]]},  # 8 fine
        ], "vias": [
            {"net": "SIG", "at": [98, 100], "diameter": 0.6, "drill": 0.3},                              # 0 on W1 (wholly)
            {"net": "SIG", "at": [92, 95], "diameter": 0.6, "drill": 0.3},                               # 1
            {"net": "SIG", "at": [92.4, 95], "diameter": 0.6, "drill": 0.3},                             # 2 hole to hole with 1
        ]}
        err, t = m.tool("add_tracks", bad)
        print("\n".join("       " + ln[:210] for ln in t.splitlines()))
        first = t.splitlines()[0]
        rows = [ln for ln in t.splitlines()[1:] if not ln.startswith("(tool_help")]

        def said(item, want):
            return any(ln.strip().startswith(item) and re.search(want, ln) for ln in rows)

        check(err and first.startswith("nothing written: ") and "the board is as it was" in first, "refused, said first")
        n = int(re.search(r"(\d+) violation", first).group(1))
        check(n == len(rows), f"the count is the list's: {n}")
        check(said("tracks[0]", r"SHORT with pad W1\.1"), "a short, with what")
        check(said("tracks[1]", r"0\.15 mm to pad W1\.1 .*needs 0\.2"), "a gap and the gap needed")
        check(said("tracks[2]", r"SHORT with tracks\[3\]"), "two tracks of the batch over each other")
        check(said("tracks[4]", r"mm to board edge"), "the board edge")
        check(said("tracks[5]", r"in keepout KO_TEST"), "the keepout, by name")
        check(said("tracks[6]", r"width 0\.05 \(needs"), "a thin track")
        check(said("tracks[7]", r"outside the board"), "off the board")
        check(said("vias[0]", r"SHORT with pad W1\.1.*nearest free: "), "a via wholly on a pad: a short, and where it would go")
        check(said("vias[1]", r"hole 0\.1 mm from the hole of vias\[2\]"), "hole to hole inside the batch (one net)")
        check(not any("tracks[8]" in ln for ln in rows), "nothing on the good one")
        check("SHORT" in rows[0], "shorts first")
        check(saved() == before, "the board file is byte for byte as it was")

        # the free spot said does work
        spot = re.search(r"vias\[0\].*nearest free: ([\d.]+),([\d.]+)", t)
        moved = {"net": "SIG", "at": [float(spot.group(1)), float(spot.group(2))], "diameter": 0.6, "drill": 0.3}
        err, r = m.tool("add_tracks", {"vias": [moved], "dry_run": True})
        check(not err and "no violations" in r, "the free spot said is free: " + r.strip()[:80])

        print("[batch]")
        err, r = m.tool("batch", {"steps": [{"tool": "add_tracks", "args": bad}], "stop_on_error": False})
        check(f"add_tracks ERROR: nothing written: {n} violation(s)" in r and len(r.splitlines()) <= 15, "the count on the step's line, kept short")

        print("[force]")
        n0 = tracks(m)
        err, r = m.tool("batch", {"steps": [{"tool": "add_tracks", "args": dict(bad, force=True)}]})
        check(not err and re.search(rf"add_tracks: warning: wrote .* WITH {n} violation", r), "in a batch: written, the count in the line")
        check(tracks(m) == (n0[0] + 10, n0[1] + 3), "all of it on the board")
        m.tool("undo")
        err, r = m.tool("add_tracks", dict(bad, force=True))
        check(not err and r.splitlines()[1:1 + n] == rows, "force lists the same violations")
        err, d = m.tool("run_drc")
        kinds = drc_kinds(d)
        print("       KiCad's DRC:", kinds)
        check(kinds.get("shorting_items", 0) + kinds.get("tracks_crossing", 0) + kinds.get("clearance", 0) >= 3
              and all(kinds.get(k, 0) >= 1 for k in ("track_width", "edge_clearance", "allowed_items")), "KiCad's DRC finds the same kinds")
        m.tool("undo")
        check(tracks(m) == n0, "one undo takes it all back")
        m.tool("undo", {"redo": True})
        check(tracks(m) == (n0[0] + 10, n0[1] + 3), "redo writes it again")
        m.tool("undo")

        print("[malformed]")
        junk = {"tracks": [{"net": "NOPE", "layer": "F.Cu", "points": [[88, 100], [90, 100]]},
                           {"net": "SIG", "layer": "In7.Cu", "points": [[88, 100], [90, 100]]}], "force": True}
        err, r = m.tool("add_tracks", junk)
        check(err and "tracks[0]" in r and "NOPE" in r and "tracks[1]" in r and "In7.Cu" in r, "net and layer, both named, force or not: "
              + " | ".join(r.splitlines())[:170])
        err, r = m.tool("add_tracks", {"tracks": [{"net": "SIG", "layer": "F.Cu", "points": [[88, 100]]}, {"layer": "F.Cu", "points": "x"}],
                                       "vias": [{"net": "SIG", "at": [90, 90], "layers": ["F.Cu", "In1.Cu"]}, {"net": "SIG", "at": [90, 90], "dia": 1}]})
        check(err and all(w in r for w in ("tracks[0]: points", "tracks[1]: net", "tracks[1]: points", "vias[0]: through vias only", 'vias[1]: unknown key "dia"')),
              "bad shapes: every one named")
        err, r = m.tool("add_tracks", {"vias": [{"net": "SIG", "at": [90, 90], "diameter": 0.3, "drill": 0.3}]})
        check(err and "not smaller" in r, "drill as big as the via: refused")
        check(m.tool("add_tracks", {"file": "route.json"})[0] and m.tool("add_tracks", {})[0], "a relative file, nothing at all: refused")

        print("[replace]")
        old = {"tracks": [{"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[88, 100], [88, 97], [108, 97], [108, 100]]},
                          {"net": "OTH", "layer": "F.Cu", "width": 0.2, "points": [[88, 110], [108, 110]]},
                          {"net": "GND", "layer": "F.Cu", "width": 0.3, "points": [[88, 120], [100, 120]]}]}
        err, r = m.tool("add_tracks", old)
        check(not err and "no violations" in r, "the first routing: " + r.splitlines()[0][:90])
        m.tool("save_board")
        text = open(pcb, encoding="utf-8").read()
        # lock SIG's first piece (88,100 -> 88,97) in the file
        seg = re.search(r"\t\(segment\n\t\t\(start 88 (?:100|97)\)\n\t\t\(end 88 (?:100|97)\)\n\t\t\(width 0\.2\)\n", text)
        check(seg is not None, "SIG's first piece in the file")
        open(pcb, "w", encoding="utf-8").write(text[:seg.end()] + "\t\t(locked yes)\n" + text[seg.end():])
        m.tool("project", {"reload": True})
        before, n1 = saved(), tracks(m)
        err, r = m.tool("add_tracks", {"replace": True, "tracks": [{"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[88, 100], [108, 100]]}]})
        check(err and "nothing written" in r and "would replace" in r and "SIG 3->1" not in r, "refused: " + r.splitlines()[-2][:120])
        check(tracks(m) == n1 and saved() == before, "refused: the old tracks are all there, the file the same")
        new = {"replace": True, "tracks": [{"net": "SIG", "layer": "F.Cu", "width": 0.25, "points": [[88, 97], [90, 95], [106, 95], [108, 97], [108, 100]]}]}
        err, r = m.tool("add_tracks", new)
        print("\n".join("       " + ln[:200] for ln in r.splitlines()))
        check(not err and "SIG 2->4" in r and "1 locked" in r, "accepted: SIG's two unlocked pieces for four, the locked one kept")
        now = board_tracks(pcb) if saved() else None
        nets = [x["net"] for x in now["tracks"]]
        check(nets.count("OTH") == 1 and nets.count("GND") == 1 and nets.count("SIG") == 5, "the other nets are as they were")
        m.tool("undo")
        check(tracks(m) == n1, "one undo: the old routing is back")
        saved()
        check(sorted(json.dumps(x) for x in board_tracks(pcb)["tracks"]) == sorted(json.dumps(x) for x in old_pieces(old)), "piece for piece")

        print("[a line given as a segment each]")
        # a via on the joint of a line of five short pieces, given one by one: once in the answer,
        # with the count; the same against that line on the board, and a line of the batch at a board via
        line = [{"net": "OTH", "layer": "B.Cu", "width": 0.2, "points": [[94 + 0.2 * k, 118], [94.2 + 0.2 * k, 118]]} for k in range(5)]
        via = {"net": "SIG", "at": [94.5, 118], "diameter": 0.6, "drill": 0.3}

        def one(r, first):
            rs = [ln.strip() for ln in r.splitlines()[1:] if "SHORT" in ln or " mm to " in ln]
            n = int(re.search(r"(\d+) violation", r).group(1))
            print("      ", n, rs)
            return n == 5 and len(rs) == 1 and rs[0].startswith(first) and "SHORT" in rs[0] and "; 4 more segments of that line too" in rs[0]

        err, r = m.tool("add_tracks", {"tracks": line, "vias": [via]})
        check(err and one(r, "tracks[") and re.search(r"too: tracks\[\d\], tracks\[\d\], tracks\[\d\] \+1", r), "both in the batch: one row, 5 violations counted")
        err, r = m.tool("add_tracks", {"tracks": line})
        check(not err, "the line on the board")
        err, r = m.tool("add_tracks", {"vias": [via]})
        check(err and one(r, "vias[0]") and "nearest free: " in r, "a via on the board's line: one row, with its free spot")
        m.tool("undo")
        err, r = m.tool("add_tracks", {"vias": [via]})
        check(not err, "the via on the board")
        err, r = m.tool("add_tracks", {"tracks": line})
        check(err and one(r, "tracks["), "the line at the board's via: one row")
        # two lines at one via are two
        err, r = m.tool("add_tracks", {"tracks": line + [{"net": "GND", "layer": "F.Cu", "width": 0.2, "points": [[93, 118], [96, 118]]}]})
        check(err and "6 violation" in r and sum("SHORT" in ln for ln in r.splitlines()) == 2, "another net's line there: a row of its own")
        m.tool("undo")

        print("[long list]")
        many = [{"net": "SIG", "layer": "F.Cu", "width": 0.2, "points": [[90 + 0.1 * (k % 100), 101 + k // 100], [90 + 0.1 * (k % 100), 101.3 + k // 100]]}
                for k in range(240)]
        rows = [{"net": "OTH", "layer": "F.Cu", "width": 0.2, "points": [[89, 101.15 + k], [101, 101.15 + k]]} for k in range(3)]
        path = os.path.join(work, "long.json")
        json.dump({"tracks": many + rows}, open(path, "w", encoding="utf-8"))
        err, r = m.tool("add_tracks", {"file": path})
        total = int(re.search(r"(\d+) violation", r).group(1))
        m2 = re.search(r"(\d+) violations in all, \d+ rows \(the first 200 shown, the full list: (.+)\)", r)
        check(err and total >= 240 and m2 and int(m2.group(1)) == total, "says how many, how many are shown and where all are: "
              + (r.splitlines()[1][:160] if len(r.splitlines()) > 1 else r[:160]))
        full = json.load(open(m2.group(2), encoding="utf-8"))
        check(full["total"] == total == len(full["violations"]) and sum("SHORT" in ln for ln in r.splitlines()) == 200, "the file has them all")
        os.remove(m2.group(2))
    finally:
        m.close()
        server.stop()


def old_pieces(spec):
    out = []
    for t in spec["tracks"]:
        for p, q in zip(t["points"], t["points"][1:]):
            out.append({"net": t["net"], "layer": t["layer"], "width": t["width"], "points": [[float(v) for v in p], [float(v) for v in q]]})
    return out


def size(a, work):
    print("[size]")
    pcb = os.path.join(work, "big.kicad_pcb")
    nets = [f"N{k}" for k in range(40)]
    tiny_board.write(pcb, [(f"R{k}", (12 + 4 * k, 12), "F", [("1", (0, 0), (0.6, 0.6), n)]) for k, n in enumerate(nets)], outline=(0, 0, 260, 260))
    server, m = up(a, work, "big", pcb)

    def rows(count):
        # 100 pieces of 2 mm per row and layer, rows 1 mm apart, a net per row
        out = []
        for k in range(count):
            row, col = divmod(k, 100)
            layer, line = divmod(row, 200)
            y, x = 20 + line, 20 + 2 * col
            out.append({"net": nets[line % 40], "layer": "F.Cu" if layer == 0 else "B.Cu", "width": 0.25, "points": [[x, y], [x + 2, y]]})
        return out

    try:
        path = os.path.join(work, "big.json")
        for count, limit in ((5000, 10), (20000, 60)):
            json.dump({"tracks": rows(count)}, open(path, "w", encoding="utf-8"))
            t0 = time.time()
            err, t = m.tool("add_tracks", {"file": path, "dry_run": True})
            dt = time.time() - t0
            check(not err and "no violations" in t and dt < limit, f"{count} segments checked in {dt:.1f} s: " + t.splitlines()[0][:90])
        t0 = time.time()
        err, t = m.tool("add_tracks", {"file": path})
        check(not err and tracks(m)[0] == 20000, f"20000 written in {time.time() - t0:.1f} s")
        err, t = m.tool("undo")
        check(not err and tracks(m)[0] == 0, "one undo")
        json.dump({"tracks": rows(20001)}, open(path, "w", encoding="utf-8"))
        err, t = m.tool("add_tracks", {"file": path})
        check(err and "20001" in t and "20000" in t, "20001: refused, with both numbers: " + t.strip()[:120])
        err, t = m.tool("add_tracks", {"tracks": rows(501)})
        check(err and "501" in t and "file" in t, "501 in the arguments: refused, points at file: " + t.strip()[:120])
    finally:
        m.close()
        server.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--kicad", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    a.build, a.kicad, work = os.path.abspath(a.build), os.path.abspath(a.kicad), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    batch_checks(a, work)
    size(a, work)
    round_trip(a, work, "pic_programmer")
    round_trip(a, work, "stickhub")
    print("\nRESULT:", "PASS" if not FAILS else f"FAIL ({len(FAILS)})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

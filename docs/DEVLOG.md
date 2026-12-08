# KiCadD development log

> This is the development history, kept as written (Chinese and English, newest work last).
> Some of it is out of date: the "待做清單 (TODO)" section is historical. What is current: [README](../README.md),
> [GUIDE](GUIDE.en.md) ([中文](GUIDE.md)), [ROADMAP](../ROADMAP.md), [skills/kicadd/TOOLS.md](../skills/kicadd/TOOLS.md).

Headless, in-memory KiCad daemon for LLM (MCP) and human co-editing.
Built as a thin extension of upstream `kicad-cli api-server`, not a fork of the core.

Using it (install, connecting an agent, the skill, the 10.99 file format, what it can and cannot
do): [docs/GUIDE.md](GUIDE.md). What comes next: [ROADMAP.md](../ROADMAP.md).

## Requirements this project tracks

1. Headless/CLI on a Linux server + MCP + remote 2D view/edit
2. No SWIG; Python only as an isolated IPC client (no host pollution)
3. Component library backed by LCSC / JLC online catalog

## Layout

| Path | What |
|---|---|
| `proto/kicadd/board.proto` | Compact, spatially scoped board API (`kicadd.board.*`) |
| `src/pcb/kicadd_handler_pcb.*` | Handler; shares the resident `PCB_CONTEXT` with upstream `API_HANDLER_PCB` |
| `cmake/kicadd.cmake` | Generates C++/Python protobuf, defines `kicadd_proto`, `KICADD_PCB_SRCS` |
| `patches/0001-*.patch` | Upstream hooks (all guarded by `KICADD_DIR` / `#ifdef KICADD`) + api-server wake-up fix |
| `src/pcb/kicadd_local_drc.*` | Local (incremental) DRC |
| `mcp/` | `kicadd-mcp`: MCP server (C++; stdio + Streamable HTTP via Boost.Beast) + web view hub |
| `src/pcb/kicadd_render.*` | Change journal (`BOARD_LISTENER`) + render snapshot for remote views |
| `web/index.html` | 2D view (vanilla JS + Canvas 2D), embedded into `kicadd-mcp` at build time |
| `client/` | Python IPC client, benchmark, verification + A/B scripts, `run_server.sh`, `desktop_e2e.py` (M2) |

### Upstream patch (~2600 lines incl. context, 54 files; see the M1–M7 sections and the 2026-11-11 fixes for the newest parts)

- **Hooks** (guarded by `KICADD_DIR` / `#ifdef KICADD`): `CMakeLists.txt`, `pcbnew/CMakeLists.txt`,
  `pcbnew/pcbnew.cpp` register `KICADD_HANDLER_PCB` next to `API_HANDLER_PCB`.
- **api-server wake-up**: `SetRequestQueuedNotifier()` replaces the fixed 10 ms poll
  (`api_server.h/.cpp`, `command_api_server.cpp`). Ping 10.1 ms → 49 µs.
- **Incremental connectivity** (`connectivity_algo.*`): `SearchClusters(..., aDirtyOnly)`.
  Ratsnest clusters are per-net, so only dirty nets are searched; net propagation crosses nets,
  so only components reachable from a dirty-net item are searched. `Remove()` marks the
  neighbours' nets dirty so split-off components stay visible.
- **Teardrop update** (`teardrop.*`, `connectivity_data.*`, `board_commit.cpp`): the
  incremental `UpdateTeardrops` visits only tracks that are dirty or directly connected to a
  dirty pad/via; skips the board-wide track cache when no candidate has teardrops enabled;
  returns whether it created anything, and the commit re-runs `RecalculateRatsnest` only then.

- **Lazy ratsnest for large nets** (`connectivity_data.*`, `board.cpp`): an optional
  per-net predicate defers ratsnest rebuild (never net propagation). Deferred nets are
  *cleared* and marked pending, never left stale. Every ratsnest reader (`GetUnconnectedCount`,
  `GetRatsnestForNet`, `RunOnUnconnectedEdges`, `GetNodeCount`, local ratsnest) rebuilds them
  first. A flush can run mid-commit, so it saves and restores the other nets' dirty flags.
  Ratsnest exclusions move from `BOARD::UpdateRatsnestExclusions` into connectivity
  (`SetRatsnestExclusions`), which re-applies them when deferred nets are rebuilt. Without
  this, that function read every edge on each commit and defeated the deferral. The
  predicate is only installed by KiCadD's `MoveDelta`; with no predicate, behaviour is upstream's.

These changes are always on. A/B switches (env vars, read once at startup):
`KICADD_FULL_CONNECTIVITY=1` (all upstream behaviour), or individually
`KICADD_FULL_CLUSTERS`, `KICADD_FULL_TEARDROPS`, `KICADD_ALWAYS_RECALC`.

## Build

```sh
cd kicad && git apply ../KiCadD/patches/0001-kicadd-hooks-and-api-server-wakeup.patch   # if not applied
cmake -S kicad -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DKICAD_BUILD_QA_TESTS=OFF -DKICAD_BUILD_I18N=OFF -DKICAD_USE_SENTRY=OFF \
      -DKICADD_DIR=$PWD/KiCadD
ninja -C build kicad-cli pcbnew_kiface eeschema_kiface kicadd-mcp
```

## Run

```sh
# Unix socket paths are limited to 108 bytes — keep --socket short.
KICAD_RUN_FROM_BUILD_DIR=1 build/kicad/kicad-cli api-server \
    --socket $PWD/KiCadD/run/kicadd.sock path/to/board.kicad_pcb
```

`--socket` takes a plain path (the server adds `ipc://` itself).

## Python client (requirement 2)

```sh
python3 -m venv KiCadD/.venv
KiCadD/.venv/bin/pip install "protobuf>=4.21,<5" pynng
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=kicad/api/proto \
       $(cd kicad/api/proto && find . -name '*.proto' | sed 's|^\./||')
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=KiCadD/proto kicadd/board.proto
KiCadD/.venv/bin/python -I KiCadD/client/bench.py $PWD/KiCadD/run/kicadd.sock
```

Note: upstream item commands (`GetItems`, …) need `header.document.board_filename` set to the
board's file name, otherwise the handler answers `AS_UNHANDLED`.

## Phase-1 baseline (2026-11-05)

Board: `demos/jetson-agx-thor-baseboard` — 81 MB, 1125 footprints, 22 151 tracks,
3235 vias, 125 zones, 1388 nets, 10 Cu layers. Release build, 16 cores, Python client RTT.

| Operation | p50 | ≈ LLM tokens |
|---|---|---|
| Board load → resident | 1.7 s (once) | — |
| RSS resident | ~1.0 GB | — |
| Ping (before wake-up fix) | 10 100 µs | — |
| Ping (after) | 49 µs | — |
| upstream `GetItems` all footprints | 456 ms | 29.7 M |
| `kicadd QueryRadius` 5 mm (64 of 268) | 1.7 ms | 2.5 k |
| `kicadd QueryNet` (55 items) | 0.32 ms | 2.2 k |
| `kicadd GetBoardSummary` | 3.8 ms | <100 |
| `kicadd MoveDelta` (1 fp, undoable commit) | 37 ms | <50 |

## Incremental evaluation (2026-11-05)

### KiCadD commands

| Command | What |
|---|---|
| `MoveDelta` | Δ move/rotate, one undoable commit; returns positions, `unconnected`, **local DRC** |
| `CheckLocalDrc` | Local DRC for given refs without moving |
| `VerifyConnectivity` | Diff incremental connectivity vs a from-scratch rebuild (diagnostic) |
| `GetStateDigest` | Hash of nets / ratsnest / teardrops for A/B tests (diagnostic) |
| `SetRatsnestDeferral` | Enable/disable lazy ratsnest; `min_pads` threshold (default: defer nets with > 50 pads) |
| `FlushRatsnest` | Rebuild deferred nets now; returns the complete unconnected count |

`MoveDelta.unconnected` excludes deferred nets; `MoveDelta.ratsnest_pending` lists them
(e.g. `GND`, `+3V3`, `+1V8`). Anything that reads ratsnest, including full DRC, the upstream
API and `GetStateDigest`, triggers the rebuild automatically. Saving needs no flush, because
the ratsnest isn't stored in the file.

Local DRC (`src/pcb/kicadd_local_drc.cpp`) mirrors the upstream copper-clearance provider's
pad path and track path, the hole-clearance rules, net ties, and courtyard overlap, plus the
edge-clearance provider (copper vs Edge.Cuts / Margin, copper entirely outside the board). All
rules come from the board's `DRC_ENGINE`. Not covered: zone fills (stale until refill), silk,
text, track-to-track (an unmoved track pair can't change).

### Results (Jetson AGX Thor board, Release build)

| | before | after |
|---|---|---|
| `MoveDelta` 1 footprint (U78), commit p50 | 35.5 ms | **12.7 ms** |
| random 1–3 fp moves, commit p50 (seed 5) | 45.7 ms | **18.1 ms** |
| local DRC after a move | — (full DRC 4.7 s) | **~1.6 ms p50** |
| random moves on a fragmented board (seed 9: GND split into ~1000 pieces), commit p50 | 126.9 ms | **9.7 ms** (lazy ratsnest) |
| random moves seed 5 / 13, commit p50 | 44.1 / 45.8 ms | **9.2 / 9.1 ms** |
| `FlushRatsnest` of GND, +3V3, +1V8 | — | 7.2 ms |

The fragmented case is the realistic one for an agent: during initial placement on an
unrouted board every pad is its own cluster, and GND (1266 pads here) dominates the MST.

### Verification (`client/verify_incremental.py`, `client/ab_equivalence.py`)

- Local DRC vs upstream full DRC, scoped to moved footprints: **exact match on 8 seeds**
  (405/405 violations, 0 false positives, 0 misses); seed 42 re-checked on the final build.
- A/B, same random move sequence on an optimised and an upstream-mode server, comparing
  net assignments, per-net ratsnest, teardrop zones and unconnected count:
  final build: Jetson 2 seeds × 200 moves and RoyalBlue54L (263 teardrops) 4 seeds × 120
  moves **identical at every checkpoint**. Seed 3 on RoyalBlue diverges in some runs (below).
  With lazy ratsnest (digest reads trigger the auto-flush): Jetson seeds 5/9/13 identical;
  RoyalBlue seeds 2/5/6 identical, seed 4 identical in 4 of 5 runs (the same nondeterminism).
- **Upstream nondeterminism found:** on RoyalBlue54L, two servers that both run *unmodified
  upstream* logic diverge at the same move in 2 of 3 runs (net + teardrop state). The same
  binary/config/input also gives different outcomes from run to run. The one optimised-vs-upstream
  divergence (seed 3 at move ~110) falls in this class: both sides flip between 196 and 197
  teardrops across runs. Root cause not investigated yet (thread scheduling or pointer-ordered
  containers in propagation/teardrop code). Worth reporting upstream.
- Also pre-existing upstream: commit-time net propagation can differ from a fresh
  `BuildConnectivity()` (`VerifyConnectivity` shows it, identically with or without KiCadD).

### Known next targets

- Large-net ratsnest is deferred, not incremental: a flush still rebuilds the whole net
  (GND ≈ 7 ms here). Incremental per-net MST would also make the flush cheap.
- The mid-commit flush path (a reader running inside `Push` before the ratsnest step) is
  handled by design but not exercised by the current tests.
- `SearchClusters` still does an O(items) participation pass; `updateJumperPads` is board-wide.
- `QueryRadius` / local DRC candidate search are linear scans (fine at ~1–2 ms here).
- MCP endpoint, change-push channel for the web view, LCSC integration (Phases 2–4).

## Phase 2: MCP (2026-11-05)

`kicadd-mcp` (`build/kicadd-mcp`) is a standalone C++ MCP server. It is an IPC client of the
daemon, so it shares the daemon's semantics and needs no further changes to upstream. No
Python or Node runtime is needed.

| Tool | |
|---|---|
| `board_summary` | counts, layers, outline; the full unconnected count (deferred large nets rebuilt) |
| `query_area` | items near `ref` or `x,y` within `radius` (mm), nearest first; `kinds`, `limit` |
| `query_net` | pads / tracks / vias / zones of one net |
| `move_footprints` | `refs`, `dx`, `dy` (mm), `rotate` (deg); returns positions, unconnected count, local DRC |
| `run_drc` | full DRC; `local=true` with `refs`: local DRC for those parts without moving |
| `project` / `save_board` | `open` another project or make a `new` one (board + schematic; `discard=true` drops unsaved changes) / write the in-memory board to disk |

beta.15 removes the reasons to edit files by hand: `board_transform` (move / centre the whole board), `pcb_text` (board texts), field layouts in `pcb_set_fields`, `sync_pcb update_footprints: "changed"`, `project {reload, rename}`; `audit` gains `mouth` (connector openings, also from the 3D model). beta.14 declares every tool parameter once (one schema, one check, one error format: `path: wanted; got value`) and adds `model check:` lines to `simulate`. beta.13 merged thin tools (the old names are gone): `undo
{target, redo}` (was undo / redo / sch_undo / sch_redo), `set_rules` with no arguments (get_rules),
`run_drc {local}` (check_drc), `board_summary` (flush_ratsnest), `project {open | new}`
(open_board, new_project), `export {fab, assembly, schematic_pdf}` (export_fab, export_assembly,
sch_export_pdf), `board_render {view: "3d"}` (board_render_3d).

Output is compact text, e.g. a move that creates violations (~266 tokens for 14 violations):

```
C216 @152.5,107.5 r180
unconnected=0 (excl. deferred nets: GND +1V8; board_summary gives the full count)
drc: 14
SHORT C216.2[+1V8] x C356.2[+3V3] F.Cu need0.1 have0 @152,107.328
COURTYARD C216 x C356 F.Courtyard @152,107.5
...
```

Protocol: JSON-RPC 2.0, handshake versions 2025-11-25 / 2025-06-18 / 2025-03-26 / 2024-11-05.
Clients that probe the 2026 `server/discover` get -32601 and fall back to `initialize`.
Streamable HTTP: POST → JSON response, notification → 202, GET → 405 (the server never
pushes messages), `Mcp-Session-Id` is set on initialize.
Security defaults: binds 127.0.0.1; any other bind address is refused without `--token`;
`Origin` must be localhost or `--allow-origin`; optional `Authorization: Bearer`.

### Run and connect

```sh
# on the server
KiCadD/client/kicadd_up.sh /path/board.kicad_pcb 8765        # daemon + MCP on 127.0.0.1:8765

# from your machine: tunnel, then register with Claude Code
ssh -N -L 8765:127.0.0.1:8765 user@server
claude mcp add --transport http kicadd http://127.0.0.1:8765/mcp

# or stdio over ssh (no tunnel, no port; the daemon must already be running)
claude mcp add kicadd -- ssh user@server /path/build/kicadd-mcp \
    --socket /path/KiCadD/run/kicadd.sock --stdio
```

With a token: `KICADD_MCP_TOKEN=... kicadd_up.sh ...` and
`claude mcp add --transport http kicadd URL --header "Authorization: Bearer ..."`.

### Verification (`client/mcp_e2e.py`)

All 38 checks pass, using the official MCP Python SDK (2.3.0) both over HTTP (`Client`,
`mode=auto`: discover probe, then fallback) and over stdio (`ClientSession`), plus raw-HTTP
edge cases (version negotiation, 202, 405, 404, 403 for a foreign Origin, 401/200 with a
token, malformed JSON → -32700, refusing a non-loopback bind without a token). A move costs
**~12–14 ms end-to-end** through MCP on the Jetson board.

### Known limits

- One board per daemon; tool calls are serialised (one shared board).
- No MCP resources/prompts, no server-initiated notifications (Phase 3 adds a push channel
  for the web view).
- `query_area` ranks by distance, then by size. Large modules whose body contains the centre
  still have distance 0 and come early; filter with `kinds` if needed.

## Phase 3: remote 2D view (2026-11-05)

`kicadd-mcp --http` also serves a browser view on the same port: `GET /` is the page, and
`/ws` is a WebSocket. One SSH tunnel carries MCP, the view and edits.

```
browser ──ws──┐                                      ┌─ GetRenderSnapshot (new view)
browser ──ws──┤  kicadd-mcp: io thread (Beast async) │
agent ──/mcp──┤              worker thread ──IPC─────┼─ GetChanges(since) every 50 ms
              │                                      └─ MoveDelta (browser edits)
              └──────────────────────── kicad-cli api-server: RENDER_FEED (BOARD_LISTENER)
```

- **Daemon** (`src/pcb/kicadd_render.*`, no upstream changes): a `BOARD_LISTENER` journals
  every changed or removed top-level item (pad → footprint) under a revision counter.
  `GetChanges(since)` returns the current state of changed items plus removed ids, or `resync`
  when the journal no longer covers `since` (or after `open_board` restarts revisions).
- **Hub** (`mcp/web.*`): a single worker thread does all IPC (snapshots, browser moves,
  polling), and it polls immediately after any browser or MCP edit. Deltas fan out to every
  browser. Clients apply a delta when `since <= rev < delta.rev` and ask for `resync` on a gap.
- **View** (`web/index.html`, ~28 KB, no dependencies): F.Cu/B.Cu/inner tracks and arcs,
  pads (circle/rect/oval/roundrect/polygon), vias, courtyards, zone outlines, references,
  layer toggles. Drag a footprint (0.05 mm snap, Alt = free), `R`/`Shift+R` rotate, arrow keys
  nudge. The local DRC result is listed and marked on the board. Edits by others (the agent)
  flash and are logged as remote. Optimistic local move; the server's delta is authoritative.
- Security: the page is static; `/ws` checks Origin (localhost, same-origin, or
  `--allow-origin`) and the token (`?token=` since browsers can't set WebSocket headers).
  `--no-web` disables both routes.

### Opening the view remotely

Topology of this setup: KiCadD runs inside a Docker container (`dev-server`, 172.18.0.2) that
has no sshd. The container runs code-server on `[::]:8443`. VS Code Tunnel runs on the
**Docker host**, not in the container, so forwarding `localhost:8765` in the Ports panel
reaches the host's loopback, where nothing is listening ("無法轉送 localhost:8765").

- **Via code-server's proxy (no new exposure)**: in VS Code's Ports panel, forward
  `172.18.0.2:8443` (the container's code-server, already listening on all interfaces),
  then open `http://localhost:<forwarded port>/proxy/8765/`. code-server proxies to
  127.0.0.1:8765 inside the container. The page computes its WebSocket URL relative to its
  location, and code-server keeps the Host header, so the same-origin check passes.
- **Expose kicadd-mcp itself** (your decision; it opens a port on the Docker network):
  `KICADD_MCP_HOST=0.0.0.0 client/kicadd_up.sh BOARD` generates a token in `run/token` and
  prints `http://172.18.0.2:8765/?token=...`. Forward `172.18.0.2:8765` in the Ports panel.
  Remote peers need the token; loopback peers (agents in the container, the code-server
  proxy) are trusted via `--trust-loopback`. Untested so far with a real non-loopback peer.
- **Plain SSH** to the Docker host works the same way as the Ports panel:
  `ssh -N -L 8765:172.18.0.2:8443 user@docker-host` → `http://localhost:8765/proxy/8765/`.

`Bad local forwarding specification` from ssh means the `-L` argument itself could not be
parsed. This usually happens when a full-width colon or a non-breaking space comes along
with a copied command; type it by hand.

### Numbers (Jetson board, headless Chromium)

| | |
|---|---|
| snapshot | 2.9 MB JSON, ~110–150 ms server side, page live in ~220–300 ms |
| delta for one moved footprint | ~2 KB |
| browser A drags → browser B sees it | **15 ms** |
| agent `move_footprints` via MCP → browsers see it | **14–30 ms** |
| UI round trip of a drop (incl. local DRC) | 37 ms |
| render cache: cold build + draw / after one footprint changes | 27 ms / **2.4 ms** |

The render cache keeps one `Path2D` per footprint and merges them with `addPath`. Building a
single `Path2D` of all 4.8k pads took ~217 ms (superlinear) and stalled the UI on every edit.

### Verification

- `client/web_e2e.py`: two WebSocket clients plus an MCP agent covering snapshot, move → ack +
  DRC, fan-out to the other browser, agent edit pushed to both, rotation propagation,
  unknown ref, malformed frame, resync, 403 for a foreign Origin, 404 on other paths. All pass.
- `client/browser_check.py` (Playwright + headless Chromium in the venv): real mouse drag with
  grid snap, DRC panel, agent edit flashing in the view, keyboard rotate, no console errors,
  plus screenshots. All pass.

### Known limits / next

- No ratsnest lines in the view yet. Routing ("拉線") and track editing are not implemented;
  only footprint move/rotate.
- Zones are drawn as outlines, not fills (fills can be MBs and go stale until refill).
- Polling at 50 ms (≤ 50 ms extra latency for external IPC clients; in-process MCP and
  browser edits trigger an immediate poll). An NNG pub socket would make it push-based.
- Concurrent edits are last-writer-wins per move. The daemon serialises them; there is no
  locking or "someone else is dragging this" indicator yet.

## PCB editing safety and display (2026-11-06)

| Feature | Daemon / MCP | Web view |
|---|---|---|
| **Save** | `save_board` (upstream SaveDocument) | Save button, `Ctrl+S`, unsaved marker `Save •` |
| **Undo / Redo** | KiCadD history (before/after footprint states, 200 deep); `undo` / `redo` tools | buttons with the edit's name, `Ctrl+Z` / `Ctrl+Y` / `Ctrl+Shift+Z`; state synced across browsers and agent |
| **Ratsnest** | `GetRatsnest {flush}` (no-flush reader added upstream) | layer toggle; follows a dragged footprint; deferred large nets fill in 400 ms after edits stop |
| **Copper fill** | `GetZoneFills`; `refill_zones` tool | layer toggle (default on), fetched after the snapshot, per-zone refresh; Refill zones button |
| **Full DRC** | `run_drc` tool (upstream DRC task + readable handles, filters) | Run full DRC: summary, list, markers, click to zoom |

Undo covers KiCadD edits (footprint move/rotate from MCP or the web), not edits made with
other API commands, and not zone refills. The history resets when another board is opened.
Headless KiCad commits keep no undo list of their own.

Verification: `client/history_e2e.py` (19 checks, including save and reload from disk),
`browser_check.py` (Undo/Redo buttons and shortcuts), `mcp_e2e.py` (14 tools). `run_drc`
reports exactly upstream's non-excluded markers (Jetson: 317 = 317).

## Layout closure: flip, add, delete, edge DRC (2026-11-06)

| Feature | Daemon / MCP | Web view |
|---|---|---|
| **Flip** | `MoveDelta.flip`; `move_footprints {flip}` — upstream `FOOTPRINT::Flip` around the footprint's own anchor, left-right: padstacks, silk, fab, courtyard, mask/paste swap sides, geometry mirrored | `F` on the selection |
| **Delete** | `DeleteFootprints`; `delete_footprints` — one commit, `BOARD::Remove` takes the pads out of connectivity; the removed footprint is owned by the history (headless commits keep no undo list), detached: no parent, nets kept by name | `Del` / `Backspace` |
| **Add** | `AddFootprint`; `add_footprint {footprint: "Lib:Name" \| like: "C12", ref: "C?", x, y, rotate, back, value, nets: {pad: net}}` | `A` / ＋ Add: at the cursor, `Lib:Name` or a ref to copy |
| **Edge DRC** | local DRC: `DT_EDGE_CLEARANCE`, `DT_COPPER_OUTSIDE_BOARD`, in every move/flip/add result | listed with the local check |

Footprints for `add_footprint` come from the project/global footprint library table, then
`KICADD_FOOTPRINT_DIRS` (colon separated directories of `Nickname.pretty/`), then
`/usr/share/kicad/footprints` (Debian package `kicad-footprints`), then a footprint already on
the board with the same lib_id. Nets that don't exist are created and reported. `ref` ending
in `?` takes the next free number. Undo/redo of adds and deletes restore the same KIIDs and pad
nets, so earlier history entries (moves) still apply.

Edge DRC follows `DRC_TEST_PROVIDER_EDGE_CLEARANCE`: Edge.Cuts strokes at width 0, rectangles
and polygons split into sides, one report per item, castellated and edge-connector pads
exempt. A headless board has no cached outline until something builds it; local DRC builds it
once per outline generation. Cost: +0.1–0.8 ms per footprint; the first check after the
outline changes also triangulates it (~16 ms on Jetson).

Verification: `client/layout_e2e.py` (58 checks) and `client/browser_layout.py` (F / Del / A / Ctrl+Z in Chromium). Flip mirrors pads and courtyard exactly,
round-trips and undoes to identical geometry, and the saved file has the part on B.Cu with
B.SilkS / B.Fab / B.CrtYd. After every delete / add / undo / redo `VerifyConnectivity`
(incremental vs full rebuild) is empty. 24 footprints pushed over / off the Jetson edge:
local edge DRC reports exactly the pads full DRC reports (41 = 41); unedited RoyalBlue54L
board: 28 = 28. `verify_incremental.py` part B (12 random moves, all local DRC types incl. edge)
matches full DRC exactly (seeds 7 / 3: 47 = 47, 79 = 79); run part B on a fresh board, since
after part A's 60 random moves full DRC hits its per-type error limits (199 / 499).

## Silkscreen / Fab, multi-select, faster local DRC (2026-11-06)

**Silkscreen and Fab in the 2D view.** The daemon flattens each footprint's silk / fab
graphics and visible text (KiCad's own `GetEffectiveShape`, so text is KiCad's stroke font)
into polylines and polygons (`render.Graphic`), joining consecutive segments; board-level
artwork comes too. The snapshot leaves them out (`GetRenderSnapshot.skip_art`): the page
fetches each layer the first time it is shown (`GetArt` / `{"t":"art"}`), like copper fills.
Edited footprints carry their graphics in the delta. Layers F.SilkS, B.SilkS (on by default),
F.Fab, B.Fab (off: Fab is dense, e.g. Antmicro parts carry "License"/"Author" text).
Jetson: silk ~7k graphics, fab ~89k / 600k points (fetched in ~0.5 s); merging them into the
per-footprint path caches adds ~0.4 ms to a rebuild.

**Multi-select.** Shift/Ctrl+click toggles parts; dragging on empty board draws a box (left to
right: enclosed parts, right to left: touched parts). Dragging any selected part moves all of
them; R / F / Del / arrows act on the selection; several parts rotate and flip as a group
around their common centre (`MoveDelta.group_pivot`, MCP `move_footprints {pivot: "group"}`),
one undo step. Hit testing uses the courtyard, so a mechanical outline (no pads, no
courtyard, e.g. an M.2 card) is only picked at its edge and the board inside stays selectable.

**Local DRC on large parts.** The moved footprint's pads go into a grid; candidate tracks come
from the connectivity R-tree (`CN_LIST::QueryArea`, a small upstream helper) with its cached
boxes; no LSET allocation per pair; rules are evaluated only for shapes within the worst
CLEARANCE / HOLE_CLEARANCE of any rule. `KICADD_DRC_PROFILE=1` prints phase timings.

| part | pads | before | after |
|---|---|---|---|
| J1 | 699 | 183 ms | 12.5 ms |
| J18 | 564 | 51 ms | 6.2 ms |
| U21 | 101 | 5.7 ms | 3.2 ms |
| U78 | 24 | 1.75 ms | 0.6 ms |
| C100 | 2 | 1.25 ms | 0.2 ms |

Results unchanged: local == full DRC for J1 (238), J1+J18+U21+U30 (510), J18+J1 (263) and
random parts (47, 79) (`KICADD_TEST_REFS=J1 verify_incremental.py SOCK 0 SEED B`).

Verification: `client/browser_multiselect.py` (selection, group drag / rotate / flip / delete,
undo, silk follows the parts), plus every earlier suite.

## M1: trimmed build (2026-11-06)

Three switches in the upstream patch (top-level `CMakeLists.txt`), all `OFF` by default so a
normal build is unchanged:

| switch | effect |
|---|---|
| `KICADD_NO_OCC` | no OpenCASCADE: `pcbnew/exporters/step` + `u3d` and the STEP export dialog are not built; `kicad-cli pcb export 3d` (STEP, STEPZ, BREP, XAO, GLB, PLY, STL, U3D, 3D PDF) reports "not available"; the 3D model importer loads VRML / X3D only; the footprint panel's "export extruded body" is disabled |
| `KICADD_NO_SPICE` | no ngspice: eeschema builds without the simulator. `eeschema/CMakeLists.txt` filters out the ngspice backend, simulator frame, plot/tab widgets, tuners, probe/sim dialogs and `SIMULATOR_CONTROL`; the call sites (frame factory, probe/tune tools, *Inspect → Simulator*, toolbar button) are `#ifdef`'d out; `SIMULATOR::CreateInstance()` is a static stub returning `nullptr` (IBIS model generation then reports "no simulator"). The SPICE **models** stay (symbol `Sim.*` fields, the model dialog, SPICE netlist export) since they are schematic data, not simulation |
| `KICADD_NO_PYTHON` | no Python interpreter at configure time or run time: Python API plugins are skipped, no interpreter lookup, no virtualenvs; executable plugins still load. SWIG bindings are already gone upstream |

```sh
cmake -S kicad -B build-lean -G Ninja -DCMAKE_BUILD_TYPE=Release -DKICADD_DIR=$PWD/KiCadD \
      -DKICADD_NO_OCC=ON -DKICADD_NO_SPICE=ON -DKICADD_NO_PYTHON=ON -DKICAD_BUILD_QA_TESTS=OFF
ninja -C build-lean kicad-cli pcbnew_kiface eeschema_kiface eeschema kicadd-mcp kicad_3d_import
KICADD_BUILD=$PWD/build-lean KiCadD/client/kicadd_up.sh board.kicad_pcb 8765
```

Measured (Release, Jetson board, `kicad-cli api-server`):

| | full | lean |
|---|---|---|
| OCC libraries linked by `_pcbnew.kiface` | 31 | **0** |
| `_pcbnew.kiface` dependency closure (ldd) | 191 libs, 180 MB | **148 libs, 122 MB** |
| `_pcbnew.kiface` itself | 71.4 MB | 70.5 MB |
| shared libraries mapped at run time | 191 | **148** |
| RSS with the board loaded | 828 MB | 810 MB |
| ready (process start → board answers) | 1.50 s | 1.48 s |
| `kicad-cli` process start | ~63 ms | ~63 ms |

What this shows: the dependency footprint (what must be shipped and installed) drops by a
third, but start-up time doesn't move: the process starts in ~60 ms either way and the 1.5 s
is parsing an 81 MB board. Binary size is pcbnew's own code, not its dependencies.

Verified on the lean build: `layout_e2e`, `history_e2e`, `web_e2e`, `mcp_e2e`,
`browser_multiselect`, `browser_layout`, local == full DRC (J1+J18+U21+U30 510, random 79).
All symbols resolve at load (`dlopen` with `RTLD_NOW`) for both `_pcbnew.kiface` and
`_eeschema.kiface`; no object in the lean tree has an `ngspice/` header dependency
(`ninja -t deps`), and the lean `_eeschema.kiface` has 0 `SIMULATOR_FRAME` symbols (full: 151).

`client/smoke.py` (standard library only; Linux build tree or Windows install) checks the build
end to end: `kicad-cli version`, DRC on `demos/pic_programmer`, a SPICE netlist from
`demos/simulation/rectifier` (eeschema + SPICE models without ngspice), and the API server
answering `board_summary` through `kicadd-mcp --stdio`. Passes on the full and the lean build.

## M2: desktop co-pilot (2026-11-09)

The agent edits the board **open in the desktop editor** (pcbnew), live, next to the user. Same
board, same undo stack, same canvas; the user keeps routing (push-and-shove, diff pairs, length
tuning) while the agent places.

```
Claude Desktop / Cursor / Claude Code
   │  MCP over stdio
kicadd-mcp --stdio            (no --socket: finds the editor by itself)
   │  protobuf over NNG: <temp>/kicad/api.sock (Windows: a named pipe of that name)
pcbnew (KiCadD build) ── PCB_EDIT_FRAME ── KICADD_HANDLER_PCB + upstream API_HANDLER_PCB
```

MCP client config (Claude Desktop `claude_desktop_config.json`, Cursor `mcp.json`):

```json
{ "mcpServers": { "kicadd": { "command": "/path/to/kicadd-mcp", "args": ["--stdio"] } } }
```

Claude Code: `claude mcp add kicadd -- /path/to/kicadd-mcp --stdio`. The order does not
matter: with no editor open a tool call fails within 5 s ("is KiCadD running?"), and the next
call after pcbnew opens a board goes through (NNG redials in the background).

What changed:

- **Handler in the editor** (`pcb_edit_frame.*`, under `#ifdef KICADD`): `PCB_EDIT_FRAME`
  registers `KICADD_HANDLER_PCB` on `CreatePcbFrameContext( this )`, next to upstream's handler.
  Commits use the frame's tool manager, so they land on the editor's undo stack, update the
  view and the ratsnest. The canvas is repainted after each agent commit (an API request is no
  tool event, nothing else repaints it), and the status bar says what the agent did
  ("Agent: move U3 +0.00,-10.00 mm"); the same text is the Undo menu entry.
- **API server on by default**: the editor starts it even with the preference off (it is the
  co-pilot's transport); `KICADD_NO_API=1` opts out. Socket: KiCad's standard
  `<temp>/kicad/api.sock`, which is also `kicadd-mcp`'s default now.
- **Busy**: edits (move/flip/rotate, add, delete, undo/redo, ratsnest flush, connectivity check)
  are refused with `AS_BUSY` while the user is in an interactive operation (router, drag, a
  point edit, a modal dialog; upstream's `CanAcceptApiCommands`). kicadd-mcp retries for 10 s,
  then tells the agent the user is busy and nothing was applied. Reads still answer.
- **Board swap**: File → Open replaces (deletes) the board; `PCB_EDIT_FRAME::SetBoard` calls
  `DetachBoard()` first (drops the change feed's listener and the agent history), the feed
  re-attaches on the next request.
- **Agent undo/redo never overwrites the user**: a footprint changed since the agent's edit (by
  the user, or anyone) is left alone and reported (`did not undo "move U3 …": U3 (changed
  since; left as is)`). The user's Ctrl+Z / Ctrl+Y work on agent edits like on their own.
- **Ownership of deleted footprints**: with an editor, `BOARD_COMMIT::Push` hands a removed
  footprint to the undo list (Ctrl+Z puts that object back), so the agent history keeps a
  copy; headless it keeps the original as before.
- kicadd-mcp waits at most 5 s for a connection (the reply timeout stays 120 s, for full DRC).
- Commit messages are the history labels ("Agent: …") instead of "KiCadD MoveDelta".
- The STEP/GLB export menu entry is hidden without OpenCASCADE (left over from M1).

Verification: `client/desktop_e2e.py --build build-lean --demos kicad/demos --work DIR` runs the
real editor under Xvfb (xdotool for the user's keys, screenshots in DIR), 13 checks: API server
up with no preference set, agent move → canvas + status bar, user Ctrl+Z, agent undo after a user
change left alone, edits refused while the router is active and applied after Escape, agent
delete → user Ctrl+Z / Ctrl+Y → agent undo, clean exit (no double free). The headless suites
(`layout_e2e`, `history_e2e`, `web_e2e`, `mcp_e2e`, `smoke.py`) still pass.

Run on real Windows by the user (2026-11-09): `board_summary` answers from the editor. KiCadD
requests are served while the **PCB Editor** window is open; the `kicad.exe` project window alone
answers only the common API (kicadd-mcp says so). kicadd-mcp finds the socket with wx's temp-dir
rules (TMPDIR, TMP, TEMP, then GetTempPath).

Exit crash fixed later (M4a work): pcbnew aborted on exit in about one run in three
("corrupted double-linked list"), with or without the agent. valgrind: upstream
`TEXT_EVAL_VCS` keeps its context path in a `thread_local wxString`, destroyed before the static
`PGM_BASE` whose `~SETTINGS_MANAGER` then assigns to it. The patch keeps it behind a never-freed
pointer; 8/8 desktop runs exit 0 since (`desktop_e2e.py --upto N --wrap "valgrind ..."` bisects).

Not yet: a co-pilot panel in the editor (agent activity log, pause switch); for now the status
bar and the Undo menu show it.

## M4a: LCSC part number → footprint (2026-11-09)

An LCSC number is enough to place a part: `add_footprint lcsc="C8734"` (or `lcsc_fetch` to look
first) fetches the part, converts its footprint to KiCad, saves it to the project library and
places it, as one undoable edit. Headless and in the desktop editor alike.

```
lcsc_fetch {"lcsc": "C8734"}
C8734 STM32F103C8T6: footprint LQFP-48_L7.0-W7.0-P0.50-LS9.0-BL
  saved as LCSC:LQFP-48_L7.0-W7.0-P0.50-LS9.0-BL (<project>/lcsc.pretty/...kicad_mod); LCSC library added to the project fp-lib-table
  fetched, courtyard 10.55x10.55 mm, 48 pads (SMD)
  pads (number@x,y mm): 1@-2.75,4.25 2@-2.25,4.25 ...
  Source: JLCEDA/EasyEDA Official Library (https://lceda.cn/, https://easyeda.com)
```

How (`src/lcsc/kicadd_lcsc.cpp`, handler `FetchLcsc` and `AddFootprint.lcsc`):

- **Source:** the JLCEDA/EasyEDA component API (`easyeda.com/api/products/<C>/components`), the
  data behind the LCSC catalogue, through KiCad's curl wrapper.
- **Conversion:** KiCad's own EasyEDA Standard importer (`pcbnew/pcb_io/easyeda`, GPL like
  KiCad); no third-party converter code (easyeda2kicad is AGPL). KiCadD then tidies the result:
  - solid regions on paste/mask (EasyEDA's stencil and mask openings) become filled shapes;
    pads that EasyEDA gives a −100 mm paste margin for that reason lose their paste layer
    instead (same output, no DRC "questionable padstack")
  - component-shape → F.Fab body outline, polarity mark → F.Fab, lead shapes dropped
  - courtyard = pads + body + 0.25 mm, on a 0.01 mm grid
  - no STEP model is referenced (no OpenCASCADE); the EasyEDA 3D model id stays in a field
  - fields: `LCSC` = C number (for JLC BOM/CPL), Datasheet; the description names the source
- **Orientation:** kept as EasyEDA draws it (e.g. LQFP pin 1 bottom-left, the "-BL" in the
  name), which is what JLC assembly rotations are based on.
- **Project library:** `<project>/lcsc.pretty`, nickname `LCSC`, added once to the project
  `fp-lib-table` as `${KIPRJMOD}/lcsc.pretty`, so the project carries its parts and
  Update PCB from Schematic finds `LCSC:...`.
- **Cache:** `KICADD_LCSC_CACHE` or `<KiCad user cache>/kicadd/lcsc/<C>.json` (the raw answer).
  A cached part never touches the network unless `refresh`; when the network fails the cache is
  used with a note; `KICADD_LCSC_OFFLINE=1` is cache-only.
- **Rate limit:** easyeda.com's CDN answers HTTP 403 for a while after a burst (~30 requests in
  a few minutes from one address). Requests are spaced ≥ 1.5 s and the error says what happened.
- The fetch runs on the editor's main thread (about a second, once per part).

Licensing: the EasyEDA data carries a notice asking for its source to be named (done in every
footprint's description and the library description) and grants commercial use "when used in
JLCEDA/EasyEDA". Fetching on demand for your own boards is the same use easyeda2kicad and others
make; redistributing a bundle of converted parts would be a different question, so KiCadD ships
none and CI does not fetch.

Verification: `client/lcsc_e2e.py` (13 parts: 0603/0805 R/C, tantalum, SOD-123F, SOT-23, SOT-223,
LQFP-48, QFN-56 + EP, two USB-C with slots and polygon pads, 1x40 header) compares every pad of
the written `.kicad_mod` with the raw EasyEDA PAD/HOLE records parsed on its own (position, size,
drill, SMD/THT within 2 µm), checks courtyard, attribution, no STEP, nothing left on User layers,
places each part and undoes it, then the fp-lib-table row, the cache, unknown/malformed numbers.
All pass. Full DRC on a board with all 13: only the C2765186 USB-C's locating holes sit
0.17–0.21 mm from its outer pads (as designed by the part's land pattern). `desktop_e2e.py` with
`KICADD_LCSC_CACHE` set adds an editor step (agent places C25804, user Ctrl+Z). `smoke.py` (CI)
checks the offline path only.

## M4b: LCSC symbols (2026-11-10)

`lcsc_fetch` (and `add_footprint lcsc=`) now saves the part's schematic symbol too, so the
schematic side has it when it gets there (M5) and a human can place it from the symbol chooser:

```
  symbol LCSC:STM32F103C8T6 (<project>/lcsc.kicad_sym), reference U, 48 pins; LCSC library added to the project sym-lib-table
```

- **Where it runs:** symbols are eeschema code and `lcsc_fetch` runs in pcbnew (the server, or
  the PCB Editor). The patch adds a kiface export, `KIFACE_KICADD_LCSC_SYMBOL`
  (`include/kiface_ids.h`, `kiface_services.h`, `eeschema/eeschema.cpp`), the same mechanism
  KiCad uses for the schematic netlist; pcbnew loads `_eeschema.kiface` through its KIWAY on the
  first fetch. Both sides exchange a small JSON request/answer. If eeschema can't be loaded, the
  footprint is still saved and the note says why the symbol wasn't.
- **Conversion:** `src/sch/kicadd_lcsc_sym.cpp` feeds the cached answer to KiCad's EasyEDA
  Standard symbol parser (`eeschema/sch_io/easyeda`). Multi-unit parts (EasyEDA `subparts`)
  become one symbol with a unit per subpart.
- **Fields:** Footprint = the footprint's `LCSC:<package>`; `LCSC` = C number; Datasheet;
  Description with the source named and a `Source` field; Manufacturer / Manufacturer Part /
  Supplier Part from EasyEDA; Reference prefix without "?" ("U", "R", "USBC" ...); Reference
  above the body and Value below (the parser left both at the origin).
- **Library:** `<project>/lcsc.kicad_sym`, nickname `LCSC`, added once to the project
  `sym-lib-table`. Symbol name = part title; a different part with the same title gets
  `_<C number>` appended instead of overwriting it.
- **Check:** the answer lists symbol pins without a pad and pads without a pin (a WARNING for
  the former).

Verification: `lcsc_e2e.py` now also checks, for all 13 parts, that the symbol's pin numbers
equal the EasyEDA symbol's P records and the footprint's numbered pads, the Footprint field, the
LCSC field, the attribution, the reference prefix, and the sym-lib-table row (252 checks, PASS).
`desktop_e2e.py` step 5b saves a symbol from inside the PCB Editor. Multi-unit conversion was
checked with a synthetic two-unit entry only (none of the 13 parts, nor LM358DR2G, has
subparts on EasyEDA).

## M4c (part 1): stock and price in `lcsc_fetch` (2026-11-10)

The EasyEDA component answer already carries the catalogue data, so `lcsc_fetch` reports it at
no extra request:

```
  LCSC stock 10693, US$2.398 each (min 1); JLC assembly: yes (Extended Part) -- as of 2026-11-09 (cached; refresh=true for today's)
```

Stock, unit price at the minimum quantity, JLC assembly availability (`SMT` + `jlcOnSale`) and
Basic/Extended (the symbol's "JLCPCB Part Class"). The date is when the answer was fetched:
cached parts show their cache date, `refresh` gets today's. Some parts (e.g. C2040 RP2040) come
without LCSC stock data and show `?`. `lcsc_e2e.py` checks the reported stock and JLC flag
against the raw answer.

Not yet: keyword search (`lcsc_search`): to use the official JLCPCB Components API with each
user's own key (applied for; its auth/endpoints are only documented in the developer portal);
3D models (EasyEDA OBJ → VRML).

## M4d: "Add LCSC Part" in the editors (2026-11-10)

The human gets the same thing the agent has, from the Place menu:

- **PCB Editor → Place → Add LCSC Part...**: enter a C number; the part is fetched (cache
  first), footprint and symbol go to the project's LCSC libraries, and the footprint is handed
  to KiCad's own footprint placement tool: it follows the cursor (rotate/flip keys work), a click
  places it, Esc takes it back, Ctrl+Z undoes it. The reference is the symbol's prefix + the
  next free number (U7). The infobar shows stock, price, JLC Basic/Extended and the data date.
  (`src/pcb/kicadd_lcsc_tool.cpp`, the same insert-then-place hand-over as the footprint
  browser's "Insert Footprint".)
- **Schematic Editor → Place → Add LCSC Symbol...**: same prompt; the symbol is placed with
  KiCad's symbol placement (annotated, Footprint field = `LCSC:<package>`), so Update PCB from
  Schematic later finds the footprint. Fetching is board code, so pcbnew exports
  `KIFACE_KICADD_LCSC_FETCH` and eeschema calls it, the reverse of M4b
  (`src/sch/kicadd_lcsc_sch_tool.cpp`).
- Every save now reloads the LCSC library entry in the library manager, so an editor that
  already has `lcsc.pretty` / `lcsc.kicad_sym` open sees the new part at once.

Verification: `desktop_e2e.py` step 5c drives the PCB Editor menu under Xvfb (Place > Add LCSC
Part..., C8734, click, Ctrl+Z) and checks through the agent that U7 appeared and went again
(PASS). The schematic side was checked by hand under Xvfb: C5446 placed as U7 with
`LCSC:SOT-23-3_L2.9-W1.6-P1.90-LS2.8-BR`, saved, `lib_id "LCSC:XC6206P332MR"` in the file; a
second part in the same session (C25804 → R22) came from the refreshed library.

## M5a: the agent draws the schematic (2026-11-10)

The headless server now holds the whole project: `kicad-cli api-server` given a board (or a
`.kicad_pro`) also opens the `.kicad_sch` next to it, and `KICADD_HANDLER_SCH` (eeschema
kiface, next to KiCad's own schematic handler) gives the agent eight tools:

| tool | |
|---|---|
| `sch_summary` | parts (ref, value, symbol, footprint, position), nets, unconnected pins; `with_pins` |
| `sch_add_part` | `lib_id` ("Device:R") or `lcsc` ("C6186", fetched like `lcsc_fetch`); `ref` "R?" numbered; value / footprint override; x/y or the next free spot; rotation; unit |
| `sch_part` | one part, every pin: number, name, type, side, position, net |
| `sch_connect` | `{"nets": {"GND": ["U1.1", "C1.2"], "+3V3": ["U1.VOUT"]}}`; "NC" = no-connect flag |
| `sch_disconnect` | pins off their nets |
| `sch_netlist` | nets with "REF.PIN" members, unconnected pins |
| `sch_delete` | parts, with their stubs and labels |
| `sch_save` | |

- **Connections without routing:** each pin gets a 2.54 mm wire stub away from the body and a
  net label at its end (text pointing outward; global labels with `global`). The agent names
  every net and never draws wires; the result is an ordinary, readable KiCad schematic.
  A pin already on another net is refused (disconnect first); the same net again is a no-op;
  a stub end that would land on something else is pushed further out.
- **Placement:** parts without x/y go to the first free slot on the sheet (scanning rows, body +
  12.7 mm / 7.62 mm clearance for stubs and labels); explicit positions snap to the 1.27 mm grid.
- **Libraries:** headless, nothing loads symbol libraries in the background, so the one asked
  for is loaded on the spot (the LCSC one reloaded after pcbnew has just written a part).
- Net names are KiCad's (`/+3V3` for a label "+3V3" on the root sheet), the same names the board
  will get. A pin alone is reported as unconnected, not as its `unconnected-(...)` net.

Verification: `client/m5_e2e.py` builds a blank project (empty schematic, 60 x 40 mm board),
starts its own server, places 4 LCSC parts and a `Device:R` (value, LCSC footprint, rotation),
connects a 3.3 V regulator circuit by net name and checks the netlist pin by pin, refusals, NC,
disconnect, delete (labels go with the part), then saves, restarts and finds the same netlist
(PASS). Rendered with `kicad-cli sch export svg`: stubs and labels as intended.

## M5b + M5c: schematic to placed board, headless (2026-11-10)

```
sch_add_part / sch_connect ...   -> the schematic
sync_pcb                         -> 5 footprint(s) added: U1 R1 R2 C1 C2; board now 5 footprints, 5 nets
auto_place                       -> placed 5 part(s); wire length (half-perimeter) 43.9 -> 25.04 mm
run_drc                          -> errors: unconnected_items 7   (nothing routed yet: the human's turn)
```

**`sync_pcb`** (Update PCB from Schematic): saves the schematic, gets its netlist from eeschema's
export (`KIFACE_NETLIST_SCHEMATIC`), and runs KiCad's own netlist updater exactly as
`ImportNetlist` does (match by symbol UUID): new footprints from each symbol's Footprint field,
nets on the pads, changed values. `dry_run`, `delete_extra`, `update_footprints`. The report
keeps only what isn't routine. New footprints land near the origin, outside the board, until
placed.

**`auto_place`** (`src/pcb/kicadd_autoplace.cpp`, a plain model with no BOARD in it):

1. *Global:* parts off the board are pulled to the weighted centre of the pins they connect to
   (clique weights 1/(k-1); nets on more than 30 % of the parts, typically GND and the main
   supply, are left out so everything doesn't collapse into one point). Small passives are also
   pulled to the nearest pin of the biggest part sharing a non-ground net with them, so
   decoupling caps go to their supply pin and pull-ups to their signal. Parts already on the
   board keep their place as the target, so `all` improves a layout instead of starting over.
2. *Legal:* big parts first, each to the free spot nearest its target (square rings on a grid of
   0.1 to 0.2 mm), in its rotation or, failing that, the other three. Footprint areas
   (courtyard + silkscreen) stay `spacing` (0.25 mm) apart and `edge` (0.5 mm) inside the
   Edge.Cuts outline; pads stay clear of copper drawings/text, tracks, vias and footprint
   keep-outs (silk may go over board text). Parts on no net (mounting holes, logos) go last, to
   the corners and then the middles of the edges.
3. *Refine:* each part tries the legal spot nearest its connection centre in all four
   rotations, then same-size parts try swapping; kept only if the wire length goes down.
   Unanchored groups are centred on the board.
4. Four starts (spiral phase, order by size or by connectivity) run in parallel threads; the
   one placing the most parts with the shortest wire length wins. The result is one undoable
   edit in the agent's history.

Locked parts, parts on the back and parts not at a right angle are kept where they are and
named; `fixed` keeps more (place connectors first, then the rest).

Measured (`client/autoplace_bench.py`, KiCad's pic_programmer demo, tracks stripped, all 62
movable parts moved off the board): **10 s, half-perimeter wire length 1584 mm against the
human layout's 1489 mm (+6 %)**, every part placed, full DRC: no courtyard, clearance, hole or
silkscreen errors (only the 125 unrouted connections). The first versions taught what matters:
silkscreen in the footprint area (20 silk_clearance errors otherwise), copper obstacles checked
against pads only (otherwise the 40-pin ZIF socket found no room under the board's copper
text), mounting holes to the corners, and several starts, since one start can land 15 % worse.

Verification: `m5_e2e.py` continues from the drawn schematic: `sync_pcb` (dry run changes
nothing; 5 footprints with every net pad by pad; a second sync adds nothing), `auto_place` (all
inside the outline, wire length down, DRC only unrouted, both caps within 8 mm of the regulator,
undo takes it back), save. PASS, together with mcp_e2e (25 tools), layout, history, lcsc,
desktop and smoke.

Not yet (at the time): the schematic tools in the desktop Schematic Editor (see M5d), hierarchical sheets, placing on the back side,
keep-together groups / placement rules from the agent, routing.

### auto_place: functional blocks, two sides, speed (2026-11-10)

**Blocks.** `sch_add_part` takes `block` ("LDO", "USB"), saved as a hidden `Block` field that
`sync_pcb` carries to the footprint. `auto_place` keeps each block together: blocks from
`groups` (`{"LDO": ["U2", "C3"]}`), else the footprints' Block field; `groups: "sheets"` uses
the schematic sheets, `false` none. Each part is also pulled to the centre of the rest of its
block, in all three steps, with `group_weight` (default 3; 1 is like one two-pin net). The
answer says how mixed the blocks are: parts whose nearest neighbour (courtyard gap, same side)
belongs to another block, before and after.

Measured on four KiCad demos with the sheets as blocks (all front parts moved off the board,
connectors, mounting holes, switches and logos kept where the human put them on cm5_minima;
wire length is half-perimeter, mm; "mixed" as above):

| board (front parts) | human | no blocks | regions | soft pull, weight 1 | weight 3 |
|---|---|---|---|---|---|
| pic_programmer (62) | 1489, mixed 6 | 1385-1731, mixed 11-12 | 1993, mixed 19 | 1985-2106, mixed 8-10 | 1824-1879, mixed 2-5 |
| kit-dev-coldfire (146) | 7931, mixed 18 | 7091-7496, mixed 65-69 | 10087-10522, mixed 37-49 | 7237-8096, mixed 37-48 | 8300-8719, mixed 21-37 |
| cm5_minima (54) | 2720, mixed 32 | 2976 | 2976, mixed 43 | 2979, mixed 48 | |
| video (86) | 30912, mixed 26 | 58264, mixed 57 | 52463, mixed 23 | 58005, mixed 56 | |

What that says: keeping blocks together costs wire length (here 10-35 %), it does not buy it.
Without blocks the placer is already at or below the human layout's wire length on two boards
(coldfire 9 % shorter, pic_programmer 7 % shorter on one of three seeds); the remaining gap is
mostly how a start lands (the same board spreads 1385-1731 over seeds), not mixed blocks. The
sheets are not the blocks a layout keeps apart either: pic_programmer's second sheet is its 7
sockets, wired to everything. So blocks are opt-in (the agent says which parts belong together)
and soft. The first version gave each block an exclusive region (slicing floorplan, regions
placed by their connections): the most expensive and, on pic_programmer, even more mixed; it
was dropped.

**Two sides.** Front and back no longer share room: a part's courtyard only conflicts with the
same side's, through-hole pads count on both (no body over pins on the other side), and holes
keep the hole clearance from every pad (the board's worst `hole_clearance` rule and the pads'
own overrides: cm5_minima's CM5 connector holes ask for 1.5-1.7 mm). Before, the 103 back-side
parts of video and the CM5 connectors filled the front.

**Speed.** The legality test looked at every placed part; a 4 mm bucket grid of the placed
parts makes it look at the neighbours only (same results, 6-8x faster: coldfire 97 s -> 13 s,
cm5_minima > 120 s -> 3 s), and refinement no longer searches the whole board for a spot
farther away than the part already is. Eight starts instead of four (16 threads here).

**Bottom side.** Opt-in, since two-sided assembly costs a second stencil and setup:
`back_decaps: true` lets decoupling caps (two pads, one on ground, tied to an IC pin) go to the
bottom, under their pin, where the IC's body doesn't block them; `back: ["C*", "R12"]` lets any
listed SMD part go there (through-hole parts stay on their side and are named). Such a part
carries its shape on both sides (taken from a flipped copy, with the same flip that applies
it); legalisation and refinement try both sides, and the bottom has to win by 0.5 mm. Copper
obstacles count on their own side (vias and inner layers for through-hole pads only). Parts
already on the bottom can now be placed too (they stay there). `measure_only` reports the
numbers for the parts as they are, moving nothing (the bench measures the human layout so).

| board | front only | `back_decaps` | `back: ["C*", "R*"]` |
|---|---|---|---|
| kit-dev-coldfire | 7237 mm, passives 26.5 mm from their IC pin (human 35.6) | 7027 mm, 19.5 mm, 33 caps on the bottom | 6100 mm, 11.2 mm, 79 parts on the bottom |
| cm5_minima | 2976 mm, 13.6 mm (human 24.4) | 2954 mm, 10.8 mm, 11 on the bottom | |
| video | 57647 mm, 78.1 mm | 57662 mm, 75.2 mm, 5 on the bottom | |

Every run: no DRC errors the human layout doesn't already have. pic_programmer is through-hole
almost throughout: nothing to flip. `m5_e2e.py`: the regulator's two caps go under it (pad to
pin 3.41 -> 1.59 mm), U1 stays on top, DRC only unrouted, undo puts them back on top.

Bench: `autoplace_bench.py --sheets --group-weight W --fix J,H --no-groups --back-decaps --back C*` (the offset off the
board now follows the board's width; only DRC errors the human layout doesn't already have
count). `m5_e2e.py` gives U1 C1 C2 block LDO and R1 R2 block LED: saved as Block fields,
`auto_place` reports 2 blocks from the Block field. PASS, with mcp_e2e and smoke.

## M5d: the schematic tools in the desktop Schematic Editor (2026-11-10)

The `sch_*` tools now work in the open Schematic Editor too, the way the board tools work in the
PCB Editor: the agent's edits are the editor's own commits (`Agent: add R22`, `Agent: connect 2
pins` on the undo list, the canvas repainted, the status bar naming the edit), so the user's
Ctrl+Z / Ctrl+Y take them back and forth. While the user is in an interactive tool (drawing a
wire, moving, a dialog) edits are refused as busy and nothing changes. The Schematic Editor
registers `KICADD_HANDLER_SCH` on its frame (`CreateSchFrameContext`) and starts the API server
if nothing has; it deregisters on close and in its destructor.

In the KiCad project manager both editors live in one process, on one API server, so one
kicadd-mcp reaches both. `sync_pcb` there asks the open Schematic Editor for its netlist
(`MAIL_SCH_GET_NETLIST`, as Update PCB from Schematic does): unsaved edits come along and the
user's schematic file is not written. Headless it saves first and netlists the file, as before;
with the PCB Editor alone it uses the saved file. `sch_save` in the editor saves through the
editor (title and modified flags).

`client/desktop_sch_e2e.py` (Xvfb, the real project manager on pic_programmer): Ctrl+E, the agent
reads the editor's 69 parts, adds a resistor and connects it to VPP and a new net (the title
shows the schematic modified); the user's Ctrl+Z takes the connection back, a second the part;
with the wire tool active the agent's add is refused and nothing changes, after Escape it
applies; Ctrl+P, `sync_pcb` puts the new part on the PCB Editor's board on the right nets "from
the open Schematic Editor" while the `.kicad_sch` on disk stays byte for byte the same; Ctrl+Q,
don't save, exit code 0. PASS, together with m5_e2e (headless) and desktop_e2e (PCB Editor).

## M5e: hierarchical sheets (2026-11-10)

The agent builds multi-sheet designs the way it builds one sheet:

```
sch_add_sheet {"name": "Power"}                                  -> Power.kicad_sch, page 2
sch_add_part  {"lib_id": "Device:R", "sheet": "Power"}           -> R1 on /Power/
sch_connect   {"nets": {"VOUT": ["R1.2", "C1.1"], "VIN": ["R1.1"]},
               "ports": ["VOUT:output", "VIN:input"]}            -> hierarchical labels inside,
                                                                    sheet pins on Power's symbol
sch_connect   {"nets": {"+5V": ["Power.VOUT", "LED.VCC"]}}       -> on the root: sheet pins are
                                                                    wired like part pins
```

* `sch_add_sheet`: name (unique among its siblings), file (default `<name>.kicad_sch` next to
  the root; a new file only: an existing one, or one already in the schematic, is refused),
  parent (name or path), position (default the next free spot), size. One commit; the editor's
  hierarchy navigator follows.
* `sch_add_part sheet` puts the part on that sheet (annotated across the whole hierarchy).
* `sch_connect ports`: those nets become ports of the pins' sheet: a hierarchical label inside
  and, if missing, a sheet pin of the same name and shape on the sheet's symbol (inputs on the
  left, the rest on the right, 2.54 mm apart; the sheet grows when a side is full). A port on a
  root pin is refused. Other nets on a sub-sheet stay local (`/LED/LED_A`).
* A sheet pin is `SHEET.PIN` wherever a part pin is accepted (`sch_connect`, `sch_disconnect`).
* `sch_summary` lists the sheets: path, file, position, parts, and each pin with its direction,
  side and the net it has on the parent ("not connected on /" until wired there). Parts say
  which sheet they are on.
* `sch_delete` with a sheet's name removes it with everything on it (its file stays on disk).

One trap on the way: `SCH_COMMIT` turns adding an item whose parent item is a sheet into
modifying that sheet, so a sheet created with its parent sheet as parent item was never added.
It is created without one; appending it to the screen sets the parent.

Verification: `client/hier_e2e.py` (headless): two sheets with R/C and LED/R, ports, the root
wiring them with a cap: one `/+5V` across three sheets (R1.2 C1.1 R2.1), one `/GND`, `/VIN`
from the root into Power, `/LED/LED_A` local; disconnecting `Power.VOUT` splits the net,
reconnecting joins it; saved (Power.kicad_sch, LED.kicad_sch), restarted, same netlist;
`sync_pcb` puts all five parts on the board with the cross-sheet nets; `auto_place groups
"sheets"` sees three blocks; deleting LED leaves Power and three parts. KiCad's ERC on the saved
design: 0 violations. `desktop_sch_e2e.py` adds a sheet with a part in the open Schematic Editor
(the navigator shows "Agent (page 3)"), and the user's two Ctrl+Z take both away. PASS, with
m5_e2e, mcp_e2e (26 tools) and smoke.

Not supported: several instances of one sheet file (a channel used twice): adding a part to
such a sheet is noted ("the part is on every copy"), annotation per instance is not handled.

## M5f: placement rules from the agent (2026-11-10)

`auto_place rules` says what a designer would say before placing; refs may be patterns:

```
"rules": {
  "edge":     {"J1": "left", "P1": "left", "USB*": "any"},  // courtyard at that board edge
  "region":   {"U3": [73.6, 40.6, 129.7, 139.8]},          // courtyard inside, mm
  "rotation": {"J1": 270},                                 // only this rotation
  "near":     [{"refs": ["U4", "C4"], "max": 8}]           // pad centres within 8 mm
}
```

* edge, region and rotation are hard: a spot breaking them is not legal (a part that can't meet
  them is reported as having no room). Parts with an edge or region go first, so connectors
  frame the rest; their target is moved onto their edge (the nearest one for "any") or into
  their region before the free spot is searched for.
* near is kept by a strong pull (every mm over the limit costs like 10 mm of wire) and by trying
  the spot next to the partners in legalisation and refinement; what can't be met comes back as
  "rules not met: P2 U5: 11.6 mm apart (max 2.0)".
* Bad rules (a side that isn't one, an unknown ref, 45 degrees) are refused before anything moves.

`client/rules_e2e.py` (pic_programmer, tracks stripped, all front parts off the board): J1 and
P1 on the left edge (0.6 and 0.8 mm from it) at 270, U3 inside the left 35 % of the board, U4
and C4 7.5 mm apart, read back from the saved board's courtyards and pads; DRC: nothing the
human layout doesn't have; wire length 1620 mm (1712 without rules). P2 and U5 within 2 mm is
reported as not met. Without rules nothing changes (pic_programmer 1711.69 mm, coldfire 7236.76
mm, as before). PASS, with m5_e2e and mcp_e2e.

Not yet: connectors that overhang the edge (the DB9 in the human layout sticks 8.6 mm out): an
edge rule keeps the courtyard inside, flush with the edge.

## M7: desktop declutter (2026-11-10)

What a KiCadD user should not meet any more:

* **No first-run "KiCad Setup" wizard.** It was modal and appeared before anything else (the
  agent waited behind it). KiCadD applies the wizard's own defaults silently: settings as
  shipped, library tables (blank when no templates are installed: parts come per project from
  LCSC), API server on, no data collection.
* **No checks against KiCad's servers.** KiCad's update check and the package manager's
  background check are off by default and never run in the project manager, whatever an
  installed KiCad left in the shared config directory.
* **No Plugin and Content Manager** (launcher button and Tools menu entry): parts come from LCSC,
  not KiCad's package repositories.
* **No "External Plugins" menus** in the PCB and Schematic Editors: there is no Python; the
  agent talks to the API directly. (STEP export and the simulator were already hidden in M1.)
* **Help menu**: KiCad's "Get Involved" and "Donate" are gone (KiCadD is a fork); "Report Bug"
  opens a KiCadD GitHub issue.

`KICADD` is defined only on the files concerned (`set_property( SOURCE ... )`), so the rest of
common/ and the project manager keep their build cache: 36 build steps. Verified on a fresh config
directory under Xvfb: the project manager opens straight away (no wizard), `check_for_updates`
is false, no PCM launcher, the trimmed Help menu; desktop_e2e and desktop_sch_e2e pass.

## M3: Windows CI (2026-11-06)

`.github/workflows/windows.yml` builds KiCadD for Windows x64 on GitHub-hosted runners:

1. `ci/fetch_upstream.sh` checks out upstream at `patches/UPSTREAM_BASE` (shallow fetch by
   SHA, ~16 s) and applies `patches/*.patch`. Also usable locally for a clean tree.
2. vcpkg at the manifest's baseline, KiCad's own `vcpkg.json`. The patch makes OpenCASCADE,
   ngspice and Python **default features** (`occ`, `spice`, `python`), so an upstream-style
   build is unchanged and the lean build passes `--x-no-default-features`. It also adds
   `boost-beast` for `kicadd-mcp`.
3. `ci/vcpkg-triplets/x64-windows.cmake`: upstream's triplet, release only.
4. MSVC + Ninja, `Release`, `KICADD_NO_OCC/NO_SPICE/NO_PYTHON=ON`. On Windows `KICADD_NO_OCC`
   also drops the native 3D model previewer (an OpenCASCADE viewer).
5. `cmake --install` into a portable folder with the vcpkg DLLs, `client/smoke.py` against it,
   uploaded as the `kicadd-windows-x64` artifact (14 days).

Two jobs because each GitHub job is capped at 6 h: `deps` builds the vcpkg packages into a
binary cache (`actions/cache`, saved even when the job fails part way, so a re-run resumes),
`build` restores it and builds KiCadD. The first run builds every dependency from source and
is slow; later runs only rebuild KiCadD.

**Releases.** Pushing a `v*` tag runs the same build; a third job, `release`, zips the
artifact and publishes a GitHub release with `ci/release-notes.md` (upstream base, commit,
CI run and SHA-256 filled in). A tag with a `-` (`v0.1.0-alpha.2`) is a pre-release:

    git tag v0.1.0-alpha.2 && git push origin v0.1.0-alpha.2

The install prefix is set at configure time (`CMAKE_INSTALL_PREFIX`), not with
`cmake --install --prefix`: on Windows `KICAD_DATA` is an absolute path baked at configure
time, and `--prefix` would leave `share/kicad` (icons, templates, demos) out of the zip.

**Build modes (2026-11-09).** The compile step was 53–71 min on every push. Now:

| | check (push to main, PR, manual) | release (`v*` tag) |
|---|---|---|
| runs when | the push touches `src/ mcp/ proto/ web/ cmake/ patches/ ci/`, `client/smoke.py` or the workflow | always |
| compiler cache | sccache (local folder, one `actions/cache` entry, older ones deleted) | none: clean build |
| precompiled headers | off (sccache can't cache MSVC `/Yu`) | on |
| debug info | none (`KICADD_MSVC_DEBUG_FORMAT=`) | `/Zi`; link PDBs as `kicadd-windows-x64-pdb.zip` on the release |

- The patch adds `KICADD_MSVC_DEBUG_FORMAT` because KiCad's CMake otherwise forces `/Zi`, which
  sccache can't cache.
- Not the whole `build/` folder: checkout resets file times and Ninja would rebuild everything;
  sccache keys on content.
- One sccache entry (≤ 4 GB; 206 MB measured, no debug info) next to the 445 MB vcpkg
  cache stays well inside the 10 GB repo quota; pruning older entries keeps LRU eviction from
  ever dropping the vcpkg cache (rebuilding it takes hours).
- Measured: cold cache 1 h 41 min (no precompiled headers), warm cache 15 min for the build
  step and about 18 min for the whole job (2434 of 2436 compiles from the cache, the rest is
  linking). A change to a widely included header or to the patch recompiles more.
- sccache doesn't know MSVC's `/external:env:INCLUDE` and counts it as a second input file,
  which made every C++ compile uncacheable; under sccache the patch swaps it for
  `/external:anglebrackets` (`cmake/Warnings.cmake`).
- Trade-off: a docs-only push no longer proves Windows still builds; anything touching code
  still does.
- `vcpkg.exe` is fetched with the job token (`gh release download`); anonymous downloads timed
  out (HTTP 504) during GitHub's 2026-11-09 incident.

## auto_place time limit (2026-11-11)

From the Windows trial (TODO 5): `auto_place` runs on the editor's thread, so a long run makes
the editor stop responding. Profiling the routed pic_programmer (`all`, tracks kept) showed
legalizing takes 0.9 s and improving (refine) the rest, about 2 s per pass.

- **Time limit.** Improving stops after `time_limit` seconds (default 10, `-1` no limit), shared
  by all starts. Every part keeps a legal spot throughout, so stopping anywhere leaves a valid
  placement; the result says `stopped improving at the time limit (10 s, 3 pass(es))`.
  Placing every part (legalize) is never cut short.
- **Duplicate starts stop early.** With the parts already on the board the starts differ only in
  order, and 8 starts gave just 2 layouts. A start whose layout after legalizing matches
  another's stops there (same layout, same result), so 6 of the 8 threads stop early.
- **Converged passes stop.** Improving ends when a pass gains less than 0.1 % of the cost.
- **Usage note.** Tracks and vias are obstacles. When parts find no room on a routed board, the
  result says so and suggests deleting the routing first or placing right after `sync_pcb`.
  The tool description says this too.

| routed pic_programmer, `all` | before | after |
|---|---|---|
| headless, 16 cores | 14.3 s | 9.4 s, same result (1753.1 mm) |
| headless, 4 cores (`taskset`) | not measured | 10.0 s (time limit, 4 passes), same 1753.1 mm |
| desktop pcbnew (Xvfb), 16 cores | 14.9 s | 9.5 s |
| desktop pcbnew (Xvfb), 4 cores | not measured | 10.0 s (time limit) |

`autoplace_bench.py` (tracks stripped): same wire length in all four configurations (plain,
`--sheets`, `--fix J,H`, `--back-decaps --back C*`), 7.9/12.7/8.7/7.7 s → 7.2/10.0/6.7/7.8 s.
`m5_e2e`, `rules_e2e` and `hier_e2e` pass.

## auto_place in the background (2026-11-11)

TODO 5a: the placement no longer runs on the editor's thread.

- `AutoPlace.background` builds the model from the board on the main thread, then hands the
  placement to a worker thread and answers at once (`running`, `progress`: "placing, 30/62
  parts", "improving, 2 pass(es) done"). The worker touches only its own copy of the parts.
- `AutoPlaceStatus` reports progress; once the run is done, that call applies the result on the
  main thread as one undoable edit, as before. `cancel` stops the run and moves nothing.
- While it runs, the agent's own edits are refused as busy (`auto_place is running`).
  kicadd-mcp retries busy for up to 10 s, so in practice they wait and land after the
  placement. If the board changes anyway (the user edits it, an upstream API call refills
  zones), the result is discarded: `the board changed while auto_place was running; nothing
  was moved`. The check uses the change feed's revision and the board pointer, then finds the
  footprints by KIID.
- If the run finishes while the user is in an interactive tool, the result waits until the
  tool is done.
- The MCP `auto_place` tool always runs it in the background and polls every 200 ms, so for
  the agent it is still one call. It gives up and cancels after `time_limit` + 300 s.
  Without `background`, the request runs synchronously as before (Python client, tests).
- Closing or replacing the board (`DetachBoard`) and the handler's destructor cancel and join
  a running placement.

Verified: `desktop_autoplace_e2e.py` (desktop pcbnew under Xvfb, routed pic_programmer, `all`):
`board_summary` answers in 1 ms while the placement runs (it used to wait about 15 s); an agent
move made meanwhile lands after the placement (undo order: the move, then `auto-place 62
parts`); `refill_zones` during a run gives "board changed" and nothing moves.
`autoplace_bg_e2e.py` (headless, Python client): progress while running, edits refused,
cancel moves nothing and leaves no job, the synchronous call still works. `m5_e2e`,
`hier_e2e`, `rules_e2e` pass, and `autoplace_bench.py` wire lengths are unchanged.

## auto_place on a routed board (2026-11-11)

TODO 5(e) and what turned up with it. On the routed pic_programmer (`all`, tracks kept), DRC
after auto_place had 563 errors, among them 18 `shorting_items`, 10 `overlapping_footprints`
and 48 `pth_in_courtyard`. Three causes:

- **Tracks as one bounding box.** A diagonal track's box covers far more than the track. Track
  obstacles are now a row of small boxes along the segment (arcs: along their polyline), each
  grown by half the width plus the track's own net-class clearance (POWER asked for 0.28 mm,
  the default for 0.25 mm). Vias also use their own clearance.
- **The part's side as one box around all pads.** A track running between the rows of an IC's
  pins kept the IC out. For tracks and vias (`OBST_PADS`) each pad is now checked once that box
  meets the track. Copper text and graphics still keep the whole pad area clear: allowing them
  under a part made the stripped-board benchmark 15 % worse, and they don't belong under a part
  body anyway.
- **A part with no room was no obstacle.** P3 (the 40-pin ZIF socket, whose courtyard is
  already over the board edge in the human layout) stays where it is, but the other parts
  were placed over its pads: the shorts. A part that finds no room and is (partly) on the
  board is now kept as a fixed part at its place, and the result says so.

| routed pic_programmer, `all` | before | after |
|---|---|---|
| wire length | 1753.1 mm | 1653.1 mm |
| DRC after `refill_zones` | 563 errors (shorts, overlaps, holes, silk, clearance...) | only `unconnected_items` 122 |

`autoplace_bench.py` (tracks stripped): the same wire lengths as before in all four
configurations. `m5_e2e`, `hier_e2e`, `rules_e2e`, `smoke`, `desktop_autoplace_e2e` and
`autoplace_bg_e2e` pass.

**TODO 5(c), memory growth (Windows 425 → 1432 MB): not reproduced on Linux.** RSS sampled
during `auto_place all` (no time limit) on the routed pic_programmer stayed flat: headless
`kicad-cli` 251 → 257–260 MB, desktop pcbnew 602 → 607 MB. That holds for the code before the
time limit too (peak 266 MB headless). The suspected `pullPoint` reallocation doesn't exist:
`pullPoint` only sums, and the hot path (`free`, `legalAt`, `nearestLegal`) allocates nothing.
The only per-call container is `localCost`'s small `nets` vector. If the growth shows up again
on Windows with alpha.4, a heap snapshot (or the working set at the start and end of a run)
would tell where it goes.

## DRC: library check without KiCad's libraries (2026-11-11)

TODO 1 from the Windows trial: `run_drc` on pic_programmer gave `0 errors, 63 warnings`, all
`lib_footprint_issues`. There were two causes:

- **KiCad's standard libraries are not part of KiCadD.** A footprint from one of them (no table
  row, or a row pointing into `${KICADn_FOOTPRINT_DIR}`) can't be compared. In KiCadD builds the
  library parity check now skips these (`drc_test_provider_library_parity.cpp`, `#ifdef KICADD`).
- **Headless DRC never loaded the libraries.** The API's DRC task did not load the footprint
  libraries first, as `kicad-cli pcb drc` does, so every library read as "not enabled",
  including the project's own `footprints`. The task now loads them first
  (`api_handler_pcb_tasks.cpp`, `#ifdef KICADD`); the editor has them loaded already.

Libraries that exist are still compared. After growing one pad of Q3 (`footprints:TO-92`) on a
copy of the board, DRC reports `lib_footprint_mismatch Q3 ... does not match copy in library
'footprints'`; the untouched board has 0 warnings, headless and in the desktop pcbnew.
A separate "library check skipped" line in `run_drc` (planned) was not added: the skipped
footprints are only the ones from libraries KiCadD doesn't ship.

## sch_netlist: one entry per pin, no virtual symbols, no-connect pins listed (2026-11-11)

TODO 2–4 from the Windows trial, all in `handleGetNetlist`:

- A pin shared by the units of a symbol is listed once. The supply pins of the 74HC125 came back
  from each of its four units: `U2.7` four times in `GND`.
- Symbols whose reference starts with `#` are skipped, even without the power flag
  (pic_programmer's `VPP` listed `#PWR122.1 #PWR123.1 #PWR134.1`).
- Pins marked no-connect (X) are listed in a new `no_connect` field (`SchNetlist`, field 3),
  shown as a `no-connect (N): ...` line. Before, they appeared nowhere, so neither the agent
  nor the user could tell them apart from pins the tool missed. pic_programmer: 77 such pins,
  among them `U4.3 U4.4`.

Release check, 2026-11-11 (`build-lean`): `m5_e2e`, `hier_e2e`, `rules_e2e`, `smoke`,
`desktop_e2e` (with the LCSC cache), `desktop_sch_e2e` and `mcp_e2e` (Jetson board) all pass.

## After the alpha.4 trial: auto_place keeps a better placement, delete_tracks, undo (2026-11-11)

TODO 7, from the Windows trial on the routed pic_programmer.

- **auto_place does not make a placed board worse.** When every movable part is already on
  the board (its centre inside the outline), no two courtyards overlap (real shapes, more than
  0.01 mm²: the placer's boxes are coarser than a hand layout, P105 / P3 touch as boxes only)
  and no agent rules are given, the current placement takes part in the comparison: a result
  with more parts left out or a longer wire length is not applied ("kept the current
  placement (nothing moved): the new one was not better; wire length now 1489.21, new one
  1653.12 mm"). `force` applies it anyway. Parts placed by sync_pcb (outside the board) are
  newcomers, so the benchmark is unchanged (1711.69 mm, all placed).
- **Refill hint.** A result that moved parts on a board with tracks or zones says the tracks
  were left behind and the zones keep their old shape: `refill_zones` before `run_drc` (the
  437 DRC errors of the trial were mostly the old GND zone fill).
- **`delete_tracks`** (`DeleteTracks`): `all`, `nets`, `region` [x0, y0, x1, y1] mm, or `refs`:
  the copper running from these parts' pads through tracks and vias up to the next part's pad
  (direct neighbours from the connectivity items, not `GetConnectedItems`, which gives the
  whole island). Locked tracks stay unless `include_locked`; `keep_vias`. One undoable edit:
  the history keeps the removed tracks (copies in the editor, whose undo list owns the
  originals), undo puts them back with the same ids and their nets by name, redo takes them out
  again. Routed pic_programmer: `refs [U5]` 99 of 376, unconnected 0 → 13, undo back to 0.
- **Agent undo after the user's Ctrl+Z.** If every part of the entry is already where undo
  (redo) would put it (the user undid the agent's commit in the editor), the answer is one line
  (`"auto-place 62 parts" was already undone (in the editor): ... nothing changed`) and the
  entry moves to the redo list, instead of 62 lines of `changed since; left as is` that made
  the agent think the parts were still moved. Parts changed by someone else are still left
  alone, listed briefly (ten refs and a count).
- **Crash fix: agent add, agent undo, then Ctrl+Z in the editor.** The agent's undo of an add
  deleted the removed footprint although the editor's undo list still owned it (it puts that
  very object back): Ctrl+Z then used freed memory. Reproduced in `desktop_autoplace_e2e` step 5
  (the editor process died); now the footprints (and tracks) removed by undo / redo are only
  deleted headless.

Tests: `client/routed_e2e.py` (headless: kept placement, delete_tracks refs / all with undo /
redo, auto_place after the rip-up, force); `desktop_autoplace_e2e.py` steps 4–5 (Ctrl+Z then
agent undo; the crash case).

## Schematic editing: power symbols, sch_move, sch_wire, run_erc, lib_register (2026-11-11)

TODO 6, first batch.

| tool | what it does |
|---|---|
| `sch_connect power: ["GND", "+3V3"]` | those nets get a power symbol at the stub end instead of a label (global, as KiCad's) |
| `sch_add_part lib_id "power:GND"` | a power symbol on its own |
| `sch_move` | `x`/`y` or `dx`/`dy`, `rotation`, `unit`: the part with its stubs, labels, power symbols and no-connect flags |
| `sch_wire` | a wire through points; splits wires it lands on, junction dots where three or more meet |
| `run_erc` | KiCad's ERC on the schematic in memory; errors listed, warnings counted (`warnings` lists them) |
| `lib_register` | a `.kicad_sym` / `.pretty` already on disk into the project's sym-lib-table / fp-lib-table |

- **Power symbols without a power library.** KiCadD ships none, so `power:NAME` is made in
  code when the project has no `power` library: a ground shape for names with GND / VSS / 0V /
  EARTH, a supply arrow otherwise, one hidden `power_in` pin named after the net, parsed from
  an s-expression of our own (`SCH_IO_KICAD_SEXPR::ParseLibSymbols`); the instance carries its
  copy, so the saved file needs no library. A project with a `power` library gets its symbols.
  A ground hangs down, a supply points up; turned over only when the stub comes from that
  side. Annotated `#PWRnn` against the power symbols there are plus those of the same commit.
  `sch_disconnect` removes the power symbol with the stub. They are no parts in
  `sch_summary` / `sch_netlist` and bring no footprints to the board.
- **sch_move.** Per pin, before the move: a no-connect flag, labels right on the pin, and stubs
  (a straight wire whose far end has only its label or power symbol) are taken off; any other
  wire ending on the pin is dragged (one end moves; it may end up diagonal, the answer says
  so). After the move each is put back at the pin's new place, the stub on the side the pin now
  faces (same length, further out if that spot is taken). One commit; a body that now overlaps
  another part is reported, not refused.
- **sch_wire.** Points snapped to the 1.27 mm grid; a segment running over a connection point
  of something already there (wire end, pin, label) is split there, so it connects.
  `JUNCTION_HELPERS::PreviewJunctions` finds where dots are needed; a wire passing through one
  is split (`SCH_LINE::BreakAt`), as is a wire the new one's end lands on (a T). The answer
  names the net and its pins.
- **run_erc.** `ERC_TESTER::RunTests` as `kicad-cli sch erc` does (symbol libraries loaded
  first; in the editor its ERC markers are cleared and refreshed), read back through
  `SHEETLIST_ERC_ITEMS_PROVIDER` and `RC_ITEM::GetJsonViolation`.
- **ERC without KiCad's libraries** (upstream patch, `#ifdef KICADD`, `eeschema/erc/erc.cpp`), as
  DRC's footprint check: `lib_symbol_issues` skips symbols whose library has no table row or
  points into `${KICADn_SYMBOL_DIR}` and isn't loaded (also our power symbols), and
  `footprint_link_issues` the same for footprints. pic_programmer: 64 warnings → 3 (the
  `wired_implicit_power` of its virtual VPP symbols, real).
- **lib_register.** The path (absolute or relative to the project) becomes
  `${KIPRJMOD}/...` when inside the project; nickname defaults to the file name. A row of that
  name with the same uri: reloaded; with another uri: refused. `src/common/kicadd_libtable.cpp`
  (compiled into both kifaces) now also writes the LCSC rows.

Tests: `client/sch_edit_e2e.py` (headless: power symbols, moves keep the nets, disconnect /
reconnect a power pin, an L and a T wire, run_erc, lib_register, save + restart, sync_pcb);
`desktop_sch_e2e.py` step 3c (the same in the Schematic Editor; four Ctrl+Z take them back).

## Review and fabrication: audit, export_fab (2026-11-11)

TODO 6, second batch.

**`export_fab`** writes, from the board in memory (`ExportFab`, `src/pcb/kicadd_fab.cpp`):

| file | how |
|---|---|
| `<board>-<layer>.g*` | KiCad's Gerber plotter (`StartPlotBoard` / `PlotBoardLayers`): copper, mask, silk, paste, Edge.Cuts; Protel extensions, X2, netlist attributes, mask subtracted from silk |
| `<board>-job.gbrjob` | `GERBER_JOBFILE_WRITER` |
| `<board>-PTH.drl`, `-NPTH.drl` | `EXCELLON_WRITER`: mm, decimal, absolute (as the Gerbers) |
| `<board>-gerbers.zip` | the above, the upload |
| `<board>-bom.csv` | `Comment, Designator, Footprint, LCSC Part #`: equal value / footprint / LCSC on one line, natural ref order; DNP, board-only and excluded-from-BOM parts left out |
| `<board>-cpl.csv` | `Designator, Mid X, Mid Y, Layer, Rotation`: footprint origins in the Gerbers' frame (Y up), KiCad rotations; excluded-from-position parts left out |

The CLI jobs (`kicad-cli pcb export gerbers`) reload the file, so they can't see unsaved
edits; these run the same plotters on the open board. The MCP tool refills the zones first
(`refill=false` skips it). It lists the BOM lines without an LCSC number and notes
through-hole parts in the CPL (JLCPCB places them only with THT assembly) and that JLCPCB's
preview may turn some packages. pic_programmer (`fab_e2e.py`): with the fills as saved, the
copper, mask, silk, outline and both drill files are the same as kicad-cli's (`--subtract-soldermask`)
apart from dates; an unsaved move shows in the CPL. `m5_e2e`: the LCSC parts' numbers (C6186,
C14663 for C1,C2, C25804) reach the BOM, the library resistor is listed without one.

**`audit`** (`SchAudit` on the schematic; distances on the board through `QueryNet`):

- **decoupling**: each IC (a part with power-input pins, not a connector) per supply net: a
  capacitor (C, two pins) from that net to a ground net (GND / VSS / 0V / EARTH in the name), or
  a warning; fewer capacitors than power pins is a note (a multi-unit part's shared pin counts
  once). On the board: the nearest such capacitor of each IC power pin, pad to pad, flagged
  beyond `max_decap_mm` (5).
- **power**: every supply net (named by a power symbol, or with power pins) has a source: a
  power-output pin, a regulator (by name) or a connector pin, else a PWR_FLAG.
- **esd**: connectors a cable from outside plugs into (USB, RJ45, HDMI, D-Sub, barrel jack,
  terminal block, RF, SFP, ... by value / library / footprint): their non-ground nets without a
  TVS / ESD part (by name: TVS, ESD, PESD, SMAJ, USBLC, TPD, ...). Headers, sockets,
  board-to-board and module slots are named in one line, not checked.
- **net**: nets with one pin (a misspelt label, a missing connection).

pic_programmer: five ICs' decoupling caps 10–33 mm from their pins (the demo's caps sit
together near the regulator), the DB9 and the power terminal without protection, the ZIF
sockets and mounting holes not checked. Jetson AGX Thor baseboard: 74 ICs, all decoupled,
farthest cap 4.2 mm; the USB-C connectors protected; only the SFP cage nets noted.

## lcsc_search: parts by specification (2026-11-11)

TODO 6(h). The JLCPCB API application was refused (individual developers), so the catalogue
comes from [jlcparts](https://github.com/yaqwsx/jlcparts) (MIT), which scrapes it daily, in two
stages.

**Stage 1, the parts index.** `ci/build_parts_index.py` (standard library only) downloads
jlcparts' split zip (`cache.zip` + `cache.z01`..: 282 MB, one deflated `cache.sqlite3` of
2.48 GB, inflated straight through the volumes), keeps the 552k parts in stock and writes a
SQLite file with numbers taken from the attributes: `value` + `unit` (Resistance Ω, Capacitance
F, Inductance H), `voltage` (rating), `tolerance` %, `dielectric` (X7R, X5R, C0G...), `power`,
`current`, `vout`, the first price break, basic / preferred, JLCPCB stock; an FTS5 index over
description, part number, package and category. 180 MB, **46 MB as `parts.db.gz`**, built in
about 30 s. `.github/workflows/parts-index.yml` builds it daily (03:30 UTC) and publishes it as
the assets of the pre-release `parts-index` (not a version; the Windows workflow only builds
`v*` tags). Since 2026-11-21 it also has a `params` table (ROADMAP phase 3, item 1): the
second-order parameters of MOSFETs, LDOs, op-amps, inductors and diodes read by
`ci/part_params.py` (SI, one row per part and parameter, the datasheet's test condition after
`@`; 420k rows for 76k parts, +6 MB packed) and `param_names` (id, label, unit, classes);
`lcsc_search` lists them per hit and filters on them with `where {id: "<=20m" | ">=30" |
"1..2.5" | "3.3"}`. Coverage per parameter: [docs/PARAM_COVERAGE.md](docs/PARAM_COVERAGE.md).
kicadd downloads it on the first `lcsc_search` into the user cache
(`<cache>/kicadd/parts.db`) and again when it is over a week old (`update` forces it; a failed
update keeps the old one). `KICADD_PARTS_URL` points elsewhere, `KICADD_PARTS_DB` uses a file
as it is.

**The query** (`LcscSearch`, `src/lcsc/kicadd_parts.cpp`, SQLite linked into pcbnew's kiface:
already a KiCad dependency; vcpkg's has FTS5): `value` ("100nF", "10k", "4k7", "2.2uH": the
unit from the suffix, from `category` resistor / capacitor / inductor, or Ω for k / M) within
0.1 %, `package` (exact, or `SOT-23` for `SOT-23-3`), `tolerance` at most, `voltage_min`,
`dielectric`, `basic_only`, `min_stock`, `keyword` (each word a prefix in the full-text index:
"AMS1117" finds "AMS1117-3.3"), another `category` word against JLCPCB's categories. Basic
first, then preferred (no extended-part fee), then by stock; a few milliseconds.

**Stage 2, live.** The first `live` hits (3) go through `lcsc_fetch`'s EasyEDA request: today's
LCSC stock, Basic / Extended, JLCPCB assembly. (The JLCPCB stock shown from the index is of its
date; LCSC's is now.)

| query | first hit |
|---|---|
| 10k, 0603, 1 % | C25804 BASIC (151 matches) |
| 100nF, 0402, X5R, ≥ 16 V | extended parts only: no basic X5R (C1525 is X7R) |
| capacitor 100n, 0402, basic_only | C307331, C1525 |
| keyword "AMS1117 3.3" | C6186 BASIC |

`client/search_e2e.py`: the index from a local HTTP server (`KICADD_PARTS_URL`), unpacked in
the cache, the searches above, a bad value refused, the live check (network).

**Also: the LCSC part number no longer comes with a library footprint.** `m5_e2e`'s new BOM
check found it: footprints fetched from LCSC were saved to `lcsc.pretty` with their LCSC field,
so a 1k resistor on the `R0603` fetched for the 10k C25804 went into the BOM as C25804. The
library copy is now saved without it, and `sync_pcb` clears the field on footprints whose
symbol has no LCSC number (libraries saved before).

## simulate: a region of the schematic in ngspice (2026-11-21)

ROADMAP phase 3, item 2. Three pieces, none linking ngspice:

- **The region** (`SchSimRegion`, `src/sch/kicadd_sch_sim.cpp`): `refs`, a `sheet` (and below),
  or `around` parts / nets through `hops`. A hop never passes ground. Through a supply it goes
  only to two-pin parts, so an LDO gets its capacitors and not every IC on its rail. Each part
  comes with its pins' nets, its LCSC field and user fields. Each net comes with ground / supply
  flags and how many pins outside the region it has. A part with its own SPICE model (`Sim.*`
  fields) gets KiCad's lines from `NETLIST_EXPORTER_SPICE` on the whole schematic: its item
  line, the `.model` / `.subckt` blocks it uses, and the `.include`s.
- **The parts' data** (`LcscSearch.lcsc`): rows by LCSC number with structured fields, namely
  subcategory, value / unit, voltage rating, dielectric, tolerance, and the params table's
  values and conditions.
- **The models, the netlist, the run** (`mcp/sim.cpp`, in kicadd-mcp). One model per part:
  - **R.**
  - **C:** C_eff + ESR + ESL in series.
    - **MLCC DC bias.** The layer thickness follows from C per volume. For a stack,
      `d = sqrt(eps * V_active / C)`, with half the EIA body taken as active and eps_r 3000.
      The C left is `1 / (1 + (E / E0)^1.5)`, with E = V/d, E0 = 2.5 V/µm for X5R / X7R and
      1 V/µm for Y5V / Z5U. Class 1 keeps 100%. This gives 0402 10 µF X5R at 3.3 V 22% (makers'
      curves: 20-30%) and 0402 100 nF X7R at 3.3 V 90%.
    - **ESR.** 15 mΩ·(C/1 µF)^-1/2, at least 2 mΩ. Aluminium, tantalum and polymer have their
      own typical ESR / ESL.
    - **ESL.** The body's, by size (0402 0.4 nH, 0603 0.6 nH...).
  - **L:** DCR in series, and a parallel C for SRF when known. The inductor's current is sensed.
  - **Diodes / Zeners:** IS from Vf @ If, N 1.05 for Schottky and 1.8 otherwise, TT from trr,
    BV and RS from Vz and Zzt. Cj is not in the data, so it is left out.
  - **MOSFETs:** level 1. VTO is Vgs(th), and KP comes from Rds(on) at its Vgs condition.
    Ciss / Coss / Crss are fixed capacitances, plus a body diode.
  - **LDOs:** behavioural.
    - An error amplifier with gain 1e4 and one pole, so the loop crosses at `loop_bw`
      (100 kHz, assumed).
    - The pass element is clamped to `[0, Vin - dropout]`.
    - PSRR is an AC-coupled feed-through of the input's ripple, outside the loop's own rejection:
      the data's single dB number up to `psrr_f` (assumed loop_bw / 10), then 20 dB/dec worse down
      to `psrr_hf` (assumed 20 dB). Both are said as assumed and can be overridden in `models`.
    - The input draws the output current plus Iq. Rout is 10 mΩ.
    - Fixed parts use Vout. Adjustable parts use a reference on FB, either the data's Vout
      when it is below 1.3 V or `vref`.
  - **Op-amps:** behavioural, per channel, found from pin names (+IN / IN+ / INA+ / NONINVERTING INPUT, -IN / INVERTING INPUT, OUT, units). Channels come from the units (A / B), then from what is left of the names (INA+ / OUTA, 1IN- / 1OUT). Where one unit has the same names more than once, each output takes the inputs drawn nearest to it in the symbol, or without places the nearest pin numbers; those are guesses and the model line says `inferred pairing: OUT 1 with +3 -2; ...`.
    - A transconductance into R‖C: 100 dB, then a pole at GBW / 1e5.
    - The current is limited to slew·C, and a clamp stops wind-up past the rails.
    - The output is limited to the rails: 1.2 V or 20 mV (rail to rail) from them.
    - Vos and Ib come from the data.

  Nodes are the nets' SPICE names made safe. KiCad's own item lines are rewritten onto them.
  Sources and loads are the agent's. A supply nobody drives gets the voltage its name says,
  and that is said. Other nets crossing the edge are open (`.option rshunt=1e9`) and listed.
  ngspice runs as a program (`-b -o log`, `wrdata` in a `.control` block, a timeout). It is
  found from `KICADD_NGSPICE`, then next to kicadd-mcp (`ngspice/bin/ngspice_con.exe` in the
  Windows zip: the official ngspice-47 build), then the PATH.
  A DC bias pass comes first. For op / ac it is an op run; for tran it is the average over the
  measurement window. It gives each MLCC's DC voltage, and from that its C_eff. Then come the
  nominal run and, with `corners`, two more with every R / C / L at the ends of its tolerance.
  The tolerance comes from the data, or is assumed and said. The corners are all low / all high
  (every part moved together), not a worst case or Monte Carlo: in a ratio the ends cancel. The
  bias from an op run suits linear circuits; a switching converter or an AC-coupled node is not
  at its DC point there (a tran steady state would be the way, not done). The cut line names the
  modelled parts that end at each open net ("LEDA (R4 here; D1 outside)"), e.g. an LED's
  resistor taken in through the supply. Each model line in the answer says
  what came from the data and what is est. / assumed. `models {ref: {...}}` overrides any value
  or parameter, or uses the agent's `.subckt` from a library file.

Measured, no verdicts:
- **op:** the voltages.
- **tran:** over the window (default the last 20%), the average and ripple p-p; overall
  min / max with when. A step (moved and then settled) also gets its overshoot, 10-90% rise and
  settling time. Each probe gets a 32-character sketch line.
- **ac:** the gain at the lowest frequency, the peak, and the -3 dB point.
- **Currents:** each source's current and power; inductors' rms / peak with Isat / Irated; an
  LDO's output current with its Iout.

Checked against hand arithmetic (`client/sim_e2e.py`):
- **RC:** -3 dB at 1/(2πRC) = 1.59 kHz; rise 2.2 RC = 220 µs.
- **Follower:** -3 dB at 997 kHz for GBW 1 MHz; DC at 2.5 V + Vos.
- **LDO:** input current 105 mA (the 100 mA load + Iq 5 mA); C_eff as the model has it.
- **KiCad's `demos/simulation/rectifier`:** its own models, a `.include`d 1N4148 and VSIN.

Not yet:
- The board's parasitics (mounting inductance, traces; phase 3 item 3).
- Saturation, current limits.
- S-parameters.
- A waveform image (the sketch line stands in).

## New symbols and footprints: lib_create_symbol, lib_create_footprint (2026-11-11)

TODO 6(i)(j). Both write to a project library named `kicadd` (`kicadd.kicad_sym`,
`kicadd.pretty` next to the project), added to the project's table on first use through the
same `kicadd_libtable` code as `lib_register`.

**`lib_create_symbol`** (`SchCreateSymbol`): a box symbol from `pins: [{number, name, type,
side, hidden}]`. Types are KiCad's electrical types (default passive); sides left / right / top /
bottom (default: inputs and power inputs left, the rest right), in the order given. The body is
sized from the longest pin names and the pin counts, rounded so every pin lands on the 2.54 mm
grid; 2.54 mm pins; Reference above and Value below, left aligned. Built as an s-expression of
our own and parsed (`ParseLibSymbols`), saved with `SCH_IO_KICAD_SEXPR::SaveSymbol`; a name
that exists is refused unless `replace`, a pin number given twice or an unknown type refused.

**`lib_create_footprint`** (`FpCreate`, `src/pcb/kicadd_fpgen.cpp`): `chip` (0201–2512,
prefix R / C / L / LED / D), `sot23` (3 / 5 / 6), `soic` (pitch 1.27, body 3.9 / 7.5), `so`
(any pitch, body, lead span: TSSOP, MSOP), `qfn` (pins, pitch, body, exposed pad), `qfp`,
`header` (1 / 2 rows, pitch). Pads follow the IPC-7351 idea, a nominal lead plus toe, heel and
side margins, with margins of our own (not KiCad's library, which is CC-BY-SA); pad width
min(0.6, 0.62 × pitch, pitch − 0.2). Courtyard 0.25 mm around pads and body (0.5 for
through-hole), body on F.Fab with the pin-1 corner cut, silk where clear of the pads, a pin-1
dot. The `.kicad_mod` is loaded back before the answer (a file KiCad can't read is removed).

| footprint | pad 1 (ours) | KiCad's |
|---|---|---|
| SOIC-8 3.9 mm | -2.48, -1.905, 1.94 × 0.6 | -2.475, -1.905, 1.95 × 0.6 |
| SOT-23-5 | ±1.135, 1.33 × 0.6 | ±1.1375, 1.325 × 0.6 |
| R 0603 | ±0.825, 0.79 × 0.96 | ±0.825, 0.8 × 0.95 |

`client/lib_e2e.py`: a 6-pin regulator symbol (pins on their sides and types after
`sch_add_part`), refusals (same name, a pin twice), eight footprints with the right pad counts,
SOIC-8 pad 1 against KiCad's within 0.1 mm, and a design using `kicadd:R_0603` through
`sync_pcb` with no DRC library warnings.

## Audit on the board: current, voltage, silkscreen, test points (2026-11-17)

TODO 12(d) (track width from a current) and 12(e). `audit` now also asks the board
(`BoardAudit`, `src/pcb/kicadd_audit.cpp`); either half runs without the other (a board with no
schematic, a schematic not on a board yet). Numbers in `src/common/kicadd_ipc2221.h`:

- **current** (`currents {"VCC": 1.5}`, A; `temp_rise`, default 10 C): per net and copper layer,
  the tracks narrower than IPC-2221's width for that current in that layer's copper (the stackup's
  thickness; outer k = 0.048, inner 0.024), the narrowest with where it is and what it carries; and
  the net class's width with the `set_rules` call that fixes it. IPC-2221's chart formula, not
  IPC-2152 (no closed form; its charts are not ours to copy); inner layers come out conservative.
- **voltage** (`voltages {"VPP": 13}`, V; names like `+12V`, `3V3`, `-5V` are read, the rest
  count as 0 V): the closest copper (tracks, vias, flashed pads, zone fills) of every other net,
  per layer, against IPC-2221B table 6-1 (B2 outer uncoated, B1 inner) for the voltage between
  them. One line per pair of nets (the layer where it falls shortest), the 15 worst per net.
  Pairs needing no more than the smallest net class clearance are left to DRC, which is what
  makes it fast: 5 mm grid, pic_programmer 0.02 s, the Jetson baseboard with a 400 V net 7.8 s
  (1.8 s with only the names' voltages).
- **silk**: silkscreen text over exposed pads (pads on the mask layer; footprint fields, texts,
  board texts), references of different parts overlapping; silkscreen lines over pads per
  footprint, as one note.
- **testpoint**: nets of two pads or more with no `TP*` / `TestPoint` footprint on them.

`set_rules classes {"Power": {"current": 2}}` (and `temp_rise`) sets the class's track width from
the outer copper, rounded up to 0.01 mm; the note gives the inner-layer width. Tests: `fab_e2e`
[audit], `setup_e2e` (4 layers).

## board_diff: what changed since the last save (2026-11-17)

TODO 12(f). `board_diff` (`BoardDiff`, `src/pcb/kicadd_diff.cpp`) reads the board's own file (or
`file`, relative to the project folder) into a board of its own with the s-expression reader and
no project, so nothing open is touched, and compares it with the board in memory:

- **footprints:** paired by UUID, the rest by reference (another revision of the design); added,
  removed, and per part: renumbered, flipped, moved (delta and where to), rotated, value,
  footprint, user fields, DNP / BOM / lock, pads whose net changed;
- **nets:** added, removed;
- **tracks:** per net segments, length, vias (the biggest change first), and in all how many are
  new, removed, changed in place (paired by UUID, else the same segment in the same place);
- **zones:** net, layers, outline, priority, clearance, minimum width, pad connection (by UUID,
  else the same net and layers, nearest outline); fills are not compared;
- **board:** outline box, copper layers, thickness, graphics per layer (by UUID, else kind, layer
  and box).

Net classes and rules are in the project file and are not compared. 0.01 s on pic_programmer.
Tests: `fab_e2e` [board_diff] (six kinds of edit, `limit`, undo back to no changes, the same
answer against a copy with every UUID new).

## silk_tidy: references off pads and each other (2026-11-17)

TODO 12(h), first part. `silk_tidy` (`SilkTidy`, `src/pcb/kicadd_silk.cpp`, the plan; the handler
applies it as one undo entry). A text has a problem when its **strokes** (`GetEffectiveShape`)
touch an exposed pad (on the mask layer) or another silkscreen text's strokes, or the strokes'
box leaves the board outline; `audit` uses the same test (until 2026-11-18 the outline was
checked on the text box, which flagged stickhub's C3 and U2, and `audit` did not check it). Boxes are judged too generously for that: on the
Jetson baseboard 978 of 1108 references "overlapped" by box (line spacing, 0.15 mm pad margin)
and a first version moved 900 of them, against 7 by strokes.

Each text with a problem (or every one asked for, `all`) is placed in reference order: spots
around its courtyard (four sides, aligned to the corners, the corners; four rings outward),
horizontal or vertical (the part's reading direction first), and the courtyard's centre for a
part big enough (+4). A spot must keep its box 0.15 mm from exposed pads, `gap` (0.1 mm) from
other texts' boxes and inside the outline; the nearest to the part wins, with costs for another
part's courtyard (+6, under that part once assembled), another part's silkscreen lines (+1.5),
the second direction (+0.6) and each ring (+2). Texts waiting their turn stay obstacles where
they are (a first version moved them out of the way, and one that found no spot went back on top
of a text that had taken its place), and one whose problem went away meanwhile stays.

The undo entry stores every field's and text item's position and angle (`FP_STATE::withText`).
Each move says why (`(was off the board)`).
pic_programmer: the three mounting holes' references off the board go below them, 0 s; Jetson:
6 moved, 1 left (by the edge), 0.3 s. Tests: `fab_e2e` [silk_tidy].

## The SMD trial board: stickhub (2026-11-17)

alpha.11's trial ran on pic_programmer, all through-hole, so `lcsc_match` and `fanout` had nothing
real to work on. `client/smd_e2e.py` runs the alpha.12 trial path on KiCad's `stickhub` demo (94
parts, all SMD but one, routed, GND / +5V / +1V8 zones), offline with a parts index: `lcsc_match`
dry run / apply / `sch_undo`; GND tracks deleted and `fanout` back to the zones (67 of 87 pads,
the rest with no room for a via) and undone; `audit` with currents and voltages; `set_rules
current`; `silk_tidy`; `board_diff` back to no changes. It found:

- `lcsc_match` matched none of stickhub's 31 groups: its passives use metric names (`R_1005_C`,
  `1608_C`, `2012_C`) and `chipSize` knew only imperial ones. Metric codes no imperial size uses
  (1005, 1608, 2012, 3216, 3225, 4532, 5025, 6332) now map to their imperial size; `0603` stays
  imperial unless written `0603Metric` (0201). 10 groups match now.
- `fanout`'s "no room for a via near the pad (no room for a via at x,y)" said it twice; it now
  names the first spot tried and points at `set_rules` for a smaller via.

usage: `python3 -I client/smd_e2e.py --build ../build-lean --demos ../kicad/demos --work run/smd
--index <parts.db>`. The trial steps are in `ci/release-notes.md`.

## alpha.12 trial follow-ups (2026-11-18)

The alpha.12 trial on stickhub found three things that did not match:

- **undo left stale zone fills.** route / fanout / delete_tracks refill the zones; their undo did
  not, so the tracks came back into fills made without them: after `fanout` and two undos the
  full DRC had 3 GND to +1V8 / +5V clearance errors (`set_rules` said "DRC errors 3 -> 3"), and
  `board_diff` (fills not compared) said no changes. An undo / redo entry that touches tracks,
  zones, the outline or layers now sets `MoveResponse.fills_stale`, and the MCP `undo` / `redo`
  refill the zones ("all zones refilled"). The edit response's "drc: clean" came from the local
  DRC around moved parts; with none moved it checked nothing, and now says "drc: not checked here".
- **board_diff did not see texts.** Per footprint it now compares each field's and text item's
  position and angle on the part (`GetFPRelativePosition`, angle less the part's), visibility and
  layer: "C3: reference moved -0.79, +0.94 mm on the part". That showed
  the next one:
- **rotate + undo turned texts.** Rotating a part keeps upright texts readable, so turning it back
  does not restore their angle (pic_programmer's C1: 180 -> 0 deg after rotate 90 and undo).
  Move / rotate / flip and auto_place entries now store every text's place (`stateOf(fp, false,
  true)`), as silk_tidy's did.
- **audit vs silk_tidy.** silk_tidy moved C3 and U2 "off the board" judged on the text box;
  `audit` did not check the outline at all. Both judge the strokes' box now (C3 and U2 are
  inside), `audit` lists texts past the edge and a part's own texts on each other, and says
  "silk: clean" when nothing is found.

Tests: `smd_e2e` (undo refills, full DRC clean after, silk clean in both), `fab_e2e` (P104's
reference past the edge in `audit`, the move's reason, `board_diff` listing the moved references,
the C1 rotate + undo back to no changes), `setup_e2e` (zone undo refills).

## Before the beta: every test in one run, open_board, Windows e2e (2026-11-18)

**`client/run_all.py`** runs every end-to-end test and prints one line each (PASS / FAIL with
the first failing check / SKIP with what is missing), logs in `run/all/<name>.log`:

    python3 -I client/run_all.py                 # all 25; --list, --only a,b, --skip, --no-desktop, --live

Inputs default to this checkout's layout (`../build-lean`, `../kicad`, the parts index under
`run/sr`, the LCSC cache in `run/lcsc-cache` or `$KICADD_LCSC_CACHE`, `.venv`). The four tests
that need the Jetson baseboard served over HTTP (`mcp`, `web`, `layout`, `history`) each get a
fresh copy, daemon and `kicadd-mcp --http`; `history_e2e`'s restart command is `run_all.py
--restart-stack`. First full run: 24 passed, about 11 minutes (`desktop_sch` 4 of them).
Found on the way: `layout_e2e` had not been run since check_drc's brief output (2026-11-12)
and parsed nothing; it asks for `detail` now.

**`client/tools_e2e.py`** covers `open_board` and `flush_ratsnest`, which no test called.
It found `open_board` could not switch projects at all: upstream's api-server holds one
project and refuses a document from another ("project … is already open"), and opening the
same file again did not reload it. The MCP tool now checks the file (absolute, exists,
`.kicad_pcb` / `.kicad_pro`), refuses when the open board has unsaved changes (`GetHistory
.modified`) unless `discard=true`, sends `CloseAllDocuments`, opens the board and the
schematic beside it (the server opens both at start too), and on failure reopens the old board
from its file. The agent history starts over (`DetachBoard`). In the desktop editor
`CloseAllDocuments` is not available, so nothing is closed there (`desktop_e2e` checks it).

**Windows CI** runs `fab_e2e` and `smd_e2e` on the installed folder after the smoke test (the
tools themselves, not only that the server answers), with the published parts index.
`m5_e2e.binaries()` finds `kicad-cli` / `kicadd-mcp` in a build tree (with
`KICAD_RUN_FROM_BUILD_DIR`) or an installed `bin/` (without). Its first runs found two
Windows-only faults: the api-server's socket is a named pipe there (no file to wait for;
`Server` asks `board_summary` instead), and kicadd-mcp cut the board's file name only at `/`,
so on Windows every call that names the document (refill, DRC, export_fab, save, the web view)
answered "not open". Fixed in alpha.13.

## Beta, phase 0: schematic PDF and Annotate (2026-11-18)

The plan from here is in [ROADMAP.md](../ROADMAP.md). Two schematic tools, 58 in all:

**`sch_export_pdf`** (`src/sch/kicadd_sch_pdf.cpp`): every sheet in page order in one PDF,
with frame and title block, sheets linked, the fields as property pop-ups. kicad-cli's job (and
the API's `RunSchematicJobExportPdf`) loads the file from disk headless, so this runs
`SCH_PLOTTER` on the schematic in memory instead (unsaved edits included), with the render
settings `sch_render` uses (`kicadd::InitSchRenderSettings`) and, headless, the project's
drawing sheet. The editor's current sheet comes back after the plot walks the pages.

**`sch_annotate`** (`src/sch/kicadd_sch_annotate.cpp`): the editor's Annotate without the
frame: the parts in scope (all, a sheet and its sub-sheets, or refs) and their multi-unit
groups go to upstream's `AnnotateReferences()`, one agent commit (one `sch_undo`, or the
user's Ctrl+Z). Unnumbered parts get the first free number; `reset` renumbers in position
order (`order` x / y), `start`, `per_sheet` 100 / 1000, `dry_run`. Afterwards the whole
schematic is checked (`CheckAnnotation`). `sync_pcb` renames the board's parts in place: it
matches by UUID. Two things found on the way:
- KiCad's `start` is "the first free number *after*" (the dialog's 0): the tool's `start` is
  the first number, so it passes start − 1.
- KiCad's `SCH_SYMBOL::operator==` leaves the annotation out, so the schematic history saw a
  renumbered part as unchanged and `sch_undo` said "already undone". `kicadd::SameSchItem`
  compares the instances' references and units too; the history also drops staged items that
  did not change (annotate stages every part in scope).

`client/sch_doc_e2e.py` (in `run_all` and the Windows CI) covers both on pic_programmer (an
"R?" made in the file, a sheet renumbered, sync_pcb, undo / redo, per_sheet, the unsaved value
in the PDF, black and white); `desktop_sch_e2e` step 3e runs them in the Schematic Editor.

## 待做清單 (TODO)

2026-11-10，`v0.1.0-alpha.2` 在 Windows 上試用後回報；以下已在 Linux 上用 `pic_programmer` 重現確認，**尚未實作**。

1. **（已完成 2026-11-11，見「DRC: library check without KiCad's libraries」）`lib_footprint_issues` 警告雜訊。** 重現：`run_drc` 回報 `0 errors, 63 warnings`，全是
   `The current configuration does not include the footprint library 'Capacitor_THT'`（以及
   `MountingHole` 等）。原因：KiCadD 不附 KiCad 官方封裝庫，demo 的 `fp-lib-table` 指向
   `${KICAD10_FOOTPRINT_DIR}/*.pretty`，找不到庫所以 DRC 無法比對。板子本身沒問題。
   方向：在無官方庫的 KiCadD 把這類警告預設設為忽略（或 `run_drc` 摘要中分開列出）。
   不要建議使用者「把標準庫加回來」，因為本版沒有那些庫。
2. **（已完成 2026-11-11）（低優先，純顯示）`sch_netlist` 重複腳位。** `GND` 裡 `U2.7`、`VCC` 裡 `U2.14` 各出現 4 次：
   74HC125 四個單元共用的電源腳，`handleGetNetlist`（`src/sch/kicadd_handler_sch.cpp`）對每個單元
   各呼叫 `symbol->GetPins( &sheet )`，共用腳（unit 0）每次都回傳。電路沒有錯，只是輸出變長；
   KiCad 自己的網路表匯出每支腳在每個網路只列一次。方向：以 `ref.pin` 去重。
3. **（已完成 2026-11-11）（低優先，純顯示）`sch_netlist` 列出虛擬電源符號。** `VPP` 裡出現 `#PWR122.1 #PWR123.1 #PWR134.1`：
   demo 的 `pic_programmer:VPP` 是後加的虛擬電源，符號沒有 `(power)` 旗標，`IsPower()` 為假。
   一般的 GND / VCC 電源符號有正確跳過。方向（可選）：另外跳過 `#` 開頭的參考編號。

4. **（已完成 2026-11-11）（低優先）`sch_netlist` 不顯示標了不接（X）的腳。** `handleGetNetlist` 對沒有網路的腳：
   有 no-connect 旗標就直接略過，沒有才列進 `unconnected`。結果是「刻意不接」的腳不出現在任何
   地方，Agent 和使用者分不出它和「工具沒看到」。`pic_programmer` 的 U4.3 / U4.4 就是這樣
   （電路圖有 X，PCB 有 2 個 `unconnected-` 網路）。方向：proto `SchNetlist` 加 `no_connect`
   清單，MCP 文字輸出多列一行。

5. **`auto_place` 在桌面版會讓編輯器「沒有回應」，期間所有 MCP 呼叫逾時。**
   **(a)(b)(d)(e) 已完成（2026-11-11，見「auto_place time limit」「auto_place in the background」
   「auto_place on a routed board」）。~~(c) 在 Linux 無法重現（見同節），請在 Windows 上用 alpha.4 再確認。~~
   (c) 劃掉（2026-11-18）：之後的試用都沒再遇到，原因可能也不是下面推測的那樣；再遇到時重新展開。** 2026-11-11 在卡住當下
   取得傾印檔（`kicad_16528_drc_hang.dmp`，用 `v0.1.0-alpha.2` 的 PDB 還原），**原因不是 DRC，
   也不是死結**：
   * 主執行緒停在 `KICADD_HANDLER_PCB::handleAutoPlace → kicadd::autoplace::Place`，等 8 條
     多起點執行緒（`std::thread`）；API 處理函式在 GUI 執行緒執行，所以整個編輯器被占住，
     之後的 `run_drc` 排在後面而逾時。
   * 8 條執行緒各累積約 29 秒 CPU，全在 `PLACER::refine → nearestLegal → legalAt → ruled → free`；
     CPU 時間持續增加，記憶體 425 → 1432 MB。是長時間運算，不是卡住不動。
   * Linux（16 核）同一操作：無頭 7.7–14.9 秒，桌面版 14.9 秒；`no room for: P3` 那顆放不進去的
     零件最花時間（把 P3 固定後減半）。核心數較少的 Windows 機器會慢數倍。
   方向：(a) 運算移出 GUI 執行緒，或至少可取消、有進度；(b) 放不進去的零件要有搜尋上限
   （`nearestLegal` 的範圍／時間預算），並在結果中提早回報；(c) 查記憶體成長（已查明 2026-11-12，
   見第 8 項 (c)：是編輯器的 undo 歷史不受上限限制）；(d) 在已佈線的板子上，舊走線當障礙會讓放不進去的零件變多，
   使用說明要寫明（建議先移除走線，或只對剛 `sync_pcb` 的板子執行）。
   （先前懷疑 DRC 的 GUI 進度回報，已排除：Linux 桌面版 DRC 4 秒，563 個錯誤也不卡。）
   (e) 新發現：走線障礙物用的是整條走線的外框（`GetBoundingBox`），斜走線會擋住一大塊矩形，
   已佈線的板子上零件更難放進去。改成依走線形狀判斷，可能讓 P3 放得進去。

6. **Agent 做不到的事（2026-11-11 試用回報，已對照 MCP 工具清單確認）。** 依建議順序分三批。

   **第一批：電路圖編輯（已完成 2026-11-11，見「Schematic editing: power symbols, sch_move, sch_wire,
   run_erc, lib_register」）**
   * (a) `sch_move`：移動、旋轉已放置的零件。`sch_connect` 產生的短線和標籤要跟著零件移動，
     連線才不會斷。
   * (b) `sch_wire`：依座標點畫導線，交叉處自動放 junction。短線加標籤仍是預設做法。
   * (c) 電源符號：本版沒附 `power` 庫，在程式裡直接產生 GND / VCC / +3V3 / +5V 等常用電源符號
     （`sch_add_part lib_id="power:GND"`，或 `sch_connect` 指定電源網路時自動加上）。
   * (d) `run_erc`：在記憶體中的電路圖上跑 KiCad 的 ERC（`ERC_TESTER`），未存檔的內容也能查，
     做法比照 `run_drc`。`kicad-cli sch erc` 只讀檔案。
   * (e) `lib_register`：把專案裡的 `.kicad_sym` / `.pretty` 加進 `sym-lib-table` / `fp-lib-table`。

   **第二批：審查與製造輸出（已完成 2026-11-11，見「Review and fabrication: audit, export_fab」）**
   * (f) `audit`：用規則檢查，輸出報告，判斷交給 Agent。
     - 去耦電容：IC 的電源腳，同網路上有沒有電容；在 PCB 上算出電容到腳的距離。
     - 電源：每個電源網路有沒有來源（穩壓器或連接器），有沒有只接一端的網路。
     - ESD：接到連接器的訊號網路上有沒有 TVS / ESD 元件。
   * (g) `export_fab`：一次輸出 Gerber、鑽孔、座標檔（CPL）和 BOM，用 JLCPCB 的格式。
     直接處理編輯器裡的板子，不用先存檔；這些匯出程式本版都有保留。

   **第三批：JLCPCB 與元件庫**
   * (h) **（已完成 2026-11-11，見「lcsc_search: parts by specification」；CI 的 parts-index 要推上 main
     後才會跑）依規格搜料 `lcsc_search`（兩階段）。** JLCPCB 官方 API 的申請被拒（個人開發者門檻高），
     改用 [jlcparts](https://github.com/yaqwsx/jlcparts)（MIT）每天更新的資料：
     `https://yaqwsx.github.io/jlcparts/data/cache.zip` + `cache.z01`…（2026-11-11：5 個 50 MB 分卷 +
     31.8 MB，共約 282 MB；解壓後 `cache.sqlite3` 2.48 GB）。2026-11-11 下載實測：
     - 表 `jlc_components`：406 萬筆，有庫存 55.2 萬筆；`library_type` base 351 筆、`preferred` 985 筆。
       欄位有 `category` / `subcategory` / `mfr` / `package` / `manufacturer` / `description` /
       `stock`（JLC 庫存，資料日期當天）/ `price`（階梯價字串）/ `attributes`（JSON，例如
       `{"Capacitance":"100nF","Temperature Coefficient":"X7R","Voltage Rating":"16V"}`）。
     - 只保留有庫存的零件並建 FTS5 索引：360 MB，xz 壓縮後 39 MB，建置約 4 秒，查詢 0–1 ms。
     - 單純全文搜尋不夠：`10k 0603 1%` 找不到（描述寫的是 `10kΩ`），`AMS1117 3.3` 只靠描述碰巧命中。
       要從 `attributes` 解析出數值欄位（電阻 Ω、電容 F、電感 H、電壓、容差、介質、封裝別名）。
     - **階段 1（本機）：** KiCadD 自己的 GitHub Actions 每天抓 jlcparts，產生精簡索引（約 40 MB），
       發布成固定 tag 的 release asset；使用者第一次搜尋時下載，之後過期才更新。
       另一個做法是讓使用者自己下載 282 MB、在本機建索引（要 2.5 GB 暫存空間），較不建議。
       MCP 參數用結構化的（`category`、`value`、`package`、`voltage_min`、`tolerance`、`dielectric`、
       `basic_only`），另有 `keyword` 自由文字。SQLite 已是 KiCad 的相依套件；Windows（vcpkg）
       要確認有沒有啟用 FTS5，沒有的話改用數值欄位加索引。
     - **階段 2（即時確認）：** 前幾個候選用現有的 `lcsc_fetch refresh=true`（EasyEDA）取得今天的
       庫存與價格；注意那是 LCSC 庫存，JLC 組裝庫存以索引日期的數字為準。
     - 結果寫明資料日期與來源（jlcparts），不附帶也不轉發零件資料以外的東西。
     - PCB 報價（官方 API）暫不做。
   * (i)（已完成 2026-11-11）`lib_create_symbol`：給腳位清單（號碼、名稱、類型、方向），產生方框符號。
   * (j)（已完成 2026-11-11，見「New symbols and footprints」）參數化封裝：只做 SOIC / QFN / QFP / 0402–1206 / 排針等常見封裝；異形封裝仍由使用者在
     編輯器裡畫，立創有的零件優先用 `lcsc_fetch`。

7. **（(a)–(d) 已完成 2026-11-11，見「After the alpha.4 trial」；另修正一個桌面版當掉：Agent 新增 →
   Agent undo → 編輯器 Ctrl+Z）alpha.4 在 Windows 上試用 `pic_programmer`（2026-11-11）。** 背景擺件已確認：擺件期間編輯器可以照常操作，
   使用者在運算中拖動 U5，兩次結果都被捨棄、什麼都沒動。記憶體（5c）尚未量測。發現的問題：
   * (a) **結果比原本的擺放差也照樣套用。** 已佈線的成品板，原本線長 1489 mm，擺件後 1653 mm。
     板上零件都已擺好時，要把原本的擺放也算進比較，比原本差就不套用，並回報。
     （發布說明的「1753 → 1653 mm」是和 alpha.3 的擺件結果比，要寫清楚。）
   * (b) **擺件後沒提醒重新鋪銅。** DRC 437 個錯誤中，156 個 clearance 和 155 個 soldermask_bridge
     多半是鋪銅還維持舊的形狀。板上有鋪銅區時，結果要提醒先 `refill_zones` 再 `run_drc`，
     或直接自動重新鋪銅。
   * (c) **沒有拆線工具。** Agent 無法刪除走線，只能請使用者在編輯器裡做。新增 `delete_tracks`
     （全部 / 網路 / 區域），或在 `auto_place` 加 `rip_up=true`。
   * (d) **編輯器裡用 Ctrl+Z 撤銷 Agent 的修改後，`undo` 的訊息讓人看不懂。** kicadd 的歷史紀錄
     還留著「auto-place 62 parts」，`undo` 對 62 個零件各回報一行 `changed since; left as is`，
     Agent 因此誤以為零件還在擺件後的位置。安全上沒有問題（沒有蓋掉任何東西）。如果零件都已經
     回到修改前的位置，要改成一行「已在編輯器裡撤銷」，並移除這筆紀錄。

8. **（已完成 2026-11-12）alpha.5 在 Windows 上試用 `pic_programmer`。** 擺件後的 DRC 不再卡住
   （1.2 秒）；`auto_place` 結果比原本差時保留原擺放。發現並修正：
   * (a) `run_drc` 的類別統計是全板的，用了 `types` / `refs` 篩選時看起來像篩選沒生效。
     現在另加一行「符合篩選的數量」。
   * (b) `audit` 把固定孔（P101–P106，`MountingHole` 封裝）算成連接器。固定孔、光學定位點、
     測試點不再算（依符號名稱或封裝名稱開頭，J1 的 `DSUB-9_…_MountingHolesOffset` 仍是連接器）。
   * (c) **記憶體（5c）：** 每輪「`auto_place force` + `undo`」認可大小 +3.4 MB，20 輪線性增加。
     不是 Agent 的程式漏掉，是編輯器的 Ctrl+Z 歷史：每個 commit 存一份改到的封裝的複本
     （massif：全在 `BOARD_COMMIT::makeImage → FOOTPRINT::Clone`），Agent 的 `undo` 也是一個
     commit。KiCad 的 `max_undo_items` 本來就該限制它，但 `EDA_DRAW_FRAME` 另外宣告了同名的
     `m_undoRedoCountMax`，設定讀進那一個，裁切 undo 清單用的是 `EDA_BASE_FRAME` 那一個（永遠 0，
     不限）：上游的 bug，設定從來沒生效。已修正，KiCadD 的預設為 100 步（`max_undo_items` 0 =
     100，負數 = 不限）。Linux 桌面版實測（每輪兩次全板移動）：前 50 輪每輪 +4 MB，之後持平。
     Windows 實測（上限 5 步）：第 3 輪後每輪 +0.17 MB（舊版 +3.46 MB）。

9. **（已完成 2026-11-12）alpha.6 全工具試用（35 個）。** 33 個正常，發現並修正：
   * (a) **新的封裝庫 `add_footprint` 找不到。** `lib_create_footprint` / `lib_register` 寫入並重讀了
     fp-lib-table，但封裝庫的 adapter 是第一次用到才建立、在背景載入：剛註冊的庫還沒載入就回
     `not found`。`add_footprint` 現在先同步載入那個庫。
   * (b) **CPL 比 BOM 多。** 「不列入 BOM」的零件（P101–P106、JP1）仍在 CPL 裡，JLCPCB 上傳會對不上。
     現在兩邊都不列。
   * (c) **刪不掉一條導線。** `sch_delete wires=[[x, y]]`：點在導線上就刪那條線（經過轉角，到接腳、
     接點、標籤或分岔為止），留在空處的標籤和接點一起刪；`dangling=true` 刪所有一端懸空的線。
     `sch_disconnect` 也改成刪整條線，不再只刪接在腳位上的那一段。
   * (d) **`lib_create_symbol` / `sch_add_part` 不檢查封裝。** 指定的封裝不在庫裡時，結果附註說明
     （仍然建立：封裝可以之後再做）。
   * (e) 存檔會把檔案升級成本版格式（10.99），舊版 KiCad 可能打不開：寫進 `save_board` / `sch_save`
     的說明。
   * (f) 立創的被動元件（R、C、L、D、晶振等）腳位原本是 unspecified，改為 passive（新抓的零件）；
     `sync_pcb` 的 dry run 不再以錯誤狀態回傳，報告超過 25 行會註明還有幾行；Windows 上的錯誤
     訊息不再列 `/usr/share/kicad/footprints`；「編輯器忙碌中」會說明原因（對話框或進度視窗、
     哪個工具還在作用、拖曳中），試用時那兩次無對話框的拒絕原因未查明。

10. **（(a)–(e) 已完成 2026-11-12；(f) 劃掉 2026-11-18）使用感想（alpha.6，2026-11-12）：優化方向與新功能。** 試用的 Agent 認為查連線（`sch_netlist`、
   `query_net`、`sch_part` 直接給 KiCad 算好的結果）、每步回傳的局部 DRC、改編輯器記憶體（不和開著
   的檔案衝突、可 undo）、`auto_place` / `lcsc_fetch` / `audit` 是最大的價值；重複操作、缺的功能則
   不如寫腳本或關掉 KiCad 直接改檔。依試用者的優先順序：
   * (a) **佈線工具（最想要）。** 現在能刪走線不能加，板子佈不完。方向：用 KiCad 自己的推擠
     路由器（PNS）在 kiface 裡跑，`route` 依 pad 對 pad 或整個網路走線（walkaround / shove、
     依網路類別的線寬與間距），結果是一個 commit、可 undo；先做兩點之間與短網路，差分對、
     等長之後。不接外部的 Freerouting（Java、另一個行程）。
   * (b) **精簡輸出。** `undo` / `redo` / `move_footprints` / `auto_place` 預設只回摘要（幾個零件、
     線長、DRC 數），`detail=true` 才逐一列出座標；一輪「擺件 + undo」20 次時，逐顆列出的座標
     佔掉大半上下文。
   * (c) **批次操作。** 一次呼叫跑一串工具（`batch: [{tool, args}, ...]`，可設遇錯停止），每步只回
     一行；或常見的重複動作直接收多個目標（多數工具已收 refs 清單的保持）。
   * (d) **電路圖的 Agent undo / redo。** PCB 有自己的歷史紀錄，電路圖只能靠編輯器的 Ctrl+Z
     （無頭模式下沒有）。比照 PCB：Agent 的每個電路圖修改一筆，`undo` / `redo` 不影響使用者的
     修改。（刪除獨立導線已在第 9 項 (c) 完成。）
   * (e) **修改欄位與設計規則。** 電路圖零件的欄位（值、封裝、LCSC、DNP、不列入 BOM、自訂欄位，
     可一次多顆）；PCB 封裝的欄位；網路類別（線寬、間距、過孔）與網路指派；板子設定（最小線寬
     等）；銅箔區參數（間距、散熱焊盤、優先順序）。改完回傳受影響的 DRC。
   * ~~(f) 依賴 GUI 狀態：編輯器忙碌時的拒絕要少、要說明原因（第 9 項 (f) 已加原因）；
     `kicadd-mcp` 對忙碌已重試 10 秒，可再考慮排隊等使用者結束互動工具後自動套用。~~
     劃掉（2026-11-18）：之後的試用都沒再遇到；原因可能不是這裡推測的，再遇到時重新展開。
   完成的部分：(b) `detail` 參數，預設超過 8 顆零件只列 5 顆、局部 DRC 超過 10 筆附分類統計、
   `auto_place` 只列 15 個編號；(c) `batch`（steps、repeat、stop_on_error、show）；(d) `sch_undo` /
   `sch_redo`：`KICADD_SCH_COMMIT` 在 `Stage()` 記下每個增刪改的物件（含 KiCad 推送時清理動作改到的
   導線、接點）的修改前與修改後複本，undo 依 UUID 找回、比對「之後被改過」再用 `SwapItemData` 還原；
   (e) `sch_set_fields`、`pcb_set_fields`（`FP_STATE` 加欄位與屬性，沿用 PCB 的 undo；編輯器的畫面
   把封裝欄位當成獨立物件，增刪欄位時重新登記）、`get_rules` / `set_rules`（`kicadd::rules::STATE`
   整份快照，可 undo，改完前後各跑一次 DRC）、`zones`。
   (a) 佈線（和試用者討論後的範圍：不是自動佈線器，只代替手動重複的部分）：`route`、`route_short`、
   `fanout`。`kicadd::route::SESSION` 在 kiface 裡用 KiCad 的 PNS（walkaround，不推擠既有走線），
   同步一次 world 後連續佈多條，後面的會繞開前面的；PNS 交出的走線由自己的 `PNS_KICAD_IFACE_BASE`
   子類別收下，不直接進板子，最後一個 commit、一筆 undo（`HISTORY_ENTRY::tracksAdded`）。
   線寬、via、間距、禁止佈線區、板邊都來自 PNS 的規則解析（和互動式佈線相同）；PNS 不管的孔對孔距離、
   銅碰到挖孔另外檢查，違反的那條當場從 session 拿掉並回報。回應附長度與直線距離比、線段數、via 數、
   最窄間距（和什麼）；失敗時附走到哪裡、被什麼擋住。`route`：pad 對 pad、點，或省略 `to` 時接
   最近的飛線；`waypoints`（`[x, y, "B.Cu"]` 在該點打 via 換層）、`via: [x, y]`。`route_short`：
   依直線長度由短到長，兩端都是通孔時先 F.Cu 再 B.Cu，`max_length`、`dry_run`。`fanout`：SMD 焊盤
   接到另一層同網路的銅箔區（跳過通孔焊盤與已接上的，沒有銅箔區就警告），via 必須落在鋪好的銅裡，
   完成後重新鋪銅。上游改動：`PNS::ROUTER` 解構時把全域 instance 還給編輯器自己的佈線器
   （桌面版裡兩個並存）。測試：`client/route_e2e.py`（pic_programmer 加一塊禁止佈線區、StickHub）、
   `desktop_e2e` [5d]。
   使用說明寫成 skill：`skills/kicadd/SKILL.md`（工具怎麼搭配、各工作流程、陷阱），release 時放進
   zip 的 `share/kicadd/skills/kicadd`，並另外附 `kicadd-skill.zip`（Claude Desktop 上傳用）。
   試用者建議的分工（寫進使用說明）：了解設計、審查、擺件、局部修改用 kicadd；大量欄位或資料
   修改在 KiCad 關閉時直接改檔，再用工具或 `kicad-cli` 驗證；批次、重複或無介面的工作（DRC、
   ERC、匯出、壓力測試）用 `kicad-cli` 或腳本。

11. **（已完成 2026-11-13）alpha.8 試用（佈線工具 + 6 項修正，評分 7.5 → 8.5）。** 6 項修正都已生效；
   新問題與建議都已處理：
   * `sync_pcb` 一筆 Agent undo：同步前把所有封裝複製一份（`copyOf`）、記下走線與銅箔區的網路，
     同步後比對成 `HISTORY_ENTRY` 的 `added` / `removed` / `replaced`（整顆換回，`matches` 比對
     形狀、欄位、屬性、位置、焊盤網路）/ `netChanges` / `netsCreated`（undo 後沒人用的網路移除）。
   * 重複編號：符號的封裝還不在板上、板上卻已有同編號的封裝（手動放的）時，`sync_pcb`（含 dry run）
     警告；`board_summary` 帶 `duplicate_refs`，`run_drc` 與 `export_fab` 也警告。
   * `export_fab` 的 `problems`：重複編號、板框外的零件（原點與本體中心都不在板框內），列在最前面。
   * `add_footprint lcsc=`：被動元件的 Value 用 EasyEDA 的 Value 參數（和符號端相同）。
   * 佈線：`from=[x, y]` 在焊盤內時從該點出線；焊盤旁太擠時提示改細線寬或焊盤內的出線點；
     `route`（自動終點）與 `route_short` 的目標佈不到時改試同一組的焊盤與過孔（由近到遠 4 個）；
     走線、過孔終點附座標；換層的線列出各層（`F.Cu -> B.Cu`）；`fanout` 沒有銅箔區的網路合併成一行。
   * 順手修正：`GetConnectedItems( pad, { PCB_ZONE_T } )` 把型別當成旗標傳入（第二個參數是 flags）。
   測試：`sch_edit_e2e`（重複編號、undo / redo、改值 undo）、`route_e2e`（焊盤內出線、太擠的提示、
   JP1 的終點備案、層的順序、fanout 警告）。未處理：`delete_footprints` 留下的空網路（存檔時無影響）。

12. **（(a) 已完成 2026-11-13；(b)(c)(i)、(d) 的縫合過孔與淚滴、(h) 的 export_fab DRC 檢查已完成 2026-11-14，見第 14 項；其餘待做）從空白專案一路做到下單（alpha.8 試用後的建議，2026-11-13）。** 依試用者的順序（第 1 項
   「sync 可 undo、重複編號、出貨前檢查」已在第 11 項完成），附評估：
   * (a) **板子設定（最大缺口）。** 現在只能改既有的東西。
     - 板框：矩形 / 圓角矩形（Edge.Cuts 的 `PCB_SHAPE`），挖槽、固定孔（`MountingHole` 由
       `lib_create_footprint` 產生，避免用官方庫）。工作量小。
     - 新建銅箔區：`zones` 加 create（網路、層、板框或指定多邊形、優先順序），建完重鋪。工作量小。
     - 疊層與層數：2 / 4 層、板厚、銅厚（`BOARD_STACKUP`）；加層要處理既有走線與銅箔區。中等。
     - 廠商製程預設：`set_rules preset="jlcpcb_2layer"` 等，數值依 JLCPCB 公開的製程能力自己整理
       成表（最小線寬、間距、孔徑、環寬、孔到板邊）。工作量小，要註明數值的日期。
   * (b) **批次配對 LCSC 料號。** 依 Value + 封裝用 `lcsc_search` 的本地索引找 basic 料號（電阻、電容、
     電感、LED 先做），dry run 列出候選，確認後一次寫進 LCSC 欄位（電路圖，再 sync）；整份 BOM 的
     庫存、價格、停產檢查沿用 `lcsc_fetch` 的即時查詢。中等。
   * (c) **出圖給 Agent 看。** 整板或某區域輸出 PNG / SVG（沿用遠端檢視的 renderer 或 SVG plotter），
     MCP 以 image 內容回傳，可選圖層（銅、絲印、Fab）與高亮的零件。中等，價值高（絲印重疊、方向、
     美觀現在只能靠座標）。
   * (d) **佈線補強。**（依電流算線寬已完成 2026-11-17：`set_rules` 的 `current`，見「Audit on the board」）縫合過孔（GND，依格距、避開其他網路、落在兩層銅裡）；淚滴（用上游的
     teardrop 產生器）；依電流算線寬（IPC-2152 自己實作公式，結果寫進網路類別）；差分對、等長之後
     （PNS 有 diff pair / meander，但要另外包）。從焊盤內任一點出線已在第 11 項完成。
   * (e) **（已完成 2026-11-17，見「Audit on the board」）審查擴充（`audit`）。** 電源網路線寬對電流；高壓網路間距（例如 VPP 13 V，依 IPC-2221
     表）；絲印壓焊盤；板外零件（`export_fab` 已有）；測試點。
   * (f) **（已完成 2026-11-17，見「board_diff」）設計比對（diff）。** 和上次存檔（或指定檔案）比：零件（增刪、位置、值、欄位）、網路、
     走線數與長度。另外載入一份 `BOARD` 依 KIID 比對。中等。
   * (g) **電路圖。** 重新編號並同步到板子（KiCad 的 annotate；板子端 `sync_pcb` 依路徑對應，編號會
     跟著改）；整理排版：先做「相關零件排在一起」，全自動排版難度高、延後。
   * (h) **製造輸出。**（絲印整理已完成 2026-11-17，見「silk_tidy」）絲印整理（編號移到不重疊、不壓焊盤的位置）；電路圖 PDF、組裝圖；STEP 需要
     OpenCascade，精簡版目前沒有編進去（`KICADD_NO_OCC`），要另外評估大小；`export_fab` 在 DRC
     未清乾淨時警告（或 `strict=true` 時拒絕）。
   * (i) **符合板廠的實際疊層。** `board_setup stackup="jlc04161h-7628"` 之類：各層厚度、介電常數
     依 JLCPCB 的疊層頁自己整理成表（註明日期），之後才能算控制阻抗的線寬。小。
   建議順序：(a) 板框與新建銅箔區 → 製程預設與疊層 → (b) 批次配對料號 → (c) 出圖 → (d) 縫合過孔、
   淚滴 → 其餘。(a) 前兩項完成後，Agent 就能從空白專案做到下單。
   完成的部分 (a)：`board_outline`（Edge.Cuts 的 `PCB_SHAPE` 矩形 / 圓角矩形 / 圓，取代原本板層級的
   Edge.Cuts；挖槽必須在板內；固定孔是程式產生的封裝 H1..：NPTH，或鍍銅 1.8 倍孔徑並可接網路，
   不進 BOM / CPL、Board only，加一圈 courtyard）；`zones` 的 `create`（`ZONE_SETTINGS` 預設值、
   板框最大的那一塊或指定點、預設 F.Cu + B.Cu）；`board_setup`（`src/pcb/kicadd_setup.*`：
   `kicadd::setup::STATE` = 銅層數、啟用層、板厚、`BOARD_STACKUP`；改層數或厚度時暫時改設定、用
   `BuildDefaultStackupList` 重建，再設銅厚、介電層平分剩下的厚度；減層前檢查被移除的層是空的；
   桌面版重建圖層列表）；`set_rules preset`（`kicadd::setup::Preset`，JLCPCB 標準製程，數值依官方
   製程能力頁、2026-11，比絕對極限略保守；Default 類別調到不低於最小值；絲印字高 / 筆畫加進
   `kicadd::rules::STATE`）。Undo：`HISTORY_ENTRY` 加 `itemsAdded` / `itemsRemoved`（板上圖形與
   銅箔區，依 KIID，網路存名稱）與 `setupBefore` / `setupAfter`。測試：`client/setup_e2e.py`（空白
   專案到 4 層板與製造檔）、`desktop_e2e` [5e]（編輯器裡改層數、建內層、Ctrl+Z、undo）。

13. **（已完成 2026-11-14）alpha.9 試用（4 個新功能 + 7 項修正都可用；4 個要修的問題）。**
   * `zones` 的工具說明沒有提到 create：說明改成先講新建（兩個例子），`create` 的 schema 列出每個
     屬性。
   * `sync_pcb` 的重複編號警告建議用 `pcb_set_fields` 改編號，但它拒絕改 Reference：
     `handleSetFields` 接受 `Reference`（不能和其他零件重複，同一次呼叫裡互換可以；兩顆同編號時
     選沒有電路圖路徑的那顆；來自電路圖的零件附註「下次 sync 會改回來」）。`FP_STATE` 的欄位含
     Reference，undo 會還原。`MoveResponse.notes = 17`。
   * `board_outline` 不檢查衝突：位置上已有孔（任何零件的鑽孔焊盤）的新固定孔不放；孔壓到零件
     （courtyard / 焊盤）、孔或挖槽穿過走線、新板框外的走線，寫進
     `BoardOutlineResponse.problems = 8`。鍍銅孔不算同網路的走線。
   * `zones create` 不提醒重疊：沒給 priority 時，落在其他網路較大的銅箔區裡就排到它上面一級；
     和其他網路的銅箔區重疊且優先順序相同時警告（KiCad 這時用 UUID 決定誰贏），附
     `zones ids=[...] priority=N`。`ZonesResponse.notes = 4`，`ZoneCreate.priority` 改 optional。
   * undo / redo 動到銅箔區、板框、層數後，回應註明銅箔是舊的（`noteStaleFills`）。
   * 測試時發現：`netFor` 新建的網路沒有套用依名稱指定的網路類別（要重新載入才有），`route` 用
     Default 的線寬與間距、DRC 用指定的類別。新建時就 `SetNetClass( GetEffectiveNetClass )`。
   * 待做（記在第 12 項 (i)）：`board_setup` 用的是 KiCad 預設疊層；控制阻抗需要符合 JLCPCB 實際
     疊層（例如 JLC04161H-7628）的選項，各層厚度與介電常數要依官方疊層頁整理。
   測試：`setup_e2e`、`fab_e2e`、`sch_edit_e2e` 各加一段。

14. **（已完成 2026-11-14）第 12 項的建議順序 1–5。**
   * `export_fab`（第 12 項 (h) 的一部分）：鋪銅後跑完整 DRC（`RunFullDrc`），錯誤數依類別列在最前；
     `strict=true` 時有 DRC 錯誤、重複編號、板框外零件就不寫檔（`ExportFab.check_only` 只算
     `FabProblems`）；`drc=false` 跳過。
   * `lcsc_match`（(b)，MCP 端組合 `GetSchSummary` / `LcscSearch` / `SchSetFields`）：依值 + 封裝分組，
     R / C / L / FB / LED 的貼片封裝（封裝名稱裡的 0402… 尺寸）；值裡的電壓、容差、介質當條件；
     LED 依顏色（排除描述有 White 的「黃色透鏡白光」）；磁珠用 `600Ω@100MHz` 關鍵字。選中的那顆
     即時查一次（不好再查後兩顆）。順手修正 `lcsc_search`：同時給 category 和 keyword 時 SQL 欄位
     名稱不明確（`ambiguous column name: category`），條件改用 `p.` 前綴。
   * `render_board`（(c)，`src/pcb/kicadd_picture.cpp`）：上游的 `PNG_PLOTTER`（cairo）+
     `PlotBoardLayers`，自訂半透明配色、孔用背景色挖空；再疊上網路高亮、飛線、零件框、編號、
     mm 尺規。MCP 的 `TOOL_RESULT.image` 以 image 內容回傳（base64 PNG）。Jetson 板全圖 2.1 秒。
   * `stitch_vias` / `teardrops`（(d)）：縫合過孔用 `route::SESSION::PlaceVia`（和佈線同一套間距、
     孔距、板邊檢查），2 mm 格的空間索引擋焊盤 / 走線 / courtyard / 禁止區；沒有過孔的銅島各補一個。
     淚滴只切換焊盤 / 過孔的 teardrop 開關，淚滴區域由 `BOARD_COMMIT` 自己建立和更新；undo 記在
     `HISTORY_ENTRY::teardropFlags`。
   * `board_setup stackup=`（(i)）：`kicadd::setup` 的 JLCPCB 疊層表（jlcpcb.com/impedance，
     2026-11-14：4 層 18 種、6 層 8 種，1.6 mm），多張 prepreg 用介電層的 sublayer，
     `m_HasDielectricConstrains` 打開。下單頁（cart.jlcpcb.com）的 Dk 不同，寫進回應的 note。
     未收：用 2313 prepreg（Dk 未列）和三片 core 的 6 層疊層。
   測試：`fab_e2e`（DRC、strict、render_board）、`match_e2e`（新）、`copper_e2e`（新）、`setup_e2e`、
   `desktop_e2e` [1]（編輯器裡出圖）。
   剩下：(d) IPC-2152 線寬、差分對 / 等長；(e) audit 擴充；(f) 設計比對；(g) 重新編號、排版；
   (h) 絲印整理、PDF、STEP；第 10 項 (f) 忙碌時排隊。

15. **（已完成 2026-11-14）alpha.10 試用（4 個新工具、6 項修正都可用；6 個小問題）。**
   * 認不得的參數被靜默忽略（`zones create` 給 `area` 建出全板銅箔區）：`MCP_SERVER::handleToolsCall`
     依工具的 inputSchema 檢查參數（含巢狀物件，`additionalProperties` 的不檢查），不認得就回錯誤並
     列出可用的。順便發現 `desktop_sch_e2e` 給 `sch_netlist` 的 `refs` 一直被忽略。`zones create` 加 `rect`。
   * `add_footprint like=` 的複製品帶著原零件的電路圖路徑（`copyAsNew` 沒清 `m_path` / sheet 名稱）。
   * `add_footprint` 的 undo 不移除新網路：記進 `HISTORY_ENTRY::netsCreated`（沿用 sync_pcb 的處理）。
   * `render_board` 的 `silk` 原本包含近側銅層，改成阻焊層；層名稱用 `BOARD::GetStandardLayerName`，
     自訂名稱放括號。
   * `lcsc_match` 的庫存：JLC 組裝庫存（索引日期）／現在能否組裝／LCSC 零售庫存分開寫；候選數量
     寫成 "first of N matching parts"；即時檢查以「JLCPCB 能組裝」為準，不看 LCSC 零售庫存。
   * 疊層板厚：JLCPCB 表上各層加總 4 層 1.45–1.65 mm、6 層 1.52–1.59 mm（標稱 1.6 mm），寫進回應的
     note 和工具說明。
   測試：`fab_e2e`（未知參數、rect、複製品、網路 undo、silk）、`match_e2e`、`setup_e2e`、`desktop_sch_e2e`。

16. **（已完成 2026-11-14）電路圖出圖 `sch_render`。** `src/sch/kicadd_sch_render.cpp`：切到要畫的圖紙
   （`SetCurrentSheet` + `UpdateAllScreenReferences`，畫完還原，階層圖紙的編號依路徑）、`SCH_RENDER_SETTINGS`
   照 `kicad-cli sch export` 的設定、`PNG_PLOTTER` + `SCH_SCREEN::Plot`；`frame=true` 加 `PlotDrawingSheet`。
   疊上零件框（`GetBodyAndPinsBoundingBox`）、網路（`SCH_CONNECTIVITY` 依路徑查導線、標籤、腳位、
   圖紙腳位的網路名稱；`VPP` 也對到 `/VPP`、`/Sheet/VPP`）和 mm 尺規（格距取 1.27 mm 的倍數）。
   預設範圍是圖上有東西的地方加 5 mm，不是整頁。測試：`fab_e2e`、`desktop_sch_e2e`。
   同時把 `render_board` 改名為 `board_render`（PCB 工具 `board_`、電路圖工具 `sch_` 開頭，成對），
   不留別名；第 14、15 項記的是改名前的名稱。
   alpha.11 試用回報後（2026-11-17）：`frame=true` 優先於 zoom（給了 `refs` / `nets` 仍出整頁，只標示不放大；
   之前子圖紙上帶 `refs` 時會放大到零件，看起來像沒有圖框）；`area` 裡沒有任何圖元時回應註明
   「nothing drawn in this area」並附頁面大小。MCP `serverInfo.version` 改成 `KICADD_VERSION`
   （`cmake/kicadd.cmake`，隨發版調整）加工具清單的雜湊（`0.1.0-alpha.12+t54.xxxxxxxx`），工具或參數一改版本就不同，
   讓依版本快取工具清單的客戶端重新抓。

保留不動：專案管理器的 Version Control（Git）面板。

## License

GPL-3.0-or-later (same as KiCad). Konnect (AGPL-3.0-only) is used as design reference only;
do not copy its code into this tree.

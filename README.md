<p align="center">
  <img src="resources/icon/kicadd.svg" width="84" alt="KiCadD logo" />
</p>

<h1 align="center">KiCadD</h1>

<p align="center">
  <b>KiCad with an AI co-designer built in.</b><br/>
  A trimmed build of KiCad with a native MCP server — edit schematics, pick LCSC parts, place, route, check, and export fabrication files alongside Claude, Antigravity, or any MCP client.
</p>

<p align="center">
  <a href="#why-kicadd"><b>Why KiCadD</b></a> ·
  <a href="#highlights"><b>Highlights</b></a> ·
  <a href="#quick-start"><b>Quick start</b></a> ·
  <a href="#what-it-does"><b>What it does</b></a> ·
  <a href="#benchmark"><b>Benchmark</b></a> ·
  <a href="docs/GUIDE.en.md"><b>Guide</b></a> ·
  <a href="README.zh-TW.md">繁體中文</a>
</p>

<p align="center">
  <img src="docs/images/session.gif" alt="Left: the agent's MCP calls. Right: KiCad drawing an SHT40 sensor on the schematic, placing it, and routing it on the board" />
</p>

<p align="center">
  <sub>Recorded on Windows: Claude Code adds an SHT40 sensor to an open 4-layer board — from schematic sheet to routed tracks — finishing with 0 ERC and 0 DRC errors (3x speed, waits trimmed).</sub>
</p>

## Why KiCadD

| Feature | What you get |
|---|---|
| **Native stdio MCP, direct to KiCad** | `kicadd-mcp` drives KiCad's own router, zone fill, and DRC directly over stdio — no Python environment, bridge daemon, or extension to install inside KiCad. |
| **Desktop co-editing + headless CI** | Watch edits land live in the open editors (logged in the Co-pilot panel, undoable with `Ctrl+Z`), or run headless on a server with a live browser view. |
| **LCSC parts ready for ordering** | Search by spec, fetch symbol, footprint, and 3D model together, see stock and price while choosing, and export JLCPCB Gerbers, BOM, and CPL with no plugins. |
| **Real checks & faster runs** | Built-in `audit`, ngspice, PDN impedance, and reflection analysis — finishing ~2x faster with fewer tokens than Konnect in our benchmark ([details](#benchmark)). |

## Highlights

These screenshots come from a 4-layer RP2040 board that an agent designed from a one-page spec using KiCadD (LCSC parts, placement, routing, 0 DRC errors).

| Readable schematics with real LCSC parts | 3D view with models fetched from LCSC |
|---|---|
| ![Sensor sheet drawn by the agent in the Schematic Editor](docs/images/schematic.png) | ![The board in the 3D viewer](docs/images/board-3d.jpg) |
| **Live browser view (board, schematic, agent log)** | **PDN impedance vs. ngspice (Samsung SPICE models)** |
| ![The board in the browser view](docs/images/browser.png) | ![Impedance of the 3.3 V rail against frequency](docs/images/pdn.png) |

<details>
<summary>More details: live desktop co-editing & PDN comparison notes</summary>

**Live desktop co-editing.** The agent updates the board you already have open. Every action is logged in the **Co-pilot panel**, `Ctrl+Z` reverts edits like your own (zone refills are a separate undo step), and toggling *Pause agent edits* switches the agent to read-only.

![Agent edits appearing on the open board and in the Co-pilot panel](docs/images/agent-edits.gif)

**PDN model comparison.** Above, the 3.3 V rail impedance at the MCU computed from actual placement and routed traces (`pdn`) is plotted against ngspice using Samsung's SPICE models at 3.3 V bias. Both curves share the same extracted mounting inductance and assumed regulator (2 mΩ + 20 nH). The first peak is 613 mΩ (`pdn`) vs. 806 mΩ (Samsung models), mainly because the 10 µF capacitor loses more capacitance under DC bias than `pdn` estimates. This is a model comparison — the board has not been measured on hardware. Reproduce it with [`ci/pdn_spice.py`](ci/pdn_spice.py).

</details>

**Actionable tool feedback.** When a route cannot fit, the server explains what is in the way and what parameter to change instead of just failing:

```text
U1.22 -> via +3V3: not routed: blocked on the way to via +3V3; the way out of U1.22 is tight at
width 0.4: try a narrower width ...; in the way: track +1V1 (F.Cu) (at 128.75,116.9)
```

## Quick start

> **Before trying on an existing project:** KiCadD saves in KiCad nightly (`10.99`) format, which KiCad 9 / 10 cannot open (KiCad 11 can). **Try it on a copy first.** See [Compatibility & tradeoffs](#compatibility--tradeoffs) below for details.

### 1. Download

| Platform | Package |
|---|---|
| Windows x64 | `kicadd-windows-x64.zip` from Releases — unzip and run `bin\kicad.exe` (unsigned; SmartScreen warns once) |
| macOS (Apple silicon, 15+) | `kicadd-macos-arm64.dmg` — unsigned, run `xattr -dr com.apple.quarantine /Applications/KiCadD.app` once |
| Linux x86_64 | `kicadd-linux-x86_64.AppImage` (glibc 2.39+) — run directly for the GUI, or unpack once for MCP: `./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD` |

Settings are stored in KiCad nightly's `10.99` directory, so an existing KiCad 9 / 10 installation stays untouched.

### 2. Connect your agent

**Claude Code** (replace the path with your install location):

```sh
claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio
# macOS: /Applications/KiCadD.app/Contents/MacOS/kicadd-mcp
# Linux: ~/KiCadD/AppRun mcp --stdio
```

**Antigravity CLI** (same paths as above):

```sh
agy mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio
```

**Claude Desktop:**

```json
{
  "mcpServers": {
    "kicadd": {
      "command": "C:\\KiCadD\\bin\\kicadd-mcp.exe",
      "args": ["--stdio"]
    }
  }
}
```

**Install the skill** so your agent knows how the 69 tools fit together: copy `skills/kicadd` to `~/.claude/skills/` (Claude Code) or `~/.gemini/config/skills/` (Antigravity CLI), upload `kicadd-skill.zip` (Claude Desktop), or point other clients at the MCP resource `kicadd://skill`.

### 3. Try a prompt

```text
Add a USB-C connector with ESD protection to the open schematic using LCSC parts only.
Sync it to the PCB, place it near the bottom edge, route it, and verify with ERC and DRC.
```

Or on an existing board:

```text
Open this board, run an audit, and walk me through the three most important issues to fix.
```

See **[docs/GUIDE.en.md](docs/GUIDE.en.md)** ([中文](docs/GUIDE.md)) for headless mode, CI usage, the browser view, and the Co-pilot panel.

## What it does

69 MCP tools covering the full KiCad workflow. Full reference: **[skills/kicadd/TOOLS.md](skills/kicadd/TOOLS.md)**.

| Scenario | Capabilities |
|---|---|
| **Schematics & hierarchy** | Place LCSC or custom library parts, wire hierarchical sheets, annotate, run ERC, export PDF |
| **LCSC / JLCPCB sourcing** | Search by spec, match a BOM to LCSC numbers, fetch symbols, footprints, 3D models, stock, and pricing |
| **Board setup & placement** | Schematic sync, auto-placement (decoupling near ICs, edge connectors facing out), JLCPCB rules, stackups, impedance widths, pours, keepouts |
| **Interactive routing** | Route one connection at a time using KiCad's own shove/walkaround router (`route`, `route_short`), plus fanout, via stitching, and teardrops |
| **Design checks & audit** | `audit` checks decoupling, ESD, current/width, clearance, return paths, plane splits, diff-pair skew, length matching, IR drop, crosstalk, impedance, and silkscreen — alongside DRC and saved-file diffs |
| **Simulation & SI/PI** | `simulate` (ngspice), `pdn` (rail impedance from board geometry), `reflection` (signal edges on routed tracks) |
| **Fabrication output** | JLCPCB Gerbers, drill, BOM, CPL, assembly drawing PDF, hand-solder list, and 3D renders |
| **External schematic PDFs** | Read third-party schematic PDFs with no project files: `pdf_find`, `pdf_render`, and `pdf_nets` to reconstruct parts, pins, and nets for review |

## Architecture & design choices

![Architecture: the AI agent talks MCP to kicadd-mcp, which drives KiCad on the desktop or headless](docs/images/architecture.svg)

- **The MCP server calls KiCad directly, with no Python in between.** `kicadd-mcp` is a native program. Your agent starts it over standard stdio and uses KiCad's own router, zone fill and DRC, and the edits show up on your screen at once.
- **No built-in autorouter, by design.** Agents route one connection at a time, or import an external router's output as a single checked, undoable batch (`add_tracks`). Differential pairs and length matching are checked automatically, then tuned manually with KiCad's native tools.
- **Measurements, not arbitrary verdicts.** Checks return real numbers and summaries. They only flag pass/fail against limits the agent explicitly provides (e.g. `skew {"*USB*": 0.15}`). Replies stay concise to save tokens.

## Benchmark

Claude Opus 5.6 (Claude Code) and Gemini 4 Neon (Antigravity CLI) each designed the same 4-layer ESP32-S3 board from a one-page spec, using KiCadD and [Konnect](https://github.com/mixelpixx/Konnect) (3 runs each, 12 boards total). All 12 passed official KiCad ERC and DRC with 0 errors.

![KiCadD vs. Konnect benchmark: time and output tokens](docs/images/benchmark.svg)

KiCadD finished faster with fewer tokens; Konnect produced tidier placement. *Tested with KiCadD `beta.30` vs. Konnect `0.26.0-rc.2` on 2027-01-01 (we wrote the spec and judged the boards ourselves; not re-run on this release; small sample, no boards fabricated).* Full data, method, and caveats: **[docs/BENCHMARK.md](docs/BENCHMARK.md)**.

## Compatibility & tradeoffs

### 1. The MCP server needs the KiCad inside KiCadD

The agent features are built into the editors, so the MCP server only connects to our modified KiCad (based on the `10.99` development version). The download includes it. There is nothing else to install, and it runs side by side with an official KiCad 9 / 10.

| Official KiCad | Opens files saved by KiCadD | Works with KiCadD's MCP server |
|---|---|---|
| **KiCad 9 / 10** | No (the file format is newer) | No |
| **KiCad 11** (tested with RC1) | Yes | No |

### 2. No Python, so existing KiCad plugins do not work

KiCadD leaves out Python, the plugin menus and the Plugin and Content Manager. **Tools that run as KiCad plugins cannot be used**, such as InteractiveHtmlBom, the Freerouting plugin or Fabrication Toolkit.

- **Already built in:** Gerbers, BOM and CPL for JLCPCB, with no plugin needed.
- **If you must use a plugin:** open the same files in official KiCad 11 and run it there.

### 3. Parts come from LCSC, not KiCad's standard libraries

KiCadD ships without KiCad's standard libraries. You choose parts from LCSC instead, so they have real part numbers from the start and there is nothing to fill in later when you order from JLCPCB.

| | Official KiCad | KiCadD |
|---|---|---|
| **Choosing a part** | Pick a generic symbol from the standard libraries | Search by spec, or enter an LCSC number |
| **Symbol, footprint, 3D model** | Assign the footprint yourself | Fetched together, with the footprint already assigned |
| **Part number, stock, price** | Look them up and type them in | Shown while choosing; the number goes into the BOM |

- **Where the data comes from:** specs, stock and prices come from [jlcparts](https://github.com/yaqwsx/jlcparts). We rebuild the search index daily; your copy updates automatically when you search and it is more than 7 days old. Symbols, footprints and 3D models come from EasyEDA. Always check parts against the datasheet before you order.
- **Your existing work:** you can add your own libraries, create parts with `lib_create_symbol` / `lib_create_footprint`, and projects using KiCad's standard libraries still open.

### Other limits

- **Single project:** one project per MCP server at a time.
- **EasyEDA rate limits:** serves roughly 17 new parts every few minutes before pausing for ~2 minutes. During cooldown, chip resistors, capacitors, and LEDs are generated locally without 3D models.
- **EasyEDA footprints & silkscreen:** silkscreen line widths vary across vendor footprints. Official KiCad 11's DRC may warn about thin lines; KiCadD counts them in `audit` instead (copper and soldering are unaffected). Swap in your own footprints where cosmetics matter.
- **Trimmed build & exports:** no OpenCASCADE (VRML 3D only — no STEP/GLB/STL), no ODB++/IPC-2581, and no simulator window. BOM exports LCSC part numbers (manufacturer part numbers stay in schematic fields).
- **Schematic PDFs:** `pdf_nets` reconstructs a netlist from vector drawings for review — it is not a native design file. There is no OCR for scans, and fonts with broken Unicode maps (common in CJK) render as `�`.

## Build from source

<details>
<summary>Show CMake build and test commands</summary>

KiCadD is a small patch plus additional sources built on top of KiCad master:

```sh
git clone https://gitlab.com/kicad/code/kicad.git
cd kicad && git apply ../KiCadD/patches/0001-kicadd-hooks-and-api-server-wakeup.patch && cd ..
cmake -S kicad -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DKICAD_BUILD_QA_TESTS=OFF -DKICAD_BUILD_I18N=OFF -DKICAD_USE_SENTRY=OFF \
      -DKICADD_DIR=$PWD/KiCadD
ninja -C build kicad-cli pcbnew_kiface eeschema_kiface kicadd-mcp

# Headless: board in memory, MCP server attached via socket
KICAD_RUN_FROM_BUILD_DIR=1 build/kicad/kicad-cli api-server --socket /tmp/kd.sock board.kicad_pcb
build/kicadd-mcp --socket /tmp/kd.sock --stdio
```

Run end-to-end tests (headless + desktop) with `python3 -I client/run_all.py`. A few tests use the Python client, which requires its own venv and generated protos:

```sh
python3 -m venv KiCadD/.venv
KiCadD/.venv/bin/pip install "protobuf>=4.21,<5" pynng
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=kicad/api/proto \
       $(cd kicad/api/proto && find . -name '*.proto' | sed 's|^\./||')
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=KiCadD/proto kicadd/board.proto
```

</details>

## Credits, data and license

- **Acknowledgements:** built on [KiCad](https://www.kicad.org/); part search powered by [jlcparts](https://github.com/yaqwsx/jlcparts) (MIT); thanks to [Konnect](https://github.com/mixelpixx/Konnect) for design inspiration and serving as a reference in our benchmark.
- **Part data:** footprints, symbols, and 3D models come from the JLCEDA / EasyEDA library via KiCad's EasyEDA importer, and the search index is built from [jlcparts](https://github.com/yaqwsx/jlcparts) (MIT). KiCadD is not affiliated with LCSC, JLCPCB, or EasyEDA. Always double-check footprints against datasheets before ordering.
- **License:** GPL-3.0-or-later, matching KiCad. PDF tools bundle [PDFium](https://pdfium.googlesource.com/pdfium/) (BSD-3-Clause / Apache-2.0 via [pdfium-binaries](https://github.com/bblanchon/pdfium-binaries)), and chart lettering is derived from Liberation Sans ([SIL OFL 1.1](resources/licenses/plot-font-OFL.txt)). Full third-party license files ship inside each release package under `licenses/`.

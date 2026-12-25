# <img src="resources/icon/kicadd.svg" width="48" align="top" alt=""> KiCadD

**KiCad with an AI co-designer.** KiCadD is a trimmed build of KiCad with an MCP server, so an
agent (Claude, Cursor, any MCP client) can draw the schematic, pick parts, place the board, route,
check it and prepare fabrication files with you, in the same editors you use.

- **Desktop co-editing.** Open your project in the KiCadD editors. Each agent edit is one ordinary
  undo step (Ctrl+Z). A Co-pilot panel lists what the agent did and has a pause switch.
- **Headless.** Run it on a server with no display for reviews, fabrication outputs, batch edits
  and CI. A browser view shows the board and schematic live.
- **68 tools.** They cover the schematic, LCSC / JLCPCB parts, placement, routing one connection
  at a time, checks and simulation, and fabrication.

> **Status: beta.** Files are saved in the KiCad nightly (10.99) format, which KiCad 9 / 10
> releases may not open. **Try it on a copy of your project.**

## What it does

| Area | Tools (a few) |
|---|---|
| Schematic | Add parts by LCSC number or from your libraries, connect and wire, hierarchical sheets, ERC, annotate, PDF export |
| Parts | Fetch an LCSC part (footprint, symbol, 3D model, stock, price); search by specification; match a BOM to LCSC numbers |
| Board | Sync from the schematic, automatic placement (decoupling next to its IC, edge connectors facing out), net classes and JLCPCB rules, stackups, controlled impedance widths, zones |
| Routing | `route` and `route_short` lay one connection at a time with KiCad's own router (shove, walkaround); fanout, via stitching, teardrops |
| Checks | `audit`: decoupling, ESD, current against track width, voltage against clearance, return paths and plane splits, diff pair skew / gap, length matching, DC IR drop, crosstalk screen, impedance along the track, silkscreen. Plus DRC and a diff against the saved file |
| Simulation | `simulate` (ngspice, models from part data), `pdn` (rail impedance with real mounting inductance), `reflection` (signal edges on the routed tracks) |
| Fabrication | Gerbers, drill, BOM, CPL for JLCPCB; assembly drawing PDF; hand-solder list; 3D render |
| Schematic PDFs | Read another tool's schematic PDF with no design files: `pdf_find` (text with its place), `pdf_render` (a region as a picture), `pdf_nets` (parts, pins and nets rebuilt from the drawing, with what to check). No project needed |

**By design it does not autoroute.** The agent routes one connection at a time, or writes an
external router's result as one checked, undoable batch (`add_tracks`). Diff pair and length
tuning are checked, not drawn: you tune them in the desktop editor with KiCad's own tools.

The agent gets numbers, not verdicts. A check returns measurements and an overview. It judges
pass or fail only against limits the agent passes (e.g. `skew {"*USB*": 0.15}`). Replies are kept
short to save tokens.

## Install

| Platform | |
|---|---|
| Windows x64 | `kicadd-windows-x64.zip` from the releases: unzip and run `bin\kicad.exe`. It is unsigned, so SmartScreen warns once. |
| macOS (Apple silicon, 15+) | `kicadd-macos-arm64.dmg`. It is unsigned: run `xattr -dr com.apple.quarantine /Applications/KiCadD.app` once. |
| Linux x86_64 | `kicadd-linux-x86_64.AppImage` (glibc 2.39+: Ubuntu 24.04, Debian 13, Fedora 40 or newer). `chmod +x` and run it for KiCad. For the MCP server, unpack it once: `./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD` (see the guide). |

Settings go to KiCad nightly's folder (`10.99`), so an installed KiCad 9 / 10 is not touched.

## Connect an agent

Claude Code (use the path where you put it):

```sh
claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio
# macOS: /Applications/KiCadD.app/Contents/MacOS/kicadd-mcp
# Linux (the AppImage unpacked to ~/KiCadD): claude mcp add kicadd -- ~/KiCadD/AppRun mcp --stdio
```

Claude Desktop / Cursor:

```json
{ "mcpServers": { "kicadd": { "command": "C:\\KiCadD\\bin\\kicadd-mcp.exe", "args": ["--stdio"] } } }
```

Then install the skill, so the agent knows how the tools fit together. Copy
`skills/kicadd` to `~/.claude/skills/` (Claude Code), or upload `kicadd-skill.zip` (Claude
Desktop). Clients without skills can read it as the MCP resource `kicadd://skill`.

Try: *"Open the board, run an audit and tell me the three worst problems"*, or *"Add a USB-C
connector with ESD protection to the schematic, LCSC parts only."*

More (headless use, the browser view, the Co-pilot panel): **[docs/GUIDE.en.md](docs/GUIDE.en.md)**
([中文](docs/GUIDE.md)).

## Limits

- The 10.99 file format (above). One project per server at a time.
- No KiCad standard libraries are shipped: use LCSC parts, your own libraries, or make parts with
  `lib_create_symbol` / `lib_create_footprint`.
- No STEP / GLB / STL export: there is no OpenCASCADE, and 3D models are VRML only. No ODB++ / IPC-2581.
- Removed from this build: the Python plugins, the Plugin and Content Manager, the simulator window.
- Schematic PDFs: `pdf_nets` rebuilds a netlist from the drawing, and you check it against the
  picture; it is not the design. There is no OCR: a scanned PDF can only be rendered. Text whose
  font has a broken Unicode map (often CJK) shows as `�`.

## Build from source

KiCadD is a patch plus extra sources on KiCad master:

```sh
git clone https://gitlab.com/kicad/code/kicad.git
cd kicad && git apply ../KiCadD/patches/0001-kicadd-hooks-and-api-server-wakeup.patch && cd ..
cmake -S kicad -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DKICAD_BUILD_QA_TESTS=OFF -DKICAD_BUILD_I18N=OFF -DKICAD_USE_SENTRY=OFF \
      -DKICADD_DIR=$PWD/KiCadD
ninja -C build kicad-cli pcbnew_kiface eeschema_kiface kicadd-mcp

# headless: a board in memory, the MCP server on its socket
KICAD_RUN_FROM_BUILD_DIR=1 build/kicad/kicad-cli api-server --socket /tmp/kd.sock board.kicad_pcb
build/kicadd-mcp --socket /tmp/kd.sock --stdio
```

Tests: `python3 -I client/run_all.py` (end to end, headless and desktop). A few of them use the
Python client, which needs its own venv with the generated protos:

```sh
python3 -m venv KiCadD/.venv
KiCadD/.venv/bin/pip install "protobuf>=4.21,<5" pynng
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=kicad/api/proto \
       $(cd kicad/api/proto && find . -name '*.proto' | sed 's|^\./||')
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=KiCadD/proto kicadd/board.proto
```

## Data and license

- **Part data.** Footprints, symbols and 3D models come from the JLCEDA / EasyEDA component
  library. They are converted with KiCad's own EasyEDA importer. The parts index for search is
  built from [jlcparts](https://github.com/yaqwsx/jlcparts) (MIT). KiCadD is not affiliated with
  LCSC, JLCPCB or EasyEDA. Check a footprint against the datasheet before you order.
- **License.** GPL-3.0-or-later, the same as KiCad. The PDF tools use
  [PDFium](https://pdfium.googlesource.com/pdfium/) (BSD-3-Clause, with Apache-2.0 and other
  permissive parts), built by [pdfium-binaries](https://github.com/bblanchon/pdfium-binaries); its
  licences ship in `share/licenses/pdfium` (Windows), `Contents/SharedSupport/licenses/pdfium` (macOS)
  and `usr/share/doc/kicadd/licenses/pdfium` (Linux AppImage).

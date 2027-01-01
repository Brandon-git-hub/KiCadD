# KiCadD guide

KiCadD is a trimmed build of KiCad nightly (10.99) with an MCP server, so an agent can design the
schematic and the board with you. This page covers the basics; the full tool reference is
[skills/kicadd/TOOLS.md](../skills/kicadd/TOOLS.md). [中文版](GUIDE.md).

## 1. Install

- **Windows x64:** unzip `kicadd-windows-x64.zip` anywhere and run `bin\kicad.exe`. The binaries are
  unsigned: on the SmartScreen warning, choose "More info → Run anyway".
- **macOS (Apple silicon, macOS 15+):** open `kicadd-macos-arm64.dmg` and drag `KiCadD.app` to
  Applications. It does not replace `KiCad.app`. The app is unsigned, so run this once:
  `xattr -dr com.apple.quarantine /Applications/KiCadD.app`. ngspice is bundled. Intel Macs are not supported.
- **Linux x86_64:** `kicadd-linux-x86_64.AppImage` needs glibc 2.39 or newer (Ubuntu 24.04, Debian 13,
  Fedora 40 or newer). `chmod +x kicadd-linux-x86_64.AppImage` and run it to open KiCad. For the MCP
  server, unpack it once instead: `./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD`.
  A KiCad that `launch_kicad` starts outlives the MCP session, and a running AppImage's files go away
  when it exits; unpacked, nothing does (and no FUSE is needed). Then `~/KiCadD/AppRun` opens KiCad,
  `~/KiCadD/AppRun mcp --stdio` is the MCP server, `~/KiCadD/AppRun kicad-cli ...` is kicad-cli.
  ngspice is bundled; the demos are in `~/KiCadD/usr/share/kicad/demos`.

Settings live in KiCad nightly's `10.99` folder, so an installed KiCad 9 / 10 is left alone.

## 2. Connect an agent (MCP)

| Mode | How | For |
|---|---|---|
| **Desktop** | Open the project, then the Schematic Editor and the PCB Editor. `kicadd-mcp` finds them on its own. | Working together: you watch, and Ctrl+Z undoes any agent edit (one that refilled the zones takes two: the fill, then the edit) |
| **Headless** | `kicad-cli api-server --socket <name> <board.kicad_pcb>`, then `kicadd-mcp --socket <name> --stdio` | Reviews, fabrication outputs, batch edits, CI |

Register `kicadd-mcp --stdio` with your client. Claude Code:
`claude mcp add kicadd -- <path>/kicadd-mcp --stdio`. On macOS the binary is
`KiCadD.app/Contents/MacOS/kicadd-mcp`; on Linux, with the AppImage unpacked to `~/KiCadD`,
`claude mcp add kicadd -- ~/KiCadD/AppRun mcp --stdio`. Antigravity CLI: the same with `agy mcp add`.

- **Co-pilot panel** (both editors, View → Panels): a log of agent edits and refused requests, and
  a **pause** switch (Ctrl+Alt+P). While paused, agent edits are refused; the agent can still read.
- **Browser view:** `kicadd-mcp --http 127.0.0.1:8765` serves MCP over HTTP and a live 2D view of
  the board, schematic and simulation charts at `/`. Add `--token` before exposing it.
- **Resources and prompts:** `kicadd://skill`, `kicadd://tool/{name}`, `kicadd://board`,
  `kicadd://schematic`; prompts `review_design`, `new_board`, `prepare_fab`.

## 3. The skill

`skills/kicadd` teaches the agent how the 69 tools fit together: read before editing, set up a
new board, review, place, route, find parts, prepare fabrication, undo. Copy the folder to
`~/.claude/skills/` (Claude Code) or `~/.gemini/config/skills/` (Antigravity CLI), or upload `kicadd-skill.zip` (Claude Desktop). For other
agents, paste `SKILL.md` into their rules. The tool list keeps descriptions short. The agent
calls `tool_help {"name": "..."}` for the full description of one tool.

## 4. The 10.99 file format

- Files are saved in the **KiCad nightly (10.99) format**, which KiCad 9 / 10 cannot open. Official KiCad 11 can (tested with RC1).
  **Use a copy of your project.**
- Agent edits stay in memory until `save_board` / `sch_save`. `board_diff` shows what changed since the last save.
- One project per server; `open_board` switches (headless). It refuses while there are unsaved changes.

## 5. What it does not do

| | |
|---|---|
| Autorouting, diff pair / length tuning | **Not done, by design.** `route` lays one connection at a time. Diff pairs and lengths are **checked** by `audit`; tune them in the desktop editor with KiCad's own tools. |
| STEP / GLB / STL, ODB++ / IPC-2581 | No OpenCASCADE; 3D models are VRML only |
| KiCad standard libraries | Not shipped: use LCSC parts, your own libraries, or the bundled demos |
| Python plugins, Plugin and Content Manager, simulator window | Removed (`simulate` runs ngspice for the agent) |
| Board dimensions, tables, reference images, targets; schematic tables, images, buses | The tools do not add or change them (`board_transform` moves them with the board); edit them in KiCad. Board graphics and texts: `pcb_shapes`; schematic notes and boxes: `sch_text` |
| Undoable `project {reload}` | Not yet. A reload clears the agent's board undo history and says how many steps it dropped; the schematic stays open with its undo steps when none of its files nor the `.kicad_pro` changed on disk (the desktop editor reloads both). Make small changes with the edit tools, which keep undo |
| Schematic PDFs as designs | `pdf_nets` rebuilds a netlist from a PDF's drawing, and you check it against the picture (`pdf_find`, then `pdf_render`); it is not the design. No OCR: a scan can only be rendered. Text a font cannot decode (often CJK) shows as `�` |

## 6. Reporting problems

Help → Report Bug in the editors. Please include the release tag, desktop or headless, the tool
the agent called with its arguments, and the reply as it was.

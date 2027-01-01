---
name: kicadd
description: How to work on a KiCad schematic or PCB through the kicadd MCP tools (KiCadD): a new project, reviewing a design, editing the schematic, sourcing LCSC/JLCPCB parts, simulation, PDN impedance and reflections, a new board's outline / layers / pours / fab rules, schematic-to-board, auto placement, routing (route, route_short, fanout), design rules, DRC/ERC and fabrication output. Use whenever the kicadd tools (board_summary, sch_summary, auto_place, ...) are available and the task touches a schematic, board, footprint, part or manufacturing file.
---

# Working with KiCadD (kicadd MCP tools)

KiCadD is a KiCad build with an agent API. The tools act on the design **in memory**: in the
desktop app that is the open Schematic / PCB Editor (the user sees every edit at once and can
Ctrl+Z it); headless it is a board loaded by `kicad-cli api-server`. The tool descriptions say
what each tool does; this skill says how to use them together.

## While routing: the short audit

`audit sections=["drc", "unrouted", "impedance"]` (any of the section names) answers only
those: a full DRC's counts by type, the unrouted connections per net, the impedance line.
Use it in the route / check loop instead of the whole audit.

## Tool descriptions and resources

The descriptions in the tool list are one or two sentences, to keep every turn cheap. The full
text of each tool (arguments in detail, examples, defaults, formulas, limits) is in
[TOOLS.md](TOOLS.md) next to this file, and `tool_help {"name": "auto_place"}` returns it for one
tool. Read it before the first use of a tool with many options (audit, auto_place, simulate,
set_rules, zones, pdn, reflection), or when a call fails: a tool's first error also points there.
Tuning knobs with a working default (audit's ir_mesh_mm / mouth_* / *_limit, auto_place's
escape_room / track_room / group_weight / rotate, silk_tidy's limits, cleanup_tracks' switches,
board_render's camera ...) are left out of the tool list and marked "advanced" there; they are
accepted and checked as any other argument.

Without this skill installed, the server serves it as MCP resources: `kicadd://skill`, or one
section at a time (`kicadd://skill/routing-the-repetitive-part-not-an-autorouter`; the list
names them), `kicadd://tool/{name}` (as tool_help), `kicadd://board` / `kicadd://schematic`
(the summaries). Its prompts `review_design`, `new_board {spec}` and `prepare_fab` start those
jobs.

## Ground rules

1. **Look before you change.** Start with `board_summary` and/or `sch_summary`. Ask KiCad for
   connectivity (`sch_netlist`, `sch_part`, `query_net`, `query_area`) instead of reading
   `.kicad_sch` / `.kicad_pcb` files: labels, sheet pins, hidden power pins, multi-unit parts
   and no-connect flags are already resolved there.
2. **Never write the design files while the editor has them open.** The editor would overwrite
   them, or the two would disagree. Edit through the tools: `board_transform` moves the whole
   board, `pcb_shapes` edits board graphics (Edge.Cuts, silkscreen lines, arcs, boxes) and
   texts, `pcb_set_fields` a part's field layout, `sync_pcb update_footprints="changed"` brings
   in edited library footprints. If a file edit is still needed: `save_board` / `sch_save`, edit
   the file, then `project {reload: true}` (it works in the desktop editor too; no need to close
   KiCad), and check the result with the tools. A reload starts the board's undo
   history over (the reply says how many steps it dropped); a reload cannot be undone. The
   schematic keeps its undo steps, unsaved edits too, when none of its files nor the .kicad_pro
   changed on disk (headless; the reply says which it was, the desktop editor reloads both).
   `discard=true` drops the unsaved edits of both: `sch_save` first to keep the schematic's.
3. **Every edit is undoable, and the user's edits are safe.** `undo` (the board; `redo:
   true` redoes), `undo {target: "schematic"}` the schematic. They take back only the agent's own edits and leave alone what the
   user changed since. The user can also Ctrl+Z any agent edit in the editor.
4. **"The editor is busy"** means the user is in a tool, a dialog or a progress window; the
   message says which. Do not hammer it: tell the user, or wait and try once more. kicadd-mcp
   already retries for 10 s. **"paused: the user paused the agent's edits"** is the user's own
   switch (Co-pilot panel, Ctrl+Alt+P): stop editing, say what you were about to do, and wait
   for the user to resume; reads still work (`board_summary` / `sch_summary` say when paused).
5. **Save only when asked** (`save_board`, `sch_save`). Before saving, or to report what a
   session did, `board_diff` lists what changed since the last save. Saving writes this build's file format
   (KiCad nightly 10.99); KiCad 9/10 may not open the files afterwards. Say so the first time.
6. **Keep answers short.** Long lists are cut by default; pass `detail=true` only when you need
   every position or violation. For repeated or routine work use `batch` (one call, one line per
   step) instead of many single calls.
7. **Arguments are checked:** a name a tool does not have is an error that lists the ones it
   has; read it and call again rather than guessing.
8. **Units:** mm everywhere, Y grows downwards. The schematic snaps to the 1.27 mm grid. Angles
   in degrees, counter-clockwise.

## Review a design

1. `sch_summary` (parts, sheets, unconnected pins) and `board_summary` (its via line gives the drill
   sizes and the worst through-via aspect ratio: compare them with the fab's limits).
2. `audit`: decoupling caps measured on the board, supply sources, ESD on external connectors,
   one-pin nets; on the board, silkscreen text over pads and overlapping references, nets
   without a test point, connector openings (`mouth`: which way each J* / P* / USB* opens, its
   front's distance to the board edge it faces, the parts in front of it; a guess and "opening
   unknown" where the footprint does not tell), track corners under 90 degrees (`track_angle`:
   places, for you to judge). Which way a connector opens is settled by looking: `board_render
   {view: "3d"}` together with its silkscreen; when the two disagree or do not show it, the
   datasheet or the user (`mouth_edge_mm` / `mouth_clear_mm` make warnings). Give what you know about the power: `currents {"VIN": 2}` (A) checks
   each net's narrowest track per layer against IPC-2221; `voltages {"HV": 48}` (V; names like
   `+12V` / `3V3` are read on their own, other nets count as 0 V) checks the spacing to every
   other net against IPC-2221B table 6-1 (refill zones first). Judge the findings (a socket for
   a programmed chip needs less decoupling than a switching regulator).
   The ESD check goes by connector names: wire-to-board connectors (JST SH / PH / GH, Molex
   PicoBlade, pin headers) are taken as on-board and not checked. When one takes an outside
   cable (a port at the board edge), check its TVS yourself.
   ICs are found by their pins' electrical types; a U / IC part with no power_in pin counts too,
   its passive or unspecified pins named like a supply (V…, +…, AVDD, PVIN; not …OUT, VSYNC,
   VSENSE) on a supply net (a power symbol's, or named like 3V3, VOUT_3V3, PVDD) taken as power
   pins (the finding ends "taken by pin name and net"). Typing the symbol's supply pins power_in
   ends the guess; a pin taken wrongly is a finding to judge, not to fix. LCSC symbols come with most pins
   "unspecified"; fetching types them from their names, conservatively (`lcsc_fetch` says so):
   GND / VSS / VCC / VDD / VIN power_in, a regulator's or switch's output and an IC's own
   regulator outputs (VD33_O, 3V3_OUT) power_out, connectors and everything else passive.
   A net fed only by a connector's VBUS then needs a PWR_FLAG for ERC (as in KiCad). Check
   the ICs' supply pins with `sch_part` when the audit header still says "0 IC(s)" (a
   symbol fetched before this, or names the rules did not know).
3. **Reference planes** (a routed board with planes; refill zones first). `audit` alone gives
   one line per section, measured and not judged, with the worst net: plane splits and the
   longest stretch with no plane under a track (`plane`); the farthest return via of the vias
   that change planes, the nearest on the other side, BGA fields, vias between different plane
   nets with the nearest capacitor (`return_via`). For rows per net (a diff pair is one row,
   `X_P/N`), worst first: `plane_limit 20`, `plane_nets ["*HDMI*"]` or `pairs_only true` (globs
   like `*_N` also catch active-low signals). You set the limits, by net glob in mm (an exact
   name beats a glob, a more literal glob a looser one); each rule then gets a count line,
   passing or not, the tightest first, and its worst nets / pairs:
   `return_via {"*PCIE*": 1.0, "*DDR*": 2, "*": 3}`, `two_sided ["*PCIE*"]` (a return via on each
   side, G-S-S-G), `bga_return_via_mm`, `plane_gap {"*USB*": 0.5}` (splits are always reported
   for the nets it matches). Choose them from the parts and the schematic, not only the names:
   - strict, 1.0 to 1.5 mm, a GND via on each side (G-S-S-G): PCIe Gen4 / Gen5, USB 3.2
     (10G / 20G), HDMI 2.1, MIPI CSI / DSI lanes, fast clocks;
   - standard, 2.0 mm: DDR4 / LPDDR4X address and control, PCIe Gen3, USB 3.0 (5G), gigabit
     Ethernet (RGMII / SGMII);
   - relaxed, 3.0 mm: a BGA's fanout when it has an even GND via array (the overview counts
     the GND vias and pads in the field), SPI, UART, GPIO and other slow control lines.
   Read the overview first, then call again with limits for the nets that matter; a split
   under a fast pair is worth fixing, a slow line over a gap seldom is. A track's planes are
   the ones `impedance` uses (by poured copper, across signal layers between; the header names
   such layers). A pour on a signal layer between a track and its plane is reported as "over
   local copper", never judged: the return runs on that pour there, so the line's impedance
   steps (see `audit impedance` with `z_nets`); for a fast net, move the pour or the track,
   or make the pour the plane.
   `plane_slot` lists slots in the planes themselves, where the clearance holes of vias or pads
   in a row run together (2 mm and longer): length, width, holes, the layers, and the signal
   nets across it. Those of 5 mm and longer that a signal crosses come first, then by length. The
   same holes in the planes of several nets are one row ("the same holes in +3V3 (In1.Cu): ..."); a
   signal that goes in next to its own via or pin is not across it. One line by default with the first; `plane_limit 20` for rows, or a limit by the plane's net: `plane_slot {"GND": 5}`.
   A row can also leave a thin web of copper between its holes (test points or header pins
   2.54 mm apart, like a stamp's edge): not a slot, but the return current is squeezed all the
   same. Rows of 10 mm and more with up to 0.5 mm left are named in a line of their own ("not
   counted: ..."); `plane_web 0.5` (mm) lists them with the rest, with the copper left and its
   share. A pad of the plane's own net in the row does not end it. A slot with a fast net across it matters most;
   one in a BGA's field (said) or under a through-hole connector often has no way round. The
   fix is to space the vias so copper runs between them; look at the place with `board_render`
   (`layers ["In1.Cu"]`, `marks [[x, y, "slot"]]`).
4. **Diff pairs and lengths** (checks only: you never route or meander; the human tunes on
   the desktop with KiCad's tools, so say which net needs how much). `audit` alone gives one
   `diff_pair` line: routed pairs (`X+/-`, `X_P/N`), the worst skew and the most uncoupled
   track. Lengths are KiCad's net inspector's (tracks, via spans, pad-to-die). Rows per pair
   with `length_limit 20` or `length_nets ["*HDMI*"]` (which also lists those nets' lengths in
   `length`): both lengths, skew, the gap where coupled (per layer; against the net class's diff
   pair gap when a class of its own sets it, else each layer's median), the uncoupled track and
   its longest stretch, vias. Set the class first if you know the target (`set_rules`
   `diff_impedance` or `diff_pair_gap`). Limits by glob in mm, a count line per rule:
   `skew {"*PCIE*": 0.13}` (the row names the short member and what it needs), `uncoupled
   {"*": 5}`, `pair_gap {"*": 0.02}` (a tolerance; stretches where the pair runs into its pins
   or vias don't count), `length_match {"*DDR_DQ*": 0.5}` (each glob is a group, a pair counts
   as its mean; rows say what each short net needs against the longest), `max_length` /
   `min_length`. Take the numbers from the parts' layout guides. Typical starting points:
   - intra-pair skew about 0.13 mm (5 mil) for multi-gigabit pairs (PCIe, USB 3.x, HDMI, MIPI,
     SATA); USB 2.0 and 100BASE-TX tolerate around 1 mm;
   - a byte lane of DDR (DQ / DM against its DQS) within a few tenths of a mm, as the SoC's
     guide says; lanes of one link (HDMI, MIPI) matched to each other more loosely than within
     a pair;
   - uncoupled: keep breakouts short; a few mm over a whole pair is usual.
   Unrouted connections are flagged ("length so far"): judge lengths on a routed board.
5. **DC IR drop** (refill zones first). `audit` alone gives one `ir_drop` line: the supply
   rails solved as resistor networks (zone fills on a grid, tracks, via barrels, the stackup's
   copper) and the worst drop. Rows per rail with `ir_limit 10` or `ir_nets ["+3V3", "GND"]`
   (ground only when named): source -> loads, the drop range and the worst load with where it
   is, the loss split (tracks / planes / vias: what to widen), the busiest via, the most loaded
   track. Read the source and loads first: they are guessed (an output pin, else an inductor,
   a connector, a module; loads: the rail's ICs, the current split per pad). Fix them with
   `ir_source {"+3V3": "U1.5"}` and `ir_loads {"+3V3": "U5:0.8,U7"}` (A per part; parts without
   a number share the rest). Without `currents {"+3V3": 1.2}` drops are per A and the limits
   don't judge that rail. Limits: `ir_drop {glob: mV}`, `via_current {glob: A}`. Typical
   starting points: a few % of the rail (3.3 V: about 50-100 mV board drop; core rails under
   1 V: 1-2 %, from the SoC's guide); about 1 A per 0.3 mm via (0.5 A for 0.2 mm). Show a
   hotspot with `board_render marks=[[x, y, "label"]]` (it zooms to them all). The mesh is the
   zone fills (antipads cut out); big pours get a coarser one, said in the row: under a BGA pass
   `ir_mesh_mm 0.1` before trusting a close call. The model: copper at 20 C (at 85 C about 25%
   more drop), the rail alone (add the ground's drop with `ir_nets ["GND"]`), several source pads
   as one ideal 0 V node (parallel regulators share perfectly).
6. **Crosstalk pre-screen** (routed boards). `audit` alone gives one `crosstalk` line: signal
   net pairs whose tracks run side by side on one layer with an edge gap under 3H (H: the
   dielectric to the nearest plane, as `impedance` takes it), the longest with its closest gap
   in mm and in H. Diff pair partners together and supplies are left out; a pair is one name.
   Rows with `xtalk_limit 20` or `xtalk_nets ["*CLK*", "*PCIE*"]`. Judge only what matters:
   fast edges (clocks, high-speed lanes, resets next to them) against long neighbours, e.g.
   `xtalk_length {"*CLK*": 5, "*PCIE*": 10}`; slow buses (I2C, GPIO) coupling for centimetres
   are usually fine. `xtalk_spacing` changes the multiple of H. On a 2-layer board H is the whole
   board, so 3H takes in most neighbours (the line says so): read the closest gaps instead.
   Same-layer only (broadside coupling between adjacent signal layers is not screened).
7. **Impedance along the line** (routed boards). `audit` alone gives one `impedance` line: Z of
   each signal track piece by piece, from its width, its layer and the copper actually over and
   under that spot (a pour on a signal layer between is the plane there, a gap in a plane takes
   the copper past it; 0.5 mm around a net's own pads and vias left out). Diff pairs first, as
   Zdiff at their gap there: each kind's range of main Z, how many vary 10% from their own, the
   one varying most and why. Rows with `z_limit` / `z_nets`. Judge the controlled nets against
   the stackup's targets: `z_diff_target {"*USB*": 90, "*PCIE*": 85, "*ETH*": 100}`,
   `z_target {"*RF*": 50}` (`z_tolerance` %, default 10; `z_off_mm`, default 1 mm, the length
   allowed off). A layer change to a layer the class width does not fit, a neck, a pour under
   it on the layer between show as stretches off, with where. Fix with `set_rules` widths per
   layer (`impedance_layer`) or by routing; tracks off plane have no Z (see `plane`). The header
   names each layer's reference planes, the same ones `impedance` / `set_rules` use. A pair
   whose members run too far apart to couple is "uncoupled: its partner 1.3 mm away" at 2 x Z0
   (a 90 ohm class reads ~108 ohm there): that is the routing, not the plane; run the two side
   by side at the class's gap.
8. `run_erc` (`warnings=true` for the full list) and, on a board, `refill_zones` then
   `run_drc`. Narrow with `types` / `refs`; the type counts are the whole board, the filter line
   says what matches.
9. Report what matters, grouped by severity, with the refs and nets involved.

## Edit a schematic

- Parts: `sch_add_part` with `lcsc` (fetched from LCSC: the usual way for a new part),
  `lib_id` (a symbol from the project's sym-lib-table) or `lib_id="power:GND"` (power symbols
  are generated into the project's own library, `kicadd:GND`; no library needed; `power:PWR_FLAG` is KiCad's flag, #FLG: connect its pin 1
  to a net ERC should take as driven, e.g. a connector's VBUS or GND). KiCadD ships no symbol libraries: `Device:R` exists only
  when the project has a Device library, or when the schematic already uses `Device:R` (its own
  copy is taken). On an existing project use the symbols it already uses (`sch_summary`; a
  "not found" reply names them, e.g. `CM5IO:R`). `ref="R?"` takes the next free number. Check
  the reply: it names the footprint and warns when it is missing. Another unit of a multi-unit
  part (the second op amp of U3): `sch_add_part` with the same `lib_id` and `ref="U3"` (`unit`
  optional: the first one not placed); it takes U3's value and footprint.
- Connections: `sch_connect` (stubs + net labels; `power: ["GND", "+3V3"]` for power symbols;
  `NC` for no-connect) is the reliable way. `sch_wire` draws real wires for readability.
  It is all or none; on a big batch `partial=true` connects what fits and lists only the pins
  at fault (one undo step per batch that went). A local label's net is `/NAME` on the board
  (sheet path + name): use that in `set_rules` assign patterns and `audit` globs.
- Change: `sch_move` (stubs and labels go with the part; a longer wire on a pin is dragged as
  an L, listed in the answer), `sch_set_fields` (values, footprints, LCSC numbers, DNP, BOM flags,
  `Reference` to renumber a part with all its units; many parts at once with `refs` + `set`), `sch_disconnect`, `sch_delete` (parts, `wires` by a point
  on them, `dangling=true` for wires hanging off nothing and power symbols left on no part's pin:
  a GND symbol with its wire after the part's pin was disconnected). `sch_disconnect` lists
  such groups it leaves; `sch_delete {dangling: true, dry_run: true}` lists what would go. A
  group with a global label (a cross-sheet name not wired yet) is kept and listed.
- Notes and grouping boxes: `sch_text` (texts, text boxes, rects, lines, circles, arcs, polys;
  never labels or wires). A block's box with its title: `{"add": [{"kind": "rect", "points":
  [[20, 20], [80, 60]]}, {"text": "POWER", "at": [22, 24], "size": 2}]}`; move them together
  with `area` + `move_by` (an area is on `sheet`, default the root). No file edit needed.
- Hierarchy: `sch_add_sheet` makes the sheet; `sch_connect` with `ports: ["VOUT"]` makes those
  nets ports of the sheet their pins are on; on the parent connect `SheetName.VOUT`.
- Repeated blocks (channels, phases, identical outputs): build the block once on its own sheet,
  then `sch_add_sheet {name: "CH2", file: "<that sheet's file>"}` for each copy. Every instance
  shares the parts, values, footprints and wiring; only references (numbered per instance) and
  DNP / exclude flags are per instance. An edit inside the file changes all instances (the reply
  says "all N instances"), so change values there once. Local nets are per instance
  (`/CH1/IN`, `/CH2/IN`): give the full path where a short name is ambiguous (`sch_netlist`,
  `simulate around`). `sync_pcb` makes a footprint set per instance and `auto_place
  groups="sheets"` keeps each instance together; their layouts are not copied between instances.
  **Plan sheets before entering parts:** one A4 sheet holds about 30-40 parts. Beyond that,
  `sch_add_part` without x / y puts parts below the frame. Give each functional block its own
  sheet early (power, the main IC, each connector group); moving parts between sheets later is
  costly.
- Give x / y on a clear spot. A pin that lands on another part's pin joins their nets with no
  warning: read the `->` net names in the reply.
- Check with `sch_netlist` (or `sch_part` for one part) after each group of edits, and
  `run_erc` at the end.

## Parts (LCSC / JLCPCB)

1. Find candidates by specification: `lcsc_search` (`value`, `package`, `tolerance`,
   `dielectric`, `voltage_min`, `keyword`, `basic_only`); it works with no KiCad open. Prefer **basic** parts (no JLCPCB
   setup fee), then preferred, then extended; the first hit is checked live for stock (`live`,
   default 1). **Live checks and fetches share one EasyEDA rate limit:** after about 17 new
   parts in a few minutes, however slowly, EasyEDA refuses (HTTP 403) for some 2 minutes; the
   reply says from when it is asked again, and nothing is sent before. Browse with `live: 0`,
   fetch the ICs and connectors first. Chip resistors, ceramic capacitors and one-colour LEDs (0201
   to 2512) still come meanwhile, drawn by KiCadD from the parts index ("drawn here": `LCSC:R_0603`,
   value, maker and LCSC number filled in, no 3D model): use them as they are, go on, and come
   back for the others at the time given.
   The index already has JLC stock; the live check is a second opinion. A part the index
   lists may still be "not found" at EasyEDA (no symbol / footprint there): pick another.
   An edge connector's EasyEDA footprint may draw the board edge (an edge-launch SMA): the
   fetch puts that line on Dwgs.User with a "PCB Edge" text, which the edge rules use. On
   Edge.Cuts it would join the board outline (DRC `invalid_outline`, auto_place refusing:
   their errors name the footprint); a footprint fetched before this version: `lcsc_fetch
   refresh=true` and place it again.
   MOSFETs, LDOs, op-amps, inductors and diodes list their electrical parameters (one test
   condition each, after @: `Rds(on) 17 mΩ @10V`); filter with `where`, your thresholds in
   SI with prefixes: `category "MOSFET", where {"rds_on": "<=20m", "vds": ">=30", "vgs_th":
   "1..2.5"}` (gate drive from 3.3 V logic), `category "LDO", where {"vout": "3.3",
   "dropout": "<=300m", "iout": ">=500m"}`. A part that lacks a parameter does not match
   (inductor Isat is given for about half, SRF for a quarter; diode Cj and MLCC ESR / DC bias
   never), so drop a condition rather than conclude no part exists. A wrong name lists them.
   A quarter of the index has no category and no parameters: `category` finds those by the class
   their description ends in, `where` leaves them out and says how many.
   **Isat is given for no basic / preferred inductor**: with `where {"i_sat": ...}` leave
   `basic_only` off (or filter on `i_rated`, given for most, and check Isat on the hits).
   Keywords are word prefixes in the part number, description and package. When no part has
   every word, the answer gives each word's own count and searches again without the least
   telling ones ("relaxed: dropped "4mm""): check the hits against the word that went. The
   word after each part number is its JLC assembly class (BASIC, preferred, extended;
   NOT-for-assembly when the live check says JLC does not assemble it now).
2. Use one: `sch_add_part lcsc="C25804"` (symbol + footprint saved to the project's LCSC
   library), or `lcsc_fetch` first to inspect pins and pads, or put the number on an existing
   part with `sch_set_fields {"LCSC": "C25804"}`.
   Diodes and LEDs: pad 1 is not always the same pin. EasyEDA symbols differ (C2286 has pin 1 =
   A, C779449 pin 1 = K), and KiCad's LED_* / Diode_* footprints have pad 1 = K. Changing only
   the LCSC number or the footprint on an existing symbol can reverse the part. `sch_set_fields`
   warns `polarity reversed` then: place the part with its own symbol instead.
   The part's 3D model comes along (EasyEDA's, converted to `lcsc.3dshapes/<package>.wrl` and
   placed as EasyEDA places it) for the 3D viewer; `lcsc_fetch model=false` leaves it out. A
   reply line says whether there was one. Silkscreen lines EasyEDA draws over the pads' mask
   openings are cut back to 0.05 mm from them (the corners of a QFP outline stay) in what goes
   into `lcsc.pretty`; the reply counts them, `trim_silk: false` keeps EasyEDA's. Parts already
   on the board are not changed.
   Pin types: EasyEDA leaves many unspecified or types an IC's supplies bidirectional (RP2040's
   IOVDD / DVDD / VREG_*); both are typed from their names (power_in, a regulator output
   power_out) and listed, so decoupling checks, `ir_drop` and ERC see them. Anything else:
   `lcsc_fetch pin_types={"RUN": "input", "26": "output"}` (by name or number) sets it in the
   library symbol; a symbol already placed keeps its copy (`sch_delete`, `sch_add_part` again).
   Copper pads with no number (a USB-C's shell) take the symbol's one pin with no pad (EH);
   otherwise the reply says so and `unnumbered_pads=<pin>` numbers them. Non-plated holes with
   a copper ring (shell legs) count too and are plated when numbered; locating-peg holes stay.
   A footprint you edited in `lcsc.pretty` (a pad fixed by hand) is kept when the part is
   fetched or placed again (`lcsc_fetch`, `add_footprint lcsc=`, `sch_add_part lcsc=`) and the
   reply says so; `refresh=true` replaces it with EasyEDA's. Parts already on the board take
   an edited (or refreshed) library footprint with `sync_pcb update_footprints="changed"`.
3. Many parts at once: `lcsc_match` (dry run) groups the parts without an LCSC number by value
   and footprint and picks one for each group of resistors, capacitors, inductors, ferrite
   beads (FB) and LEDs (colour in the value) in chip packages. Check the choices (capacitor
   voltage and dielectric: write them in the value, "100nF 50V X7R"), then `apply=true`
   (one `undo {target: "schematic"}`); `pick {"R1": "C..."}` for another part or a group it could not match.
   Then `sync_pcb`.
4. No suitable LCSC part: `lib_create_footprint` (chip, sot23, soic, so, qfn, qfp, header) and
   `lib_create_symbol` (a box symbol from a pin list, `footprint` set to the new one); libraries
   already on disk: `lib_register`.

## Simulate a part of the circuit (ngspice)

`simulate` runs a region of the schematic headless: `around ["U1"]` (an LDO with its input and
output capacitors: a hop passes a supply only to two-pin parts), `refs`, or `sheet`; `hops` to
go further along signal nets. Models come from the parts' data (their LCSC field: put LCSC
numbers on first): R, C, L, diodes, LEDs, resettable fuses, MOSFETs, bipolar transistors, analog switches, LDOs and op-amps
(behavioural), or a part's own Sim.* model. Read the `models:` lines before the results: every value not from the data is
marked **est.** / **assumed** (MLCC C_eff from DC bias, ESR / ESL, an LDO's loop bandwidth, an
op-amp's GBW when missing), and parts without a model are listed as left out, their nets open.

- Sources: `sources {"VIN": 5}` (or `"dc 5 ac 1"`, `"pulse(...)"`, `"sin(5 0.05 100k)"`);
  supplies not given get the voltage in their name (said). Loads: `loads {"+3V3": 0.3}`
  (amps), a pulse for a load step, or `"10 ohm"`.
- `analysis`: `op`; `tran {stop: "2m", step?, window?}` (average, ripple p-p over the window,
  min / max with when, a step's overshoot / rise / settling); `ac {from, to}` with an `ac 1`
  source (gain, peak, -3 dB). Inductor and regulator currents come with Isat / Irated / Iout
  to compare. Judge against your own targets; the tool gives no verdicts.
- MLCCs are at their DC-biased C_eff by default (`dc_bias false`: nominal), the bias from an
  op run first (tran: the window's average). Right for linear circuits; a switching converter
  or an AC-coupled node is not at its DC point there, so say so or set `c` per part.
- `corners true` is **all low / all high** (every R / C / L moved together), not a worst case
  or Monte Carlo: in a divider or matched RCs the ends cancel. Try a mix by setting single
  values with `models`.
- Through a supply the region takes every two-pin part on it: all the rail's decoupling (right
  for an LDO's stability and load steps), but also e.g. an LED's resistor whose far end is then
  open. Read the `cut at the region's edge` line ("LEDA (R4 here; D1 outside)"): more `hops`,
  or `models {"R4": {"exclude": true}}`.
- Better data than the estimate (a datasheet's ESR, a vendor model): `models {"C5": {"esr":
  "8m", "esl": "0.5n"}, "U1": {"psrr": 55, "psrr_f": "5k", "psrr_hf": 25, "loop_bw": "50k"}, "U2": {"subckt": "TPS7A02",
  "lib": "models/tps7a02.lib", "pins": ["IN", "GND", "EN", "OUT"]}}`, `exclude true` to
  leave one out. Say which numbers were estimated when you report.
- What is outside the region (the bench supply with its lead resistance, a cable, a test
  load): `attach` with SPICE lines, `{NET}` for the region's nets and `0` for ground:
  `{"attach": ["Rs {VIN} n1 0.2", "V1 n1 0 dc 12"]}` is a 12 V supply through 0.2 Ω. Its other
  nodes (n1) and names stay its own; a relative `.include` is from the project; a supply it is
  on gets no source from its name. `netlist true` shows it as the subckt `kd_attach`.
- ESL is the part's own: the board's mounting inductance (pads, vias) is not in `simulate`;
  `pdn` adds it from the layout.
- `plot true` returns a PNG next to the text (tran: the probes, and the sources' / inductors'
  currents in a second panel; ac: gain and phase; dc: against the swept value; corners as faint
  lines). Ask for it when the shape matters (ringing, a Bode plot); the numbers stay in the text.
- `dc {source: "VIN", from: 0, to: 5, step: "10m"}` sweeps one of `sources` (volts) or `loads`
  (amps): the source's current against its voltage is an I-V curve (a diode, a MOSFET's Id with
  a gate source fixed).
- An LDO's PSRR has one number in the data (usually at 100 Hz - 1 kHz). A few parts have it
  negative there: its size is used, and the line says so (`the index has -72: sign dropped`). Over frequency it is
  assumed: flat to `psrr_f` (loop_bw / 10), then 20 dB/dec worse to `psrr_hf` (20 dB). For ripple
  from a switcher (100 kHz - 2 MHz), read the datasheet's PSRR curve and set those two.
- Bipolar transistors: the index has only a description for them, with one hFE that may be the
  minimum, typical or maximum. The model line lists what is `from the index`, `given`, `estimated`
  and `assumed`. When the hFE is an estimate, the answer also has the operating point at a low and
  a high one: `S_OUT 6.4 V [hFE 50: 9.2 V, hFE 200: 1.8 V]`. A probe that moves that much means the
  bias point depends on hFE (a base resistor alone does; an emitter resistor or a saturated switch
  does not): report that about the circuit, it is not a model error. Set the datasheet's values with
  `models {"Q1": {"hfe": 180, "vaf": 74}}`; a part with no LCSC number takes `{"kind": "npn", "hfe":
  100, "ic": 0.2}`. Transistors with built-in resistors, Darlingtons and NPN + PNP pairs have no
  model: `subckt`.
- LEDs: Vf from the description, the middle of a range, at the one current there; the model line
  says so (`Vf 2.6 V to 3.1 V in the data, the middle taken`). The spread between parts is real: for
  a tight current budget run it at both ends with `models {"D3": {"vf": 2.6}}`. No Vf in the data (4
  in 10): no model, give `vf` and `if`; no LCSC number: `{"kind": "led", "vf": 3, "if": "20m"}`.
- Resettable fuses are a resistor, the higher of the data's two resistances (after a trip); `r`
  sets the other. It never trips in the model: its current against the hold current is in the ratings
  (`F1 I hold 1.42 A / 1.1 A (130%) [over its rating]`), and over it the real part opens.
- Analog switches 4066, 1G66 / 2G66, 3157, 4051 / 4052 / 4053 follow their control pins: drive those
  with `sources` (a pulse in `tran` switches them) and read the `switches:` line, which says what is
  closed. A control pin whose driver (the MCU) is outside the region needs a source: without one the
  switch is left out, not taken as low.
- Other analog switches, matrix ones (CH446Q) too: give the closed pin pairs, `models {"U3": {"on": [["Y0",
  "X3"], ["Y5", "X3"]]}}` (names or numbers; every other pin is open; `[]`: all open). Without `on`
  the switch has no model and is left out: nothing in the schematic says which points of a matrix
  switch are closed. The left-out line has the call to copy with the part's own pin names. `ron` and
  `con` override the description's. No feedthrough when off: do not read isolation from the result.
- `model check:` lines (after op / tran / dc) flag a result physics does not allow: a
  regulator's output over its input or stuck at Vin - dropout, current backwards through a pass
  element / an off MOSFET / a diode, an op-amp past its rails or driving unpowered, a source
  absorbing current, a source feeding only regulators delivering far more than they are rated
  for. Each gives its numbers and fixed limit. It means "this may be the model, not the
  circuit": check the stimulus you gave (a source holding a regulator's output, two sources on
  one net) and the part's data before you report it as a design finding.
- `ratings (...)`: each part's stress against its rating from the data (resistor power,
  capacitor voltage, diode If / Vr, Zener Pd, MOSFET Vds / Id, transistor Vce / Ic / Pd, LDO Vin / Iout), e.g.
  `R4 67 mW / 125 mW (54%)`; op-amp inputs past a rail are listed too. Pass your derating policy
  as `derating: {"R*": 50, "C*": 80}` (% of the rating, longest glob wins) and only the parts over
  it are listed; without it you get the highest 5 and anything over 100%. `no rating in the data`
  means not checked, not fine: give the rating with `models {ref: {power | voltage | if, vr | pd |
  vds, id | vceo, ic | vin_max}}` from the datasheet, or report it as unchecked.
- A `model check:` that says `rail pumping` is the circuit, not the model: an LDO cannot sink, so
  current driven into its output (a clamp diode, a pull-up from a higher rail, an op-amp output)
  that the rail's loads do not take pushes the rail up. Report it as a design finding with the
  sources it names.
- `not modelled:` lists, per model kind, what the built-in model leaves out (thermal shutdown,
  saturation, temperature ...); `tool_help simulate` says what each does to the result and which
  `models` key fills it in. Mention the ones that matter for your question when you report.

## PDN impedance (pdn)

`pdn {net: "+1V8"}` works out Z(f) at the load from the layout: each capacitor between the rail
and its ground as ESR + (body ESL + its mounting) + C_eff, the plane pair's capacitance, the
regulator (`vrm {r, l}`; 2 mΩ + 20 nH assumed when not given) and the load's own vias. The
mounting comes from the board: the track from each pad to its vias, the via loop down to the
rail's and the ground's planes, the plane pair from the capacitor to the load. Read the
capacitor lines (by SRF): `L 400 pH + 1.3 nH (tracks 0.2, vias 0.9, planes 0.3)` says where
each one's inductance is, so you can tell a far capacitor from a poorly mounted one.

- The target is yours: `target` (ohm), e.g. V × ripple % / transient current
  (1.0 V, 3%, 10 A: 3 mΩ). Without it no verdict, only the peaks and the lowest |Z|.
- Peaks are named by the capacitors on each side (`between 1 µF ... and 100 nF ...`): add a value
  between them, or cut the mounting of the higher one (vias next to the pads, a via in pad).
  Try it before placing: `add [{c: "2.2u", package: "0402", count: 4}]` (the board's median
  mounting), `models {"C12": {"mount": "0.3n"}}` (as if re-routed), `exclude`.
- The load defaults to the part with most pads on the rail; give `at` for another IC.
- `volts` sets the DC bias voltage when the name has none. MLCCs lose a lot at their rated
  voltage (est.), so check C_eff, not the value.
- Limits: lumped planes (no cavity resonances); a peak above every SRF (planes with the
  mounting) is rough in height. Above ~100 MHz the package and die capacitance dominate; they
  are not in the board.

## Reflections and series termination (reflection)

`reflection {net: "CLK"}` simulates the net's edge as routed: every track piece a lossless line
with its layer's and width's Z0 and delay, the driver a step through `rout`, each receiver
`cin`. It runs as routed and with a series resistor of Z0 − rout (E24), and reports per
receiver the overshoot, ringback, flight time, settling and the 50% crossings (more than one:
not monotonic, which matters on a clock or strobe).

- Give the driver's numbers from the datasheet or IBIS: `rise` (10-90%), `rout`, `vdd`, and
  `cin` for the receivers. Defaults (1 ns, 30 Ω, 3.3 V, 3 pF) are said as assumed.
- The `2·TD against the rise` ratio in the copper line: well under 1/3 the line is short
  (lumped) and termination rarely matters; around 1 or more, read the waveforms.
- A series resistor already on the net (driver → R → line) is found: the driver is fetched
  from the other side, and the suggestion replaces its value. `rs [22, 33]` tries values.
- `driver "U3.12"` when there are several outputs (a bus); one net at a time, single-ended
  (for a pair, each member).
- Not in it: losses, via barrels, coupling to other nets (that is `audit` crosstalk), packages.

## A new project (project new)

No KiCad running yet: `launch_kicad` first (no path: an empty one), then:

`project {new: {path: "/abs/folder", copper_layers: 4, outline: [60, 40]}}` writes
`<name>.kicad_pro`, `.kicad_pcb` and `.kicad_sch` in the folder (made when missing), opens
them, sets the layers and a stackup (or `stackup: "JLC04161H-7628"`), draws the outline
(centred on the sheet clear of the title block; A3 or larger when it does not fit A4) and
saves. `project {rename: "new_name"}` renames the open project's files in their folder (saved
first, then reopened); not in the desktop editor. It never writes over a file: an existing project is opened with `project {open:
"/abs/board.kicad_pcb"}`. Both are refused while the open board has unsaved changes (`discard=true` drops
them). KiCadD ships no symbol libraries: start the schematic with `lcsc_fetch` / `sch_add_part
lcsc=...` or `lib_create_symbol`.

## The user's web view

When kicadd-mcp serves HTTP, the user may be watching in a browser: your edits show at once,
the charts of `simulate` / `pdn` / `reflection` appear in its Chart tab without `plot=true`
(ask for the PNG only when you need to look at it yourself), and the user can pause your edits
from there ("paused: ...", see the ground rules).

## Starting and stopping KiCad (launch_kicad / close_kicad)

"no KiCad is running here yet: launch_kicad starts one" (at once, on any tool that needs it) or "is
KiCadD running?": nothing serves kicadd-mcp's socket. `launch_kicad {path: "/abs/project"}` starts the headless server there
(no path: an empty one, then `project {new}` / `project {open}`); `mode: "desktop"` starts the PCB
editor on the project's board instead, for a user to watch, review and route. It is refused
while a KiCad already answers (use `project {open}` to switch the server's board). `close_kicad`
stops only what `launch_kicad` started, refused while the board or the schematic has unsaved
changes: save (`save_board`, `sch_save`) or pass `discard=true`. Over HTTP both need
kicadd-mcp's `--allow-launch`. A KiCad the user started is theirs: never kill or quit it
(signals, AppleScript, taskkill); save, check `board_diff`, and ask the user to close it.

Files are KiCad's while it has them open. Edit them with the tools; when a file was changed on
disk anyway, `save_board` / `sch_save` refuse (they would overwrite that change): `project
{reload: true}` takes the disk's version into both editors, `overwrite=true` keeps the open one.

## A new board (outline, layers, rules, pours)

From a blank project, before placing parts:

1. `board_setup` shows the layers and stackup. `copper_layers=4` (and `thickness`,
   `outer_copper_oz`, `inner_copper_oz`) makes a new stackup like Board Setup's default.
   For controlled impedance use the fab's own: `stackup="JLC04161H-7628"` (`stackup="list"`
   names JLCPCB's 4- and 6-layer 1.6 mm ones) sets its prepreg / core thicknesses and Dk; the
   Dk values differ between JLCPCB's pages, so have the user check widths with JLCPCB's
   impedance calculator. Fewer layers only once the inner ones are empty.
2. `set_rules preset="jlcpcb_2layer"` (or `jlcpcb_4layer`) sets the board minimums to the
   fab's standard process and raises the Default class to them. Add net classes in the same
   call. The numbers are the fab's published ones as of a date; tell the user to check them
   before ordering.
3. `board_outline rect=[x0, y0, x1, y1] corner_radius=1 hole_inset=3.5` replaces the outline
   and puts M3 holes (H1..H4, out of the BOM and the CPL) at the corners. `cutouts` adds
   slots or round holes in the board; `holes` adds holes at chosen points (plated to GND
   with `{"x", "y", "plated": true, "net": "GND"}`, once `sync_pcb` brought that net). `keep_old=true` adds to the outline
   there is. Read the warnings: a hole where a part already has one is left out; a hole on a
   part or through a track, a cut-out through tracks, and tracks outside a new outline are
   listed at once (DRC would show them later).
4. `zones create={"net": "GND"}` pours GND over the board outline on F.Cu and B.Cu (or
   `layers: ["In1.Cu"]` for a plane; `rect: [x0, y0, x1, y1]` or `outline` for part of the board). Pour after sync_pcb, once the net exists. Two zones of
   different nets on the same layer need different priorities: the higher one is filled, the
   other keeps clear. A new zone inside a bigger one gets the higher priority by itself; an
   overlap at the same priority comes with a warning and the `zones ids=[...] priority=1`
   call that settles it.
   Where no copper may be (under an antenna, a module's datasheet clearance): `zones
   {"keepout": {"rect": [x0, y0, x1, y1]}}` before pouring and routing, every copper layer by
   default. Pour over the whole board then: the fill, the router and DRC keep out of it.
5. All of them are one `undo` each.
6. After routing: `stitch_vias` (GND by default, 5 mm grid, also one via in each island of
   the pour that has none; `at: [[x, y], ...]` with `net`: vias just there, e.g. one a
   route's `via` waypoint can't make with no track to it) and `teardrops` (vias and through-hole pads; `smd=true` for SMD
   pads). Both are one `undo`, and both refill the zones.
   Deleted stitching vias to make room for a route? Put the area back afterwards with
   `stitch_vias {area: [x0, y0, x1, y1], spacing: <the spacing used the first time>, dry_run: true}`,
   then without `dry_run`. The grid is fixed to the board, so the same spacing brings the vias back
   where they were (a new track there blocks its point). Vias of the net nearby are kept clear of.
   Without `spacing` the 5 mm default grid is used, which may add none in a small area.

## Schematic to board, placement

1. `sync_pcb dry_run=true`, read it, then `sync_pcb` (one `undo` takes it all back). New
   footprints land outside the outline. A warning that a reference "is already on the board"
   means a part placed by hand (`add_footprint`) has the same ref as a symbol: the sync adds a
   second one. Delete the board's one, or renumber it:
   `pcb_set_fields parts={"R22": {"Reference": "R23"}}`. `run_drc` and `export {fab}` also warn
   about a reference used twice, and `export {fab}` about parts outside the outline.
   Tidy numbering (R1, R2, ... in position order, or the "R?" of parts placed unnumbered):
   `sch_annotate dry_run=true` to see it, then `sch_annotate` (`reset=true` renumbers every
   part; `sheet` or `refs` limits it) and `sync_pcb`: the board's parts are renamed in place
   (matched by UUID), nothing moves. Renumbering after the user has seen the board changes the
   refs on its silkscreen and in the BOM: ask first.
   `update_footprints=true` swaps footprints whose Footprint field changed; `"changed"` also
   reloads those the library now has otherwise (an edited `lcsc.pretty` footprint), keeping
   place, side, nets, fields and their layout, and lists what differed. On an older board it can
   list many parts (the installed libraries moved on): `dry_run=true` first.
   Fabrication attributes (DNP, exclude from BOM / position files) come from the symbol: one
   set on the board only (`pcb_set_fields`) is dropped by the sync. The answer lists it with
   the `sch_set_fields` call that keeps it: set it on the symbol, then sync again.
2. **Placing: you decide the arrangement, the tools carry it out.** You know what the circuit is
   for; `auto_place` only sees wire length, crossings and area.
   a. Put down yourself, with `move_footprints {parts: {...}}` (many parts in one call, absolute
      places): connectors where the enclosure or the cable wants them, the main ICs so that the
      signals flow from one to the next without crossing, each power stage with its input
      capacitor, switch, diode, inductor and output capacitor as one tight group, analog front
      ends, crystals and measurement loops short and away from switching parts. Look up part sizes
      (`query_area` lists courtyards) and pins first, and turn each IC so that its pins face what
      they connect to.
   b. The rest, either way: go on yourself block by block (decoupling capacitors at their pin,
      then each block's resistors next to the pin they serve), or `auto_place` with all of step a
      in `fixed` for the many small parts. On a small board (some 50 parts) going on by hand is
      worth it; with a hundred parts and more, let `auto_place` do the small ones.
   c. `placement {save: "a"}` keeps the arrangement; try another (your own, or a draft from
      `auto_place`), and `placement` lists them side by side: wire length, crossings, overlaps.
      `placement {restore: "a"}` brings every part back in one step, however many edits later.
      Fewer crossings route better; most crossings go away by turning an IC, swapping two
      blocks, or turning a two-pin part round. Do this before routing: tracks do not move along.
   d. Before routing: no courtyard overlaps, nothing off the board, `board_render` looked at.
      Then `silk_tidy {}`, always when parts were placed by hand: the references came along and lie
      over pads and neighbours (`move_footprints` says how many); after the last move, once.
   Do not keep an `auto_place` result only because it is there: when you would place the parts
   differently, `undo` it (one step) and place them.
   `auto_place` options: `groups` or the Block field to keep functional blocks together, `rules`
   (edge, region, rotation, near), `fixed` for parts that must not move, `back_decaps`; default
   the parts outside the board. A rough `region` for each larger IC adds a little on some boards.
   Measured with `route_short`: four demo boards, about 73 % of the connections routed with no
   rules, 77 % with the connectors fixed, 81 % as people had placed them.
   More `spacing` or `escape_room` than the default does not help on a dense board: the parts end
   up farther apart and fewer connections route.
   A region rule on a block: `{"region": {"block:AFE": [x0, y0, x1, y1]}}` keeps every part of
   that block (Block field or `groups` name) inside the box.
   `measure_only=true` reports the numbers without moving anything.
   **Decoupling capacitors** (C* from a supply to ground) are dealt out one per power pin of the
   ICs on that supply (the symbols' pin types; bulk ones after the small), placed right after
   their IC, and listed: "decoupling, pad to pin, farthest first: C5 U1.17 1.9 mm, ...". It is a
   guess from the netlist: check it against the datasheet (which pin wants which value) and move
   one with a rule to a pin, `{"near": [{"refs": ["C5", "U1.17"], "max": 2}]}`: measured from that
   pin to C5's pad on its net, as `audit`'s `max_decap_mm`. Without a pin (`["C5", "U1"]`) a near
   rule measures between the parts' **centres**: 8 mm is hardly outside a 10 x 10 mm LQFP. By case:
   - a pin that is not there, or on a net the capacitor is not on: refused, with the pins that would do;
   - several pads with that number: the nearest; a pad with no number cannot be named: use the part;
   - a QFN's exposed pad is not given a cap by itself (unless the supply's only pad); name it to have one there;
   - a BGA's inner ball: from the top no nearer than the body's edge; `back_decaps=true` puts it under;
   - on the other side of the board the distance is the one seen from above (the vias are not counted);
   - no pin types on the board (never through `sync_pcb`): by the net alone, said.
   A rule not met says why: "4.6 mm apart (max 2); 2.1 mm fits there but for R7, C3" (move those,
   or fix the capacitor first), or "2.6 mm is the least that fits here" (then `escape_room`, `back_decaps`
   or a larger `max`). The rest of the placement is applied all the same.
   Connectors (USB, RJ45, DC jack): an edge rule `{"J1": "left"}` turns one to open over that
   edge, with the footprint's own "PCB Edge" line on the board edge (KiCad's library has it for
   many connectors), else its courtyard front flush with the edge. The opening comes from that
   line, else the courtyard reaching past the pads, else the 3D model's body past them (an
   edge-launch SMA), else the pads; with none of them it is not a connector to the rule (the
   reply says so): give `rotation` yourself. From the pads it is a guess (the reply says that too). `{"J1": {"side": "left",
   "overhang": 1}}` puts the front 1 mm past the edge; `"inside": true` keeps it inside. The
   reply's `edge:` lines say which way each went and why; check flush ones against the
   connector's datasheet (the enclosure decides the real overhang).
   A pin header at an edge: `{"J2": {"side": "top", "along": true}}` lays its row along that
   edge (no need to guess a `rotation`: at 0 a KiCad 1xN header's row runs up and down, along
   a left / right edge). Every edge-ruled part gets an `edge:` line with the edge it ended at,
   its rotation and whether its long side runs along it.
   A fine-pitch IC (QFN / QFP / BGA, 0.65 mm pitch or less) keeps a ring of 2 pitches + a track
   past its pads free of other courtyards (the reply's "escape room" line), so decaps and their
   vias don't block its escape; `escape_room` (mm) changes it, 0 turns it off. `back_decaps`
   turns only capacitors (C*) under their pin; a button or resistor at an IC pin stays on top.
3. On a board that is already placed or routed, `auto_place` keeps the current placement when
   the new one is not better (`force=true` applies it anyway). Tracks are obstacles: rip up
   with `delete_tracks` first if the parts should really move. Among tracks, each pad keeps
   room for one more track beside it (`track_room`, default the class's track width +
   clearance; 0 lets a part into a channel it fits but can't be wired from), and the reply
   names the placed pads with the least room. `keepout: [[x0, y0, x1, y1], ...]` (or
   `{"area": [...], "side": "top"}`) keeps areas free of parts, e.g. a routing channel.
4. After moving parts: `refill_zones`, then `run_drc`. Zones keep their old shape until
   refilled, and that shows up as clearance / soldermask errors that are not real.
5. Fine-tune with `move_footprints` (every reply carries a local DRC of the moved parts) and
   `run_drc {refs, local: true}` (the same check without moving): by a delta (`refs`, `dx`, `dy`, `rotate`, `flip`), or to absolute places,
   `parts {"U1": {"x": 105, "y": 120, "rotation": 90, "side": "bottom"}, "C3": {...}}`, many
   parts in one undoable edit. `query_area ref="U1" radius=1` gives the part's own position,
   side and rotation first, then its neighbours.
6. **A dense board** (a small outline, parts on both sides): `auto_place` keeps room for each
   part's courtyard *and* its silkscreen (reference text, outline) by default. When it says
   "no room" with an area that should do, use `silk_room=false` (courtyards only, as DRC
   checks them; `silk_tidy` or hidden references afterwards), `spacing` 0.1 or 0, and `back`
   for the parts that may go underneath. The "no room" line gives the area per side.

**Before placing a dense or two-sided board, plan it on paper:**
- **Area per side.** Add up the courtyards. The connectors usually fix one side; is the rest
  room for everything else?
- **Pair order.** A part on the bottom is mirrored. An IC on B.Cu presents its pins in the
  opposite order to a connector on F.Cu, so every D+/D- pair between them must cross (a via
  pair each). Prefer the high-speed IC on the connectors' side, or check that the pins' order
  matches the connector before flipping it.
- **Pair order is checked:** `audit sections=["diff_pair"]` has a "pair order" line naming the
  pairs whose P and N swap between two parts (straight lines P-P and N-N cross) as placed,
  routed or not. Check it right after placing, before routing the pairs. `move_footprints` and
  `auto_place` also add a "pair order" note when the parts just moved leave a pair swapped
  (nothing when it is fine). Example: the hub IC U1 on top, a USB-A connector J2 moved to
  `"side": "bottom"`. J2 is mirrored, so its D+ and D- swap sides as U1 sees them, and the move answers
  `note: pair order (a placement check, not of the routing): 1 of 1 pair(s) have P and N swapped ... USB1_P / USB1_N: U1 - J2 (bottom)`.
  Fix it before routing: put J2 back on top, turn it, move U1's side, or accept a via pair. A
  USB-C's doubled D+ / D- pads (A6 / B6, A7 / B7) fit either order, and are not reported.
  Unrouted, it compares straight lines between the pads. Once a pair is routed it looks at the
  copper too: P and N tracks that cross seen from above (on two layers) are listed with the
  point ("routed: crosses at x,y"); a pair routed round with no crossing (a U-turn escape out of
  the pin row and back in) is named apart as going round, not swapped. Judge routed pairs with
  the diff pair rows (skew, uncoupled) and DRC.
- **USB-C's two rows.** The A and B rows swap D+ / D- under the connector: pair order does not
  report it (either order fits), but routing still takes a via pair to cross.
- **Thin board for 2-layer impedance.** On 2 layers the plane is the whole board away. 90 Ω
  differential on 1.6 mm needs about 0.7 mm tracks, impossible at a fine-pitch IC. Either take
  a thinner board (0.8 mm: about 0.55 mm), or accept a higher Zdiff on short runs: USB 2.0
  tolerates about 110-130 Ω over a few cm, and hand designs on 2 layers often run there. Say
  which you chose. `impedance z=50 ground_gap=0.15` gives a single track's width with ground
  poured beside it (coplanar waveguide with ground, CPWG): narrower than the plain microstrip.

## Routing (the repetitive part, not an autorouter)

The tools draw tracks the way KiCad's interactive router does (around obstacles, never moving
existing copper, net class widths and vias, clearance / keepout / edge rules). You decide what
to connect and where to change layer; the user routes what needs judgement (buses, diff pairs,
length matching, dense escapes).

0. Save as you go: the board lives in the server's memory until `save_board`. Save right
   after placement and every few routing calls (and `sch_save` after schematic work), so a
   server restart or crash loses minutes, not the whole layout.
1. Placement first, then `fanout nets=["GND", ...]` on boards with planes or a ground pour on
   the other side: a via next to each SMD pad. Through-hole pads are skipped; a net without a
   zone on another layer is only warned about. It refills the pours first, so after routing
   "already joined" means joined to today's fill (a pad on a pour island cut off from the rest
   counts as not joined).
2. `route_short` with the parts (or nets) and a `max_length` (e.g. 10 mm): decoupling caps,
   pull-ups, LED resistors. `dry_run=true` first to see what would fail. Nets with a copper
   zone are skipped (listed: the pour joins them) unless named in `nets` or `include_poured`;
   a net to be poured later goes in `skip_nets` (globs), or it is drawn as tracks. It goes shortest first.
   Where one layer won't do it adds vias: one on the way for ends on different sides, over the
   other side and back for a blocked one (`vias=false`: none). Via spots are tried first along
   the straight line, then at free spots round it (a gap beside a part). The via search has
   45 s per call: on a dense board the connections after that say "vias not tried"; route
   them again in smaller groups. On a dense board run it per
   block (`refs` of one IC and its passives) rather than for everything at once, so the long
   ones don't take the channels the short ones need.
   A whole net (or several): `route_short {nets: ["+3V3"]}` without `max_length`. Its pairs are
   the ratsnest's (a minimum spanning tree to the nearest copper of the net: pads, tracks, vias),
   routed shortest first, each failure with how far it got. Don't plan the pairs yourself and
   call `route` once per pair: that is the same work, slower, and easy to get in the wrong order.
3. One connection: `route from="U1.5"` (to the nearest unrouted connection) or `to="C3.1"`.
   Use `route` where the path matters (waypoints, a layer change at a chosen spot) or where
   `route_short` failed; a point on a track of the net (`from: [x, y]`) starts on its centreline.
   Steer it with `waypoints: [[x, y], ...]`; change layer with `[x, y, "B.Cu"]` among them, or
   `via: [x, y]`. Pick via spots with `query_area x=.. y=.. radius=2 via_net="NET"`: free
   spots for that net's via (clear of other-net copper on every layer, off pads), nearest
   first. `query_area` pad rows carry the pad's copper size as placed (`0.3x1.5`). Between two
   waypoints the router may still go round something; the reply says how far it leaves the
   box between them ("leaves the way through the waypoints by ..."), and `strict=true` refuses
   such a route instead.
4. Read the numbers: length vs the straight line (above ~1.5x it detours), segments, vias, the
   narrowest gap. A failure says how far it got and what is in the way: `delete_tracks` that,
   move a part, or give waypoints round it. A via that does not fit names all that is in its
   way, each with its gap and the gap needed, and the nearest free spots ("nearest free:
   12.9,40.4 (0.67 mm away)"): use one of those instead of trying coordinates. Between close pads (a solder jumper, fine pitch)
   "the way out ... is tight": a narrower `width`, or start at a point inside the pad on the side
   the track leaves (`from: [x, y]`), not at its centre.
   A route that changes layer reports them in order ("F.Cu -> B.Cu"). The width says where it
   came from: `width 0.5 (netclass 'Power')`; a net of a diff pair takes its class's diff pair
   width. `set_rules` takes effect at once. A width "(board minimum track width)" on a power
   net means no class gives it one: set it with `set_rules`.
5. Everything of one call is one `undo`. Then `refill_zones` and `run_drc`.
   The `unconnected=` count of every tool reads the same way: moves leave large nets (GND,
   power) out until something rebuilds them ("excl. deferred nets: GND"); after route_short,
   fanout or stitch_vias they are in, with their share ("incl. GND 24"). A jump between two
   replies is that, not something broken; `board_summary` gives the full count (its last line).
6. Pour ties: `route from="C12.2" to="zone"` ends on the net's own pour: on the pad's layer
   when the pour is there, else with a via down to the nearest layer that has it (not in the
   pad). It tries the nearest spots in the fill until one works. Use it for VBUS / power pads
   to their pours; `fanout` does many GND / supply pads at once. A pad already in its pour
   with a starved thermal (DRC `starved_thermal`, too few spokes reach copper):
   `refill_zones {"fix_thermals": true}` puts a short track across the relief gap where the pour
   has no spoke, else a track to a via within 3 mm in the net's pour on another layer, for every
   such pad, in one undo; nothing that breaks a rule or cuts into another net's pour. What it could not fix is listed with what is
   in the way: move that, or ask the user before making the pour solid (`zones` connection solid
   is every pad of that pour, harder to solder by hand). By hand: `waypoints: [[x, y, "B.Cu"]]`
   through a via to the pour on that layer, or a short track from the pad into its own pour.
   With a via waypoint over the pour (`[x, y, "In2.Cu"]`, or `via: [x, y]`: any layer the
   pour is on) the route ends in that one via ("via into the pour In2.Cu"); `from: [x, y]` on a
   stub's end with `via` at the same point places just the via. `run_drc` gives the ways out
   of a `starved_thermal` with the pad and net filled in. `stitch_vias` on a net poured on one layer
   only (an inner +3V3 plane) needs `area` (where its tracks or pads will reach the vias).
8. Fine-pitch escape (QFN 0.4 mm): a class width wider than fits out of a pin (0.2 mm pad, 0.4
   pitch, 0.15 clearance: 0.3 mm at most) is necked by `route` / `route_short` / `fanout` to the
   widest that fits for the pad's length, then widened ("necked to 0.30 mm out of U1.10"); a gap
   of exactly the clearance passes. A `width` you give is kept as given. Power pins: a short stub
   out of the pin, then a via, often in the pad ring between the pins and the exposed pad
   (`query_area via_net` lists such spots, marked `*`); a smaller via helps (JLC: 0.45 / 0.2 mm,
   `set_rules` via_diameter / via_drill).
   **An external router's result** (or tracks a script worked out): `add_tracks`, not an edit of
   the .kicad_pcb (that needs a reload and loses the board's undo). Have the router write a JSON
   file `{"tracks": [{"net", "layer", "width", "points": [[x, y], ...]}], "vias": [{"net", "at",
   "diameter", "drill"}]}` (mm, Y down; sizes left out are the net class's) and pass its absolute
   path as `file`: up to 20000 segments and vias, against 500 in the arguments. The whole batch is
   checked against the board and itself; with any violation nothing is written and all of them are
   listed (`tracks[17] /USB_D+ F.Cu @12.5,40: 0.08 mm to pad U1.7 [GND] (needs 0.15)`): fix those
   items and send it again. Over 200: "N violations in all (the first 200 shown, the full list:
   <path>)", read that file. `replace=true` swaps the unlocked tracks of just the nets in the
   batch in the same undo step, and only once the new ones pass, so a refused batch leaves the old
   routing whole: use it to re-route. `force=true` writes despite violations and still lists them:
   only for work in progress, and say so to the user. Then `refill_zones` and `run_drc` (zone
   fills are not checked before).
7. Rip-up: `delete_tracks` filters narrow each other (`nets: ["GND"], region: [...]` deletes
   only GND inside the box). The reply lists what went, per net: check it before going on
   (`undo` brings it back).

## Rules and zones

- `set_rules` with no arguments first: the rules as they are. With arguments it adds/changes net classes, assigns nets by pattern
  (`{"+5V": "Power", "/USB_D*": "USB"}`) and sets board minimums; it reports the DRC error
  count before and after. An assignment stays in the project and is matched whenever a net's
  class is read (nets added by `sync_pcb` later included); the same pattern again replaces it,
  an empty netclass (`{"NOPE*": ""}`) removes it. Existing tracks keep their width. A class for a current:
  `{"classes": {"VIN_2A": {"current": 2}}, "assign": {"VIN": "VIN_2A"}}` sets the IPC-2221 width
  for the board's outer copper (the note says what inner layers would need).
- Controlled impedance: set the fab's stackup first (`board_setup stackup="JLC04161H-7628"`),
  then `impedance z=50` (or `z_diff=90 gap=0.2`) shows each copper layer's width; `width` alone
  gives a width's impedance. `set_rules {"classes": {"RF": {"impedance": 50}, "USB":
  {"diff_impedance": 90, "diff_pair_gap": 0.15}}}` writes them into net classes, for F.Cu unless
  `impedance_layer` names another (a class has one width: the note gives the other layers').
  A pair with no gap given uses the class's clearance as the gap. The reference planes are the
  nearest layers poured over 40% of the board (not their name or Board Setup type; an empty layer
  counts as a plane to be), so a layer next to another signal layer is measured to the plane
  beyond (`across In2.Cu` in the line, its copper in H). The note lists each layer's coverage:
  if a layer meant as a plane shows as a signal layer, pour it (`zones create`) and look again;
  the response also says which planes are not poured. Tell the user to check the widths with the
  fab's calculator before ordering.
- `zones` lists copper zones; with `nets` / `layers` / `ids` / `all` and new values it changes
  clearance, minimum width, priority or pad connection and refills. `create` makes a new one
  (see "A new board").
- After `undo` (or redo) of a zone, outline or layer edit, the fills are of the other state:
  the response says so. `refill_zones` before reading `unconnected` or running DRC.

## Board graphics and texts, silkscreen fields, moving the board

- `pcb_shapes` (`pcb_text` before beta.23): no arguments lists the
  board's graphics and texts with ids; `layers`, `kinds`, `area` narrow it. `add` takes shapes
  (`{"kind": "line", "points": [[x0, y0], [x1, y1]], "layer": "F.SilkS"}`; rect, arc (start, a
  point on it, end), circle (centre + radius), poly) and texts (`{"text": "REV A", "at": [x, y]}`);
  `edit` (by `id`, or `match` for a text; `by: [dx, dy]` moves, new `points` reshape) / `remove`.
  A group (a silkscreen table with its box and arrows) moves together:
  `{"area": [x0, y0, x1, y1], "layers": ["F.SilkS"], "move_by": [5, 0]}`. `${REVISION}` and other
  variables stay as written (the list shows what they print). Back layers read mirrored.
- Changing the outline: a whole new one with `board_outline` (`polygon [[x, y, r?], ...]` for any
  shape, e.g. a USB-C tab); part of it with `pcb_shapes` on Edge.Cuts (remove a line, add the
  tab's lines and arcs, or move an edge and the ends of the lines meeting it). The reply says if
  the outline is still closed. Pours that were the old outline take the new one; other zones are
  listed and left (`zones {ids, outline: "board"}` for those you want too).
- A part's reference / value on the silkscreen: `pcb_set_fields` with a layout per field,
  `{"R1": {"Value": {"layer": "silk", "at": [0, 1.5], "size": 0.8}}}` (`at` from the part's
  origin, board axes), or `silk` for many at once: `refs [...]` (patterns too: `["C*"]`) with `set {"silk":
  "value_only"}` (or `ref_only`, `both`, `none`; the other one goes to Fab). Then `silk_tidy`
  and `board_render layers=["silk"]` to check. Layouts survive `sync_pcb`.
- `board_transform {dx, dy}` or `{center_on_sheet: true}` moves everything (tracks, zones and
  their fills, the outline, texts, origins) as one edit; the reply gives the unrouted count
  before and after, which must match. `dry_run` first on a routed board.

## Look at it

`board_render` returns a PNG of the board as it is (KiCad's own plot: copper, pads, pours,
silkscreen, outline) with mm rulers on the top and left and the unrouted connections as thin
white lines. `refs` frames parts (and zooms to them), `nets` draws nets in cyan, `area`
crops, `layers: ["silk"]` (silkscreen, the mask openings where the pads are, outline) /
`["fab"]` / names, `back=true` from below (mirrored). Use it for
what coordinates do not show: silkscreen over pads, part orientation, crowding, how a route
runs. Keep `size` modest (default 1200 px) unless the detail needs more.

`sch_render` does the same for a schematic sheet: KiCad's plot with mm rulers in the
coordinates `sch_summary` gives. `refs` frames parts (and goes to their sheet), `nets` draws a
net's wires, labels and pins in blue, `sheet` / `area` / `frame=true` (the whole page with its
title block; refs / nets are still marked but not zoomed to). Look at it after a group of `sch_add_part` / `sch_connect` edits: overlapping
symbols or text, labels away from their wires, a sheet that does not read well.

`board_render {view: "3d"}` is the assembled board in 3D (KiCad's raytracer, from the board in memory):
`side` top / bottom / front / back / left / right, `rot_x` etc. to tilt (`side: "top", rot_x:
-40` looks at it at an angle), `zoom` (a factor), `size` (the width; 4:3). Use it for connectors at the edge, tall parts, what is on
the bottom. Only VRML models load in this build (the LCSC parts' are VRML): the answer lists the
parts drawn without a body; that is not a fault of the board.

`kicad-cli` (KiCadD's own, for what no tool does): Windows `C:\KiCadD\bin\kicad-cli.exe`;
Linux, a build: `build/kicad/kicad-cli` with `KICAD_RUN_FROM_BUILD_DIR=1`. It reads the saved
files, not the board in memory: `save_board` / `sch_save` first. Common: `pcb export svg
--mode-single --layers F.Silkscreen,Edge.Cuts -o silk.svg board.kicad_pcb`, `pcb export pdf`,
`pcb drc`, `sch export pdf`, `sch erc`. To look at the board, `board_render` comes first (it
includes unsaved edits).

## Manufacturing (JLCPCB)

1. `refill_zones` and a clean `run_drc` (or the user's agreement on what remains).
   `export {fab: {}}` runs the DRC itself and puts the error count first, then audit's warnings; `strict=true` writes
   nothing while there are DRC errors, a reference twice or parts off the board.
2. Silkscreen: `silk_tidy dry_run=true` lists references over pads, over each other or off the
   board and where they would go; `silk_tidy` moves them (one undo), then `board_render
   layers=["silk"]` to look. References that read as another part's (nearer its courtyard than
   their own) or as nobody's (over 2 text heights off: `far_heights`) are moved too, only where that
   gets better and nothing else worse; what stays is listed ("no clearer free spot"): dense spots,
   leave them or give the parts room. `unclear=false` only lists them; `all=true` places every one asked.
3. Parts not to be assembled: `sch_set_fields` / `pcb_set_fields` with `dnp` or
   `exclude_from_bom` (they leave both BOM and CPL).
4. `export {fab: {}}`: Gerbers, drill, the upload zip, BOM and CPL in JLCPCB's columns, from the
   design in memory. Read its notes: BOM lines without an LCSC number, through-hole parts in
   the CPL, rotations to check in JLCPCB's preview. Pass on what the DRC and `audit` still warn
   about, with the numbers: what may stay is the user's decision.
5. The schematic for the documents or a review: `export {schematic_pdf: {}}` (every sheet in one PDF,
   unsaved edits included; default `<project>/<schematic>.pdf`).
6. The assembly drawing for the assembler: `export {assembly: {}}` (a PDF in `<project>/fab`: the top,
   and the bottom seen from below when parts are there; DNP parts crossed out). One `export`
   call can write all three: `{fab: {strict: true}, assembly: {}, schematic_pdf: {}}`. A
   `board_render {view: "3d"}` of each side shows the result to the user.

## Fewer extended parts (JLCPCB setup fees)

Each extended part type costs a setup fee at JLCPCB; basic and preferred types do not. When the
user asks to cut the assembly cost:
1. `export {fab: {}}`: its JLCPCB note lists the extended SMT types by LCSC number with their
   refs (one type per number; through-hole ones are listed apart: a fee only if JLCPCB solders them).
2. For each, `lcsc_search {like: "C85973", basic_only: true, live: 0}`. It searches with that part's
   value, package and dielectric, a voltage rating at least as high and a tolerance at most as wide
   (its first line says what it took). For an IC or another part without a value it uses the subcategory
   and package; for an LDO also Vout, Vin max and Iout, for an op-amp the supply range and
   rail-to-rail in / out, from the data. A hit marked `[no data: supply_min, ...]` has no value for
   those in the data: check its datasheet before using it. The channel count is not in the data:
   check it yourself. Add `where` for anything else that matters (`{"gbw": ">=1M"}`); your own
   `where` for a key replaces like's condition.
   Nothing found means no basic part of that exact spec. Loosen one condition yourself
   (`dielectric`, `tolerance`, `package`) and say why the loosened part still does the job
   (a C0G filter capacitor going X7R does not).
3. Merging types is a design decision: similar values in one role (pull-ups 4.7k and 10k,
   decoupling 100 nF and 220 nF) could become one value. Propose it with the reason; do not do it
   silently.
4. Swap with `sch_set_fields {"C11": {"LCSC": "C1588", "Value": "..."}}` (or `lcsc_match pick`),
   `sync_pcb`, then run `simulate` again on the circuits you touched, and run `audit`. Run `export {fab}`
   again for the new count and fee.

## A bring-up table (what to measure on the first board)

When the user wants a power-on checklist, build it from facts the tools give and say where each
number comes from:
1. Nets to measure: the input supply, each regulator's output, the analog supplies (after a
   bead), references, bias points, and key outputs (a buffer's output, a divider's tap).
2. Expected value and range: `simulate` op on the circuit that sets each net (`around` the
   regulators / references / buffers, `sources` for the input, `loads` for what the rail feeds).
   A supply fed through a ferrite bead or resistor is `sources {net: null}`. `corners: true`
   moves every R / C / L together, so a divider's ratio does not move. For a divider's range set the two
   resistors to opposite ends with `models {R6: {r: ...}, R7: {r: ...}}`. A regulator's or reference's output
   accuracy is not in the model: take its range from the datasheet (e.g. ±2%). A net with no
   model (an ADC's internal reference, a part left out) is "unknown": say so, do not guess.
3. Where to probe: `query_net {net}` lists each pad with its layer and position; `THT` marks a
   through-hole pad (reachable from both sides). Prefer a test point (TP*), then a through-hole
   pad, then a two-terminal part's pad on the top side (a capacitor or resistor on the net). Avoid
   IC pins with fine pitch, the bottom side, and pads under a part body (QFN centre pads,
   connectors' inner pins).
   Give each point its ground reference: the nearest GND pad of the same kind (`query_area`
   around the point).
4. The table: net, probe point (ref.pin and x, y mm), expected, range, source of the number
   (simulate / datasheet / unknown). Then `board_render {marks: [[x, y, "label"], ...]}` puts the
   points on a picture for the user.

## A schematic PDF (no design files)

For someone else's board, a datasheet's reference design, or a design whose sources are lost:
`pdf_open`, `pdf_find`, `pdf_render` and `pdf_nets` read the PDF itself, with no project open.

1. `pdf_open {path}`: the pages, the program that made it, and the colours with a guess of
   which are wires, pins and bodies. A PDF with no text layer (a scan) only renders: there is
   no OCR, so say so.
2. `pdf_nets`: the parts, pins and nets, plus a "to check" line. Read that line before using
   the nets. Look at its items rather than explaining them away: two names on one net, a named
   net on one pin, pins on nothing, pins alone on a wire (no other pin, no name: as open as a
   pin on nothing), wire ends on nothing, name-like texts on no net. Parts marked DNP are
   read from KiCad's faded drawing: they are on the sheet but not fitted.
3. **Look before trusting a guess.** Off-page names (TA0, PD_00), a ground symbol with no text
   (`GND?`, `SYMBOL?n`), or several labels close together around one wire: `pdf_find` the
   text for its position, then `pdf_render {around: [x, y], size: [30, 20]}` and decide from
   the picture. `pdf_render {around: "U3"}` with no `page` opens the first page U3 is on (the
   others listed). `/regex/` in `pdf_find` is ECMAScript, already blind to case. One look settles more than another round of guessing.
4. Then answer the question: `pdf_nets {parts: ["U3"]}` gives each pin and its net, and `nets:
   ["ECS_*"]` gives those nets with where each name came from. `show: "netlist"` gives
   every net in one go, to compare with a board or another netlist.

What it is not: the design. Pin numbers that are not drawn (two-pin parts) read `~1 ~2`, left
or top first. A hierarchical design's local labels with the same name are joined across pages,
and the header says so. Colours guessed wrong (`pdf_open` lists them) are fixed with `roles
{wire, pin, body}`. Text a font does not decode (CJK fonts with a broken map; a "-" in KiCad's
own PDFs) shows as `�`, and `pdf_open` counts it. Keep that raw text and mark it; don't guess
the characters. Report findings as "read from the drawing" and suggest checking them against
the PDF, never as the design's netlist.

## Repeated work

`batch` runs a list of tool calls in one go: `{"steps": [{"tool": "move_footprints", "args":
{...}}, {"tool": "undo"}], "repeat": 20}`. It stops at the first error (`stop_on_error=false`
to go on). Each good step answers with its first line and its warnings, a failed one with up to
12 lines; `show="last"` gives the last step in full. A step cannot use an earlier step's
answer: when the next call depends on a result, make separate calls.

## Not available (say so instead of improvising)

Autorouting a whole board (an external router's result can be written: `add_tracks`), differential pairs, length tuning, pushing (shoving) existing tracks;
PCB or assembly price quotes; STEP export (3D models are VRML only). For those, the user works in
the editor or on the manufacturer's site.

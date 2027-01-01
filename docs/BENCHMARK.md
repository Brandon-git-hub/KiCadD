# One board, two tools, two agents

[繁體中文](BENCHMARK.zh-TW.md)

Two agents designed the same 4-layer board from the same one-page spec, each with KiCadD and with
[Konnect](https://github.com/mixelpixx/Konnect), another MCP server for KiCad: three runs each, twelve in all.
We make KiCadD, wrote the spec and did the judging. Read the limits below before you quote a number.

**The task:** [a Wi-Fi motion and audio node](benchmark/spec-wifi-motion-audio.md): ESP32-S3 module, USB-C,
buck converter, microSD, class-D amplifier, accelerometer, 70 × 50 mm. From an empty folder to
Gerbers, BOM and placement file, with nobody answering questions.

## Results

![KiCadD vs. Konnect, full benchmark: median and range of eight measures](images/benchmark-full.svg)

<details>
<summary>The numbers as a table</summary>

Median of three runs, with the lowest and highest in brackets.

| | Opus 5.6 + KiCadD | Opus 5.6 + Konnect | Gemini 4 Neon + KiCadD | Gemini 4 Neon + Konnect |
|---|---|---|---|---|
| ERC / DRC errors, unrouted | 0 | 0 | 0 | 0 |
| Runs with a spec item not met | 0 of 3 | 0 of 3 | 0 of 3 | 3 of 3 |
| Time, minutes | 10.0 (9.1–10.8) | 20.2 (17.8–21.2) | 8.9 (8.8–10.0) | 21.4 (19.6–23.2) |
| Output tokens, thousands | 68 (63–75) | 102 (96–107) | 52 (48–61) | 112 (105–115) |
| Failed tool calls | 1 (1–4) | 10 (9–11) | 4 (2–21) | 24 (19–35) |
| Track length, mm | 537 (434–619) | 722 (672–728) | 779 (753–883) | 936 (901–1025) |
| Vias | 120 (117–124) | 217 (198–276) | 110 (105–140) | 108 (98–112) |
| Parts in line with a neighbour | 54 % (46–56) | 59 % (54–67) | 58 % (35–77) | 79 % (77–85) |
| Supply pin to its nearest capacitor, mm | 1.0 (0.9–1.6) | 0.9 (0.6–1.0) | 1.7 (1.4–1.8) | 2.9 (2.5–4.6) |

</details>

- **Every board passed** the official KiCad's ERC and DRC with no error.
- **With Opus 5.6 the boards were about equal:** all six met the spec. KiCadD took about half the time.
- **With Gemini 4 Neon, the three Konnect boards missed the spec:** the 3.3 V path ran through 0.2 mm tracks where the
  spec asks for 0.5 mm (all three), and one had copper pours under the antenna on both inner layers.
- **Konnect's boards were tidier** with both agents, and with Opus 5.6 its capacitors sat slightly closer.
- **Not everything is in the chart or the table.** Two boards, one from each tool, left two microSD lines without pull-ups.
  All six Konnect runs used its autorouter (Freerouting); KiCadD has none, so its agents laid each connection.

## How it was run

- **Date:** 2027-01-01, on one Windows 11 virtual machine, one run at a time, each from an empty project.
- **KiCadD** v0.1.0-beta.30 on its own KiCad 10.99 base. **Konnect** 0.26.0-rc.2 on KiCad 11.0.0 RC1, with
  Freerouting 2.6.0. Each used the skill (instructions for the agent) that comes with it.
- **Claude** Opus 5.6, medium effort, in Claude Code 2.1.358, without web search. **Gemini** 4 Neon, medium effort, in
  Antigravity CLI 1.6.7, with web search. Compare the tools within one agent, not the agents with each other.
- **Checks:** ERC and DRC by the official KiCad 11.0.0 RC1 for all twelve boards, with no exclusions. The 13 items
  of the spec were judged by rules written before the first run. None of the twelve was left out or repeated.
- **Before this:** a trial with another spec and KiCadD beta.29. We improved KiCadD with what it showed, then wrote
  this spec for the comparison.

## Limits

- One spec, which we wrote, and three runs for each pair: a difference of a few percent means nothing.
- All the software was pre-release. The KiCadD release after this one fixes problems these runs found; the
  runs were not repeated with it.
- No board was made. Nothing was measured on hardware, and signals and heat were not simulated.
- The pictures were shuffled for judging, but the look of the 3D models gives the tool away.
- Both tools' boards lowered the minimum drill and annular ring for the module's thermal vias.
- DRC warnings are not in the table: the two tools set different silkscreen limits, so the counts do not compare.

KiCad is a trademark of its owners. KiCadD is not affiliated with KiCad, Konnect, Anthropic or Google.

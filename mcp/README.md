# Peekaboo MCP bridge (Claude Desktop integration)

Lets [Claude Desktop](https://claude.ai/download) read and annotate the live state of a running
Peekaboo instance — registers, chipset/CIA registers, memory, disassembly, labels/comments/remarks,
screenshots — and drive execution, so you can have a natural-language reverse-engineering
conversation about Amiga games/demos or your own native 68k code.

## How it works

Peekaboo runs a small JSON-over-HTTP API on `127.0.0.1` (it can't be a stdio MCP server itself —
it's a long-lived GUI holding the emulator session). `peekaboo_mcp_bridge.py` is a thin stdio↔HTTP
shim using the official `mcp` SDK: Claude Desktop launches the bridge, and the bridge forwards tool
calls to Peekaboo. The tool list is fetched from Peekaboo at startup, so the bridge is generic.

```
Claude Desktop  ──stdio(MCP)──►  peekaboo_mcp_bridge.py  ──HTTP──►  Peekaboo (127.0.0.1:7475)
```

Every tool call Claude makes is logged in Peekaboo's **MCP Activity** window (Windows ▸ Debugger ▸
MCP Activity), and `exec_console` commands are echoed into the AR console — so you can watch how
Claude uses the system.

## Setup

1. **Enable the server in Peekaboo:** Preferences ▸ *Claude / MCP Server* ▸ enable it. Note the
   port (default `7475`) and token, then **restart Peekaboo**. Click *Copy Claude Desktop config* to
   put a ready-made snippet on your clipboard.

2. **Install the bridge dependencies** (Python 3.10–3.13; the `mcp` SDK may lag the newest
   release, and some Homebrew Python 3.14 builds have a broken `pyexpat`). A virtualenv keeps the
   deps isolated and gives Claude Desktop a stable interpreter to point at:

   ```bash
   python3.13 -m venv mcp/.venv          # or python3.12
   mcp/.venv/bin/python -m pip install -r mcp/requirements.txt
   ```

3. **Add the bridge to Claude Desktop.** Edit `claude_desktop_config.json`
   (macOS: `~/Library/Application Support/Claude/claude_desktop_config.json`). Point `command` at
   the **venv interpreter** so the `mcp` package is found:

   ```json
   {
     "mcpServers": {
       "peekaboo": {
         "command": "/absolute/path/to/peekaboo/mcp/.venv/bin/python",
         "args": ["/absolute/path/to/peekaboo/mcp/peekaboo_mcp_bridge.py"],
         "env": {
           "PEEKABOO_MCP_URL": "http://127.0.0.1:7475",
           "PEEKABOO_MCP_TOKEN": "<token from Preferences>"
         }
       }
     }
   }
   ```

   (The *Copy Claude Desktop config* button fills in the bridge path, port and token — adjust
   `command` to the venv interpreter shown above if you used a virtualenv.)

4. **Restart Claude Desktop.** The `peekaboo` tools should appear. Make sure Peekaboo is running
   with a disk/program booted before asking Claude to inspect state.

### Without a running Peekaboo: launch and attach

The bridge has three session tools of its own, listed whether or not anything is connected:

- `launch` starts a `peekaboo-headless` of the bridge's own. It has no window, and uses a fresh
  profile in a temporary folder (or `profile`), a private token and a free port. The bridge then
  sends every call to it. Options: `document` (what `start` boots), `model`, `run`, `turbo` and
  `exe`. It finds the executable through `exe`, then `PEEKABOO_HEADLESS`, then next to the
  bridge's folder, then the newest of a source checkout's `build/*` presets, then `PATH`.
- `attach` points the bridge at a Peekaboo that is already running (`url` or `port`, plus
  `token`). It checks the token before switching.
- `detach` disconnects. A process that `launch` started is shut down by `detach`, by a later
  `attach`, or when the bridge exits.

Leave `PEEKABOO_MCP_URL` out of the config, and an agent can start and drive its own emulator
with no Peekaboo open. When the connection changes, the tool list changes with it, and the
bridge sends `notifications/tools/list_changed`.

## Tools (summary)

- **Read:** `get_status`, `get_registers`, `get_custom_registers`, `get_cia_registers`,
  `list_memory_regions`, `read_memory`, `disassemble` (includes existing annotations),
  `disassemble_copper` (`COP1`, `COP2`, an address, or the current frame's `Trace`, with raw
  instruction bytes, disassembly text and register names), `get_annotations`, `screenshot`
  (honours the display masks — see below), `get_display_masks`.
- **Annotate:** `set_label`, `set_comment`, `set_block`, `remove_annotation`.
- **Control:** `pause`, `resume`, `step`, `step_over`, `step_out` (to the caller; `rom:true`
  runs until the CPU leaves Kickstart instead), `step_copper` (run until the Copper
  completes its next instruction and hold it there), `step_frame` (step whole frames while
  paused), `run_until_frame` (free-run to a target frame, optional `turbo`, auto-pauses),
  `click_mouse` (left/right Amiga mouse click with configurable duration in emulated frames),
  `add_breakpoint` (replaces one already at the address; its `register` condition can name
  memory, `M$4003A.W`), `remove_breakpoint`, `list_breakpoints`, `clear_breakpoints`,
  `add_watchpoint` (`pc`: only accesses by that instruction), `remove_watchpoint`,
  `list_watchpoints`.
- **Catches:** `catch_alert` (stop at any Alert(), decoded), `catch_task` (stop when a task
  by name first runs, even one not created yet), `list_catches`, `decode_guru`.
- **Reverse execution** (68000/68010, core 1.117.0): `reverse_step` (back `count` instructions),
  `reverse_continue` (back to the newest earlier hit of an enabled PC breakpoint) and
  `last_writer` (who last wrote an address - CPU with PC and instruction, exception entry,
  blitter or disk DMA - optionally leaving the machine just before the write). Each restores
  a frame-history state and replays forward to the exact instruction, checked against the core's
  ring of recent PCs (`verified`). They replay from frame history, so turn it on first:
  `get_frame_history` `record:true` records for the session with no window open.
- **Fewer round trips:** `run_until` runs until any of its conditions holds and says which:
  `pc`, `pcOutside` (core 1.118.0), `line`, `frame`, `seconds`, or `stableFrames` (the picture
  stopped changing, for "wait for the boot"). Every run verb (`step`, `step_frame`,
  `run_until`, `resume`, `reverse_step` and the rest) takes `collect`: a list of inspection
  calls answered in the same reply, where it stopped. `resume`/`step_over` with `collect` wait
  for the stop. `move_mouse_to` steers the pointer to a picture pixel by watching sprite 0.
  `get_digest` fingerprints memory ranges, the picture or a rectangle of it, for cheap
  assertions. `subscribe_events` + `poll_events` (with `waitMs`, a long poll) report stops,
  runs, serial lines, disk changes, machine resets, every Nth frame, interrupts taken, custom
  register writes, CD32 drive commands (`cd`) and bus errors (`bus`).
- **KPrintF traps:** `add_kprintf_breakpoint`, `remove_kprintf_breakpoint`,
  `list_kprintf_breakpoints`, `clear_kprintf_breakpoints` — break when the program's serial debug
  output (KPrintF) matches a string or regex. Matching is line-based, so execution stops at the
  end of the matching line; `get_status` then reports `lastKprintfMatch`. Same store as the
  Breakpoints window's *KPrintF text* section and the console `BK`/`BKS`/`BKD`/`BKDA` commands.
- **Write:** `write_memory`, `write_custom_register`, `load_document`, `run_document`,
  `list_documents`. `swap_disks` drives the per-drive disk lists (next, previous, a list's
  disk, set, add, clear); `ui_drop_files` drops host files onto the window at a point, as a
  file manager would.
- **Profiling:** `set_cpu_trace` (arm the per-instruction trace buffer that feeds the profiler),
  `get_profile` (per-function / per-instruction / flat / flame / call-stack snapshot of the last
  traced frame — `view` selects which). Enable tracing and run a frame first; the named-function,
  flame and call-stack views also need debug symbols from a sibling `.elf`. `export_profile`
  writes a file another tool reads: line coverage as lcov, the traced frame's call stacks
  for speedscope or Chrome's trace viewer, or the CPU trace as text or JSON lines.
  `get_cpu_waits` (pass `enable:true` once, run a frame): every colour clock the CPU waited for
  the chip bus, charged to the channel holding it (bitplanes, blitter, BLTPRI blitter, Copper...),
  to the kind of access and to the most-stalled instructions; `lines`/`spans` add the per-line
  totals and runs. Cycle-exact CPU only.
  `get_memory_heatmap`: who touched chip RAM in the last frame, bucketed by address (`bucket`
  bytes, default 1 KB) - reads and writes per agent (CPU, Copper, blitter, bitplanes, sprites,
  disk, audio) plus the busiest buckets. From the DMA record, so chip bus only (the CPU's accesses
  only when it is cycle-exact); arms DMA slot recording if it is off. The Memory Map window's
  Heatmap toggle draws the same over memory, fading across frames.
  `get_chipset_report` (pass `enable:true` once, run the program): misused chipset registers -
  byte writes and reads, reads of write-only registers (on OCS/ECS the read also writes bus noise
  into them), writes to read-only ones, unused bits, registers the chipset lacks, mirror
  addresses, DMA pointers beyond chip RAM, word or invalid CIA accesses. One finding per kind,
  register, instruction, CPU or Copper and direction, counted, most frequent first, with the
  disassembly. The Chipset Checks window (Debug > Chipset) and `CHIPCHECK` show the same.
  `get_smc_report` (pass `enable:true`, then run the program - code is tracked from then on):
  writes onto code the CPU had already run, by the CPU (with the writing instruction), the
  blitter or disk DMA, counted in words with the address range; and CPU writes onto the word
  right after the writing instruction, which a 68000 has already prefetched and so runs
  unchanged. `inRom` marks Kickstart writers (LoadSeg, SetFunction). Same window, and `SMC`.
- **Display masking:** `get_display_masks`, `set_display_masks` (show/hide individual bitplanes
  BPL1-8, sprites SPR0-7 and playfields PF1/PF2 to isolate what each layer draws). Masking is
  cosmetic — the machine still executes and renders everything, only the final pixel composition
  is filtered — and it is applied inside the core's renderer, so `screenshot` captures the masked
  image: mask a layer, screenshot, and you see exactly what that layer contributes. Changing a
  mask re-renders the current frame, so this works while paused. Hiding a playfield also hides its
  planes (PF1 = BPL1/3/5, PF2 = BPL2/4/6); the composed result is reported as
  `effectiveBitplaneMask`. Same state as the debugger's Display window and the console
  `BPL`/`SPR`/`PF`/`DISPLAY` commands.
- **Blitter:** `get_blitter_log` (the current frame's blitter operations — mirrors the Blitter
  Operations window: per-blit timing, trigger, op, size, minterm, BLTCON0/1, DMA cost and the
  active A/B/C/D channel addresses+modulos, plus frame totals and bus usage). Needs the emulator
  running; captured fresh each frame (no CPU trace required). `get_blit_channels` (one blit's
  A/B/C reads and D writes, each word with its address, laid out as an ASCII bitmap with that
  channel's own modulo; the sources come from the DMA record, so it arms DMA slot recording and
  needs a cycle-exact blitter).
- **Disk I/O:** `get_disk_log` (every disk DMA transfer this session — mirrors the Disk I/O
  window: direction, the PC that armed it and whether the CPU or Copper wrote DSKLEN, DSKPT
  target, DSKLEN, drive/cyl/side, byte count, a SHA-1 of the transferred bytes, and the AmigaDOS
  sectors decoded out of the MFM payload with per-sector hashes and checksum status). This is the
  emulated program's *own* floppy traffic, as opposed to `read_disk_track`/`read_disk_sectors`
  which read the image directly. The summary fields (`writes`, `bytesWritten`, `anyWrites`) answer
  "did this program write anything back to the disk?" in a single call.
  `add_disk_breakpoint` / `remove_disk_breakpoint` trap a transfer as it starts, so a disk write
  halts on the instruction that caused it; `access`/`track`/`cyl`/`side`/`addrLo`/`addrHi` are
  evaluated when DSKLEN is written, while a `sector` filter needs the MFM headers and so halts at
  transfer completion instead (the log still reports the arming PC). Needs the emulator running
  and a core built from PuAE >= 1.19.0 (`scripts/build_puae`).
- **CD32 drive:** `get_cd_trace` (the Akiko commands, newest last: the bytes sent and the reply,
  with the emulated time of each stage - accepted, executed, replied and, for a data read, the
  first sector DMA'd - and the sectors or TOC entries it delivered; `clear` empties it). Needs
  PuAE >= 1.132.0. CDTV commands are not traced.
- **Memory, options, symbols:** `list_free_memory` (Exec's free chunks per MemHeader and the
  largest - what an AllocMem can actually get), `get_debug_resources` (what the running program
  registered with Bartman's debug_register_*), `get_debug_overlay` (what it drew with Bartman's
  debug_rect/debug_filled_rect/debug_text since its last debug_clear, in its own units and in
  framebuffer pixels - also painted over the emulator screen), `set_core_option` (one PuAE option for this session,
  or `persist:true` to save it), `attach_symbols` (an ELF's symbols and lines for a program a
  disk's own loader placed: sections at the addresses given, or found by their bytes).
- **Console:** `exec_console` remains available for free-form input. Every command family also has
  a discoverable, dedicated MCP tool (for example `inspect_memory_hex`, `set_cpu_register`,
  `manage_breakpoints`, `trainer_search`, `read_disk_track`, and `list_exec_tasks`). These tools
  route through the same `ArCommandInterpreter` instance as the UI, so console and MCP parsing,
  validation, side effects, and output cannot drift apart. Families with aliases expose a
  `variant` enum; `arguments` contains the normal console arguments without the command token.
  Interactive memory-edit and assembler tools additionally accept an `input` array of follow-up
  lines and return a transcript.

## Finding where two runs part: `peekaboo_diverge.py`

`peekaboo_diverge.py` boots two `peekaboo-headless` machines side by side - two builds of
Peekaboo or its core (`--exe-b`), two settings (`--option-b key=value`, any core option), two
models or two disks - and runs them in lockstep, `--stride` frames at a time, comparing digests of
RAM, the CPU registers and the picture. At the first stride that differs it goes back to the last
state that agreed and runs a frame at a time to the first frame that does not. `report.json` in
`--out` then lists the registers and custom-register shadows that differ, the RAM down to 256-byte
blocks and their first differing bytes, and both pictures as PNGs. Exit status 0 no divergence,
1 diverged, 2 failed.

```bash
python mcp/peekaboo_diverge.py --disk demo.adf --frames 3000 --option-b puae_cpu_compatibility=normal
```

## Quick test without Claude

```bash
TOKEN=<token>
curl -s -H "X-Peekaboo-Token: $TOKEN" http://127.0.0.1:7475/tools | jq '.[].name'
curl -s -X POST -H "X-Peekaboo-Token: $TOKEN" http://127.0.0.1:7475/tool \
     -d '{"name":"get_registers","args":{}}' | jq
```

## Security

The server binds to `127.0.0.1` only and requires the token on every request, so other local
processes can't drive your emulator without it. Don't expose the port beyond localhost.

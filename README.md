# Peekaboo

![Peekaboo](assets/logo/peekaboo_wide.svg)

**Peekaboo** is an Amiga disk tool, emulator and debugger in one desktop application. Open a disk
image and look inside it block by block, fix it, identify it, then boot it in the built-in
emulator and take the running machine apart: CPU, Copper, Blitter, sprites, audio, disk DMA and
memory, frame by frame. It is built with C++20, Dear ImGui and a fork of the WinUAE emulator,
and runs on Windows, macOS (Apple Silicon) and Linux (x86-64).

Peekaboo ships **no Kickstart ROMs, Workbench or AmigaOS disks**. Bring your own; the setup
wizard finds them for you (see [Emulator setup](#emulator-setup)).

**Download:** [Releases](https://github.com/AdamKeher/peekaboo/releases) ·
**Guides:** [peekaboo.demoscene.au/docs](https://peekaboo.demoscene.au/docs/) ·
**Website:** [peekaboo.demoscene.au](https://peekaboo.demoscene.au/)

> **New to Peekaboo? Read the [guides](https://peekaboo.demoscene.au/docs/).**
> They walk through it with screenshots, one guide for each way people use it, starting with
> [Getting started](https://peekaboo.demoscene.au/docs/getting-started.html).
> The app links them from its *Help* menu.

- [Guides](#guides)
- [Getting started](#getting-started)
- [Disks](#disks)
- [The emulator](#the-emulator)
- [Real floppy drives](#real-floppy-drives)
- [The debugger](#the-debugger)
- [Working with other tools](#working-with-other-tools)
- [Emulator setup](#emulator-setup)
- [Building](#building)
- [License](#license)

## Guides

The user guides live at **[peekaboo.demoscene.au/docs](https://peekaboo.demoscene.au/docs/)**.
This README is the reference; the guides are the walkthroughs. Pick the one that sounds like you:

| Guide | For |
| --- | --- |
| [Getting started](https://peekaboo.demoscene.au/docs/getting-started.html) | Download, first start, the setup wizard, and booting your first disk. |
| [Explorer](https://peekaboo.demoscene.au/docs/explorer.html) | Find, download and play anything in the 97,424-disk TOSEC catalogue. Send releases from Demozoo and Pouët. Rewind. |
| [Archivist](https://peekaboo.demoscene.au/docs/archivist.html) | Look inside disks block by block, check and repair them, spot boot-block viruses, and read real floppies. |
| [Tinkerer](https://peekaboo.demoscene.au/docs/tinkerer.html) | Build the Amiga you wanted: CPU, chipset, RAM, graphics cards, hard drives, networking and MIDI. |
| [Curious](https://peekaboo.demoscene.au/docs/curious.html) | See how the custom chips draw a frame: the copper, bitplanes, sprites and the blitter, live. |
| [Pirate](https://peekaboo.demoscene.au/docs/pirate.html) | Freeze the machine Action Replay style, search memory, and make trainers and cheats. |
| [Developer](https://peekaboo.demoscene.au/docs/developer.html) | Compile and run from VS Code, debug at source level, and profile your code against the beam. |
| [AI enthusiast](https://peekaboo.demoscene.au/docs/ai.html) | Connect Claude or another AI agent to Peekaboo's debugger, and take a program apart by talking to it. |

## Getting started

The [Getting started guide](https://peekaboo.demoscene.au/docs/getting-started.html) covers the same steps with screenshots.

1. Download the package from [Releases](https://github.com/AdamKeher/peekaboo/releases) -
   `Peekaboo-<version>-<commit>-public.zip` for Windows 10/11 (x64),
   `Peekaboo-<version>-macos-arm64.zip` for macOS 14 or later on Apple Silicon,
   `Peekaboo-<version>-linux-x86_64.tar.gz` for Linux (x86-64; Ubuntu 22.04, Debian 12,
   Fedora 36 or later) - and unpack it anywhere. Everything Peekaboo needs is in that folder,
   including the emulator core in `emulation\`.
2. Run `peekaboo.exe` on Windows, or `./peekaboo` from a terminal on macOS and Linux. Peekaboo is
   not code-signed, so the first start needs a click on Windows and one command on macOS - see
   [First start on Windows](#first-start-on-windows),
   [First start on macOS](#first-start-on-macos) and
   [First start on Linux](#first-start-on-linux).
3. Pick a screen profile (Lores or Hires layouts, for smaller and larger screens), then let the
   **setup wizard** find your Kickstart ROMs and Workbench media.
4. Drag an `.adf` (or `.dms`, `.ipf`, `.scp`, `.zip`, ...) onto the window, or use
   *File > Open Disk Image*. *Emulator > Run* boots it.

## Disks

### What opens

| Kind | Formats |
|---|---|
| Floppy images | ADF (including the extended UAE-1ADF format), DMS, IPF, SCP flux images, and any of them in a ZIP |
| Hard drives | HDF / HDZ hardfiles, and host directories mounted as Amiga drives (*File > Mount Host Directory*) |
| WHDLoad | LHA / LZH / LZX archives and slaves, booted straight from the archive |
| CD | CUE, CCD, MDS, NRG, CHD, ISO, and 7z / ZIP sets of them (CD32, CDTV) |
| New disks | Blank OFS / FFS disks (plain, International, Directory Cache, long names) from *File > New Disk* |

IPF needs the SPS/CAPS `capsimg` plugin in `emulation\`; without it an IPF image says so instead
of opening. Several disks can be open at once (*Disk > Disk Images*), and a **session** (`.peek`)
saves them together with the window layout.

### File browser
A file manager for OFS / FFS disks: browse directories, see sizes, dates and protection bits,
select with `Shift`/`Ctrl`+click, drag files between directories or out to the host, and rename,
delete, create folders, change protection bits (R/W/E/D) and export from the context menu or the
*Edit* menu. *Edit > Restore* brings back a deleted file; *Edit > Scrub* deletes one and zeroes
every block it used.

### Hex editor and block details
- Hex and ASCII side by side, with hex (`DE AD BE EF`) and text search, *Advanced Find*, and
  jumps to any block, the boot block or the root block, with Back / Forward history.
- Edit bytes in place, with modified bytes marked and undo.
- **Block Details** decodes the block under the cursor from JSON definitions (`definitions/`):
  boot block, root block, file header, data, bitmap and the rest - numbers, flags, Amiga dates
  and BCPL strings. Hovering a field highlights its bytes; fields that point at other blocks
  (`next_hash`, `parent`, `extension`, ...) are links.

### Maps and validation
- **Block Type Map**, **Disk Bitmap**, **Block Change Map** and **NDOS Map** show the whole disk
  at once: what each block is, what the bitmap says, what changed, and the non-DOS tracks.
- The **Disk Validator** checks the boot block (DOS signature, checksum, root pointer), the root
  block, the allocation bitmap (blocks in use but marked free, and allocated but empty), and walks
  every file and directory for broken chains, loops and bad hash tables.

### Identifying a disk
- **Boot blocks** are fingerprinted against a brainfile database: standard boot blocks, loaders,
  intros and known **boot block viruses**. The *Boot Block Viewer* runs a boot block's code in an
  emulator of its own and shows what it draws. The boot block library in `bootblocks/` comes from
  [AmigaBootBlockReader](https://github.com/jasonthesmith79/AmigaBootBlockReader) by
  jasonthesmith79, used with permission.
- **TOSEC**: disks are looked up by hash in the TOSEC catalogue, and the **TOSEC Browser**
  searches and filters the whole Amiga set.
- **ScreenScraper.fr**: the *Disk Identifier* fetches title, developer, publisher, genre, release
  date, synopsis, screenshots and box art, with links to Hall of Light, Lemon Amiga and
  ScreenScraper. Results are cached for offline use.
- **Copy protection**: IPF images are checked against the named track formats of
  [libdisk](https://github.com/keirf/disk-utilities).

### Viewing files
- **Text** in Amiga fonts (Topaz and friends), so startup-sequences and readmes look as intended.
- **Images**: IFF / ILBM, and the many other retro picture formats
  [RECOIL](https://recoil.sourceforge.net) reads.
- **Music**: tracker modules (MOD, S3M, XM, ...) through libopenmpt.
- **Executables**: the hunk structure of an Amiga program - code, data and BSS segments,
  relocations, symbols and debug information.

## The emulator

The emulator core is Peekaboo's fork of WinUAE 6.1, built with the application (its
`od-peekaboo/README.md` lists every change to WinUAE):

- **Machines**: Amiga 500 / 2000, 500+, 600, 1200, 4000, CDTV and CD32 presets, and saved custom
  configurations (*Emulator > Configurations*). Below the preset: CPU and FPU, MMU model, chipset
  revision, Chip / Slow / Fast / Zorro III RAM, and the Kickstart and extended ROM.
- **RTG**: a Picasso96 `uaegfx` graphics board (Zorro II or III) for high-resolution Workbench
  screens.
- **Expansions**: Toccata, Prelude, Prelude 1200 and UAESND sound cards; `bsdsocket.library`
  through the host's network; an A2065 Ethernet card on a built-in NAT (Windows); the serial port
  to a TCP socket or a host serial device, MIDI in and out (Windows), and the parallel port to a
  file.
- **Drives**: four floppy drives (each can be write-protected), hard drives from hardfiles or host
  folders, and a CD drive. *Copy File to Guest* drops a host file into the running machine.
- **Disk swapper**: drop a disk on a drive chip (*Disk > Floppy Drives*) or a `DFn` readout under
  the picture to insert it there, or floppy images on the picture for DF0. Several disks, or an
  `.m3u` playlist, become that drive's list, in file-name order: Ctrl+F12 inserts the next disk and
  Ctrl+Shift+F12 the previous one, also while the Amiga has the mouse. The console's `SWAP` and
  the `swap_disks` MCP tool drive the same lists.
- **Controls**: mouse, keyboard joystick, gamepads, and the CD32 controller (*Emulator >
  Controller*). F12 or the middle mouse button releases a captured mouse.
- **Time**: pause, step a frame or an instruction, turbo, and **Frame History** - a timeline of
  recent frames you can scrub back through and resume from.
- **Picture**: CRT display filters (scanlines, curvature, colour grading), screenshots to the
  clipboard or a file, animated GIFs, and video capture (AVI built in; other codecs through an
  FFmpeg you point it at).

## Real floppy drives

*Disk > Floppy Drives* attaches a real drive to an emulated one, through
[FloppyBridge](https://github.com/RobSmithDev/FloppyDriveBridge): **Greaseweazle**, **DrawBridge**
(Arduino Floppy Reader/Writer), **SuperCard Pro**, and **XCopy Standalone** (streaming and
buffered drivers). The emulated Amiga reads and writes the real disk, copy-protected disks
included. *Disk > Physical Disks* reads a disk to an image, writes an image to a disk, formats
one, and compares a disk with an image; the *Greaseweazle* submenu measures RPM and bandwidth.

## The debugger

The *Debug* menu opens the debugger's windows; each docks anywhere, and **workspaces** (*View >
Workspaces*, or hold Ctrl and tap W) save and restore whole arrangements. The setup wizard shows the
ones Peekaboo comes with and has you pick the one to start in.

![The Graphics workspace: Frame Scrubber across the top, the raster overlay on the picture, DMA Stats and the Display window](docs/screenshots/overview.webp)

| Group | Windows |
|---|---|
| CPU | CPU (every register the configured CPU has, FPU and MMU included), Disassembly, Call Stack, Breakpoints (PC, memory watchpoints, exceptions, beam position, boot block entry), Debugger Console |
| Memory | Memory, Memory Map, Annotations (labels and comments that stay with the program) |
| Chipset | Custom Registers (decoded bit by bit, with documentation), Register Operations (every custom register write), Copper, DMA Stats, CPU Waits, CIA, Chipset Checks |
| Graphics | Display (bitplane and sprite masks, palette), Bitplanes, Sprites, Blitter Operations (every blit, with what it read and wrote), Blitter Minterm, Bartman Bitmaps |
| Audio and disk | Audio (Paula, channel by channel), Disk I/O (every disk DMA transfer) |
| Time | Frame Scrubber (a frame's events against the beam), Profile (time per function and per source line), Trainer (memory locks and cheats, RetroArch `.cht` files) |

- **Debugger Console** (`Shift+F12`): an Action Replay-style command line - memory, registers,
  disassembly and assembly, breakpoints, trace, search, fill and more. `HELP` lists every command.
- **Source-level debugging**: a program's `.elf` beside it supplies symbols, source lines and call
  stacks (DWARF), so the disassembly, profiler and call stack speak C and assembler source. An
  assembler program built straight to a hunk executable needs no `.elf`: its own labels and `LINE`
  debug blocks (`vasm -linedebug`, vlink, SAS/C) give the same source lines and stepping.
- **Stepping**: by instruction, over a call, or out of one - *Step Out* finds the caller with
  no source lines, and `OUTROM` runs until the CPU leaves Kickstart. The Copper window steps
  one Copper instruction (`CSTEP`). On a 68000 or 68010 the CPU window also steps and runs
  *back* (`RSTEP`, `RRUN`), and `WRITER` finds the instruction that last wrote an address;
  these replay from Frame History, so turn that on first.
- **Conditions and catches**: a breakpoint can test memory as well as registers
  (`BS 40100 IF M$4003A.W == 5`), and a memory watch can fire only for accesses by one
  instruction (`MS .. PC addr`). `CATCHALERT` stops at any Alert() - a guru meditation - and
  decodes it (`GURU` decodes a code by hand); `CATCHTASK name` stops when that task first
  runs, even one not created yet.
- **Checks**: the *Chipset Checks* window (`CHIPCHECK`, `SMC`) lists chipset registers used
  wrongly - byte access, reads of write-only registers, unused bits, DMA pointers past chip
  RAM - and self-modifying code: writes onto code the CPU already ran, including the word a
  68000 has already prefetched.
- **Where the bus went**: each colour clock the CPU waited for the chip bus, charged to what
  held it (the *CPU Waits* window and raster overlay layer, `CPUWAIT`), and a chip RAM
  heatmap of who read and wrote where (*Heatmap* in the Memory Map).
- **Exports**: line coverage as an lcov tracefile (`COV LCOV`), a frame's call stacks for
  speedscope or Chrome's trace viewer (`PROFILE EXPORT`, or the export button in the Frame
  Scrubber), and the CPU trace as text or JSON lines (`TRACE SAVE`). MCP: `export_profile`.
- **Overlays on the picture**: the raster beam view, blit provenance (which blit drew each pixel),
  bitplane and sprite isolation, the performance graph, and what the program drew with
  Bartman's `debug_rect` / `debug_text`.

### Screenshots

**Frame Scrubber** - one frame laid against the beam, rasterline by rasterline: sprite, DMA and
idle lanes, the program's functions as a flame chart (from the CPU trace and the `.elf`), then
blitter activity and CPU instructions.

![Frame Scrubber showing a full frame as a flame chart](docs/screenshots/frame-scrubber.webp)

**Disassembly** - live disassembly with the C source interleaved from DWARF, branch arrows, and
PC breakpoints (the red dots); here the machine has stopped on one.

![Disassembly with source lines and breakpoints](docs/screenshots/disassembly.webp)

**Memory Map** - chip RAM drawn as raw bitplanes, in the spirit of Losso's
[Coppenheimer](https://heckmeck.de/amigastyle/coppenheimer/), so buffers, fonts and graphics show
up by eye. The sidebar lists the display's bitplane pointers.

![Memory Map drawing chip RAM as bitplanes](docs/screenshots/memory-map.webp)

**Memory** - the hex and ASCII inspector, region by region.

![Memory hex inspector](docs/screenshots/memory.webp)

**Copper** - the live copper list, decoded, with the selected MOVE's register broken into its
bits.

![Copper list with the BPLCON0 decoder](docs/screenshots/copper.webp)

**Blitter Operations** - every blit in the frame: when it ran, what started it, its channels,
modulos, minterm, BLTCON values, size and cycle cost.

![Blitter Operations listing a frame's blits](docs/screenshots/blitter-operations.webp)

**Custom Registers** - every chipset register with its current value, a bit-by-bit decoder and
the hardware reference documentation.

![Custom Registers with BPLCON0 decoded and documented](docs/screenshots/custom-registers.webp)

**Profile** - time per instruction for the traced frame, with the source line each one came from;
*Group by function* rolls it up per function.

![Profile sorted by total cycles](docs/screenshots/profile.webp)

### Copper raster overlay

The Debugger's *Raster (Beam View)* overlay insets the emulator picture inside the full 227x313
colour-clock beam and paints each colour clock with what the bus did in it - Copper instructions
coloured by destination register, optionally every DMA channel, plus blanking, per-line DDF/DIW
events, WAIT stalls and cycles where the Copper was refused the bus. Clicking a colour clock syncs
the Copper trace, Frame Scrubber and disassembly to it. With *Checkpoints* ticked (or *On
picture* in the Checkpoints window), each ENGINE9000 checkpoint is drawn across the beam on the
line the program wrote it, named, with how many scanlines its phase took and a shaded band where
that line moves from loop to loop.

The feature is adapted from the **ENGINE9000** debugger by alpine9000
(<https://github.com/alpine9000/engine9000-public>), GPL-2 - specifically its adjusted-window
layout and its classification of a Copper instruction by destination register. See
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the full attribution and the list of
upstream files.

## Working with other tools

### VS Code: compile and run

The companion extension in [`vscode-extension`](vscode-extension) adds **Peekaboo** beside the
AROS, Amiga 500, Amiga 1200 and Amiga 4000 entries in VS Code's Run and Debug list. It runs
Bartman's existing `compile` task and sends the resulting HUNK executable to an already-running
Peekaboo instance; Bartman's extension is not modified.

```powershell
cd vscode-extension
npx @vscode/vsce package --out peekaboo-run.vsix
code --install-extension .\peekaboo-run.vsix
```

After restarting VS Code, open a Bartman project and run **Peekaboo: Add Compile & Run Target**
from the Command Palette. Start Peekaboo, select **Peekaboo** in Run and Debug, and press F5.
Peekaboo reloads the new `.exe`, finds its `.elf` debug information beside it, and starts it in
the emulator. By default it boots a small host-directory `DH0:`, mounts the compiler output
directory read-only as `DH1:` and runs the program in place; if the host mount is rejected,
Automatic mode falls back to a bootable ADF. Choose under **Preferences > General >
Compile-and-run launch**:

* **Automatic** - fast host-directory launch with ADF fallback.
* **Host directory** - require the fast path and report an error if it fails.
* **Bootable ADF** - always use the compatibility runner.

Each F5 run starts a clean emulated machine. See the
[extension README](vscode-extension/README.md) for configuration and troubleshooting, and the
[Developer guide](https://peekaboo.demoscene.au/docs/developer.html) for a walkthrough.

### VS Code: source-level debugging (GDB)

*Preferences > GDB Server* lets `m68k-amiga-elf-gdb` attach to the running program (port 2346 by
default), so VS Code can set breakpoints in C source, step, and show variables and the call stack
while the program runs in Peekaboo.

### VS Code: debugging over DAP (no gdb)

*Preferences > DAP Server* (or `--dap-port N`) serves the Debug Adapter Protocol on port 2347, so
VS Code talks to Peekaboo's own debugger with no gdb in between. A `debugServer` entry sends a
configuration there instead of starting an adapter; with the Peekaboo extension installed:

```jsonc
{
    "type": "peekaboo",
    "request": "launch",
    "name": "Peekaboo (DAP)",
    "debugServer": 2347,
    "preLaunchTask": "compile",
    "program": "${workspaceFolder}/out/a.exe",
    "stopOnEntry": true
}
```

`launch` starts the program the way F5 does and stops at its first instruction when
`stopOnEntry` is set; `"request": "attach"` debugs whatever is already running. Breakpoints take
source lines (DWARF, hunk `LINE` or stabs), function names and instruction addresses, with
register or memory conditions (`d0 == $10`, `[$400].w >= 44`) and hit counts; the exception
filters break on CPU exception vectors. Step by statement or by instruction (the Disassembly
view), step back when frame history is recording, read and write memory, and type console
commands in the Debug Console after a `>` (`> d $c00000`). KPrintF and serial output appear
there too. Breakpoints set this way show in the Breakpoints window marked DAP.

### Claude and other AI assistants (MCP)

Peekaboo can serve its debugger as MCP tools: registers, memory, disassembly, chipset state,
breakpoints, screenshots, annotations and more. Enable it under *Preferences > Claude / MCP
Server*; [`mcp/README.md`](mcp/README.md) sets up Claude Desktop through the included bridge. Every
call shows in *Debug > MCP Activity*. The [AI enthusiast guide](https://peekaboo.demoscene.au/docs/ai.html) walks
through it.

### Browser extension

[`chrome-extension`](chrome-extension) adds a button to [demozoo](https://demozoo.org),
[pouet](https://www.pouet.net) and [Janeway](https://janeway.exotica.org.uk) release pages that
loads the release straight into a running Peekaboo (through its local HTTP API, port 7474). Load
it as an unpacked extension in Chrome or Edge.

### Command line

```text
peekaboo.exe [options] [disk image]
  --run                 run the disk in the emulator at once
  --model ID            pick a machine preset (A500, A1200, ...)
  --turbo, --mute, --silent
  --dh0-dir PATH, --dh1-dir PATH, --dh0-ro, --dh1-ro
  --profile DIR         keep prefs, workspaces and annotations in DIR (several instances)
  --http-port N, --mcp-port N, --mcp-token T, --gdb-port N, --dap-port N
  --minimized, --hidden
```

`peekaboo.exe --help` lists every option.

### Headless

`peekaboo-headless` is the emulator and the MCP tool server with no window, for an agent that
starts Peekaboo as a child process, drives it through the tools and stops it. It needs no display,
no OpenGL and no sound device, and builds without the GUI libraries (see *Building*). Every
download has it next to `peekaboo` (`peekaboo-headless.exe` on Windows).

```text
peekaboo-headless --mcp-token T [options] [disk image]
  --mcp-port N          MCP tool server port; 0, the default, takes a free one
  --mcp-token T         MCP token (required)
  --profile DIR         keep annotations and saved states in DIR
  --model ID            pick a machine preset (A500, A1200, ...)
  --turbo               run flat out
  --run                 start the machine at once
```

Once the server is up it prints one line to stdout, `peekaboo-headless: MCP listening on
127.0.0.1:<port>`; the log goes to stderr. The disk image is the document the `start` tool boots
from DF0, and `load_document` replaces it. `SIGINT`, `SIGTERM` and the `shutdown` tool end the
process with status 0. Execution control and the breakpoints - PC and conditional breakpoints,
watchpoints and their log, exception, beam, disk, Copper, KPrintF and DOS breakpoints - are the
application's own code, so they behave as they do there. Tools that belong to one of the
application's other windows - the profiler, the blitter / register / disk logs, frame history,
Peekaboo's own UI - answer that they are unavailable.

#### Batch runs: picture checks

Without `--mcp-token`, `--frames` (or `--seconds`) makes it a batch run for tests and CI: boot, run
that many frames at full speed, write or check the last picture, print one line of JSON to stdout
and exit - **0** done (and matched), **3** the picture did not match, **1** failed, **2** a bad
command line.

```text
peekaboo-headless --frames N | --seconds S [picture options] [--model ID] [disk image]
  --screenshot F        write the last frame as a PNG
  --expect F            compare it with F: a PNG, or raw RGB (vAmiga's 716x285 pictures)
  --raw-size WxH        the size of another raw file
  --offset XxY          the reference's top left is the capture's (X, Y) (vAmiga on an A500: -22x0)
  --search N|XxY        let it sit up to N pixels off that
  --region X,Y,W,H      compare only this rectangle of the reference
  --channel-tolerance N a colour channel this close counts as equal
  --tolerance P         percent of the compared pixels allowed to differ
  --coverage P          percent of the reference the capture must cover (default 90)
  --diff F              the reference with differing pixels red, uncovered blue
  --dump-frames DIR     every frame (or every --dump-every K) as DIR/frame_NNNNNN.png
  --black-palette       power on with every colour register black, as vAmiga does
```

`scripts/vamigats_sweep.py` runs [vAmigaTS](https://github.com/dirkwhoffmann/vAmigaTS), Dirk
Hoffmann's chipset test suite, through it against vAmiga's pictures, and with `--baseline` (an
earlier run's `--results`) fails on any test that passed before and does not now. Tests that
differ for a reason already looked at are reported as `known`, with the reason.
`mcp/peekaboo_diverge.py` runs two headless machines - two builds, two settings, two disks - in
lockstep and reports the first frame where they differ, and how.

## Emulator setup

The emulator core (`peekaboo_core.dll` on Windows, `peekaboo_core.dylib` on macOS,
`peekaboo_core.so` on Linux) lives in the `emulation` directory next to the application; the
release packages ship it, and the build makes it from source (see
[The emulator core](#the-emulator-core)).

**Kickstart ROMs and Workbench are not included** - they are copyrighted. Use your own: Amiga
Forever, AmigaOS 3.2, or ROMs and disks dumped from your own Amiga. On the first start the
**setup wizard** looks for them - Amiga Forever's `Shared` folder, FS-UAE's `Kickstarts`, WinUAE's
`Roms`, or any folder you choose - identifies every ROM by its contents (the file name does not
matter; Amiga Forever's encrypted ROMs are decoded with their `rom.key`) and copies them into
`emulation` under the names the machine presets expect:

| Machine | ROM |
|---|---|
| A500, A2000, CDTV | `kick34005.A500` (Kickstart 1.3), CDTV also `kick34005.CDTV` |
| A500+ | `kick37175.A500` (2.04) |
| A600 | `kick37350.A600` (2.05) |
| A1200 | `kick40068.A1200` (3.1) |
| A4000 | `kick40068.A4000` (3.1) |
| CD32 | `kick40060.CD32` and `kick40060.CD32.ext` |

Run it again from *Help > Setup Wizard*, or use *Emulator > Preferences > System Files*. Without
a Kickstart a machine boots the free AROS replacement built into the core, and says so.
`emulation/required_files.md` lists every file with its size and MD5.

### First start on Windows
Peekaboo is not code-signed, so on its first start Windows SmartScreen may say "Windows protected
your PC" and name an unknown publisher. Click **More info**, then **Run anyway**. Windows remembers
the choice for that copy. If you prefer, right-click the downloaded zip, choose *Properties*, tick
**Unblock** and click OK before unzipping; the files inside are then not marked as downloaded.

### First start on macOS
Peekaboo is not signed or notarised by Apple, so macOS refuses to run a downloaded copy - the
program, or the emulator core with a "Library load disallowed" error - until the download mark is
taken off. Do it once, for the whole folder, then start Peekaboo from Terminal:

```bash
cd Peekaboo-<version>-macos-arm64
xattr -dr com.apple.quarantine .
./peekaboo
```

### First start on Linux
The Linux package runs on x86-64 with glibc 2.35 or newer - Ubuntu 22.04, Debian 12, Fedora 36
and anything later, or built on them - with OpenGL 3.3 and an X11 or Wayland desktop. Unpack it
and start it from a terminal:

```bash
tar -xzf Peekaboo-<version>-linux-x86_64.tar.gz
cd Peekaboo-<version>-linux-x86_64
./peekaboo
```

The file dialogs go through the desktop's file chooser portal (`xdg-desktop-portal`), which GNOME,
KDE and most desktops have. They need the session's D-Bus, which every desktop session has.
Started outside one (over SSH, say), Peekaboo runs, but its file dialogs report an error;
`dbus-run-session ./peekaboo` gives them a bus. `peekaboo-headless` (see [Headless](#headless)) is in the same
folder and needs neither a display nor D-Bus.

## Building

### Prerequisites (Windows)

* **Git**, **CMake** 3.25 or newer, and **Ninja**, on your `PATH`.
* **MinGW-w64 GCC** with C++20 support (Peekaboo is built with GCC on Windows), on your `PATH`.
* **vcpkg**, cloned into the repository as `vcpkg\` - the build presets look for it there:

  ```powershell
  git clone https://github.com/microsoft/vcpkg.git
  .\vcpkg\bootstrap-vcpkg.bat -disableMetrics
  ```

### Build

```powershell
# Configure: vcpkg installs the dependencies from vcpkg.json on the first run
cmake --preset default

# Build the application and the tests
cmake --build build/default

# Run the tests
ctest --test-dir build/default --output-on-failure

# Run
.\build\default\peekaboo.exe
```

The presets are `default`, `debug` and `release`. The first configure builds every dependency
and can take a while; if a dependency's build runs out of memory, limit vcpkg's parallel jobs
with `$env:VCPKG_MAX_CONCURRENCY = 4` and configure again.

### Prerequisites and build (macOS)

* The **Xcode Command Line Tools** (`xcode-select --install`) - Apple Clang, `make`, `perl`, and
  the `/usr/bin/python3` glad's OpenGL loader generator runs with.
* **CMake** 3.25 or newer and **Ninja** on your `PATH` (`brew install cmake ninja`).
* **vcpkg**, cloned into the repository as `vcpkg/`, as on Windows:

  ```bash
  git clone https://github.com/microsoft/vcpkg.git
  ./vcpkg/bootstrap-vcpkg.sh -disableMetrics
  ```

```bash
cmake --preset default
cmake --build build/default
ctest --test-dir build/default --output-on-failure
./build/default/peekaboo
```

The same presets apply. Built and tested on Apple Silicon (arm64). Homebrew's Python builds
have repeatedly shipped with an XML parser that cannot load, which stops glad's generator with
"No module named expat"; the glad overlay port in `vcpkg-overlay-ports/` tries each `python3` it
finds and uses the first whose parser works, so no particular Python needs installing.

### Prerequisites and build (Linux)

* A C++20 compiler (GCC 12 or newer), **CMake** 3.25 or newer, **Ninja**, `pkg-config`, `git`,
  `curl`, `zip` and `unzip`.
* The development packages for the window, OpenGL and the file dialogs. On Ubuntu and Debian:

  ```bash
  sudo apt install xorg-dev libgl-dev libglu1-mesa-dev libxkbcommon-dev libwayland-dev \
      wayland-protocols libgtk-3-dev libdbus-1-dev
  ```

* **vcpkg**, cloned into the repository as `vcpkg/`, as on macOS.

```bash
cmake --preset default
cmake --build build/default
ctest --test-dir build/default --output-on-failure
./build/default/peekaboo
```

The release packages are built by `.github/workflows/linux-release.yml` in an Ubuntu 22.04
container, the oldest Linux they support, through `scripts/build_linux_release.sh`. That script's
stages (`deps`, `build`, `collect`, `runtime-deps`, `smoke`) repeat any step of it in an
`ubuntu:22.04` container.

### Headless build

The `headless` preset builds without the GUI: no GLFW, OpenGL, Dear ImGui or native file dialogs,
so it works on a machine with no display and no GL headers, Linux included. vcpkg is not asked for
those libraries (`ADM_BUILD_GUI=OFF` leaves out the manifest's default features).

```bash
cmake --preset headless
cmake --build build/headless
./build/headless/peekaboo-headless --mcp-token T
```

It builds `peekaboo-headless` and the emulator harnesses (`peekaboo_smoke`,
`emulator_validation_tests`, `headless_mcp_test`); the application and the unit tests, which link
Dear ImGui, are left out. `peekaboo-headless` is built by the other presets too.
`ctest --test-dir build/headless -L headless` starts it as an agent would and drives a machine
through the tools.

### The emulator core

The core is built with the application. CMake fetches Peekaboo's WinUAE fork
(<https://github.com/AdamKeher/peekaboo-winuae>) at the one commit `PEEKABOO_WINUAE_PIN` in
`CMakeLists.txt` names, builds it in a tree of its own (Release, whatever the application's
build type) and copies it into the build's `emulation` folder as `peekaboo_core.dll`
(`peekaboo_core.dylib` on macOS, `peekaboo_core.so` on Linux). A clone of the fork at
`external/winuae` is built instead when it is there, and CMake warns when its commit isn't the
pin. `PEEKABOO_WINUAE_GIT_REPOSITORY` (an environment variable, or the cache entry) fetches it
from another URL or a local clone instead.

## Code style

The codebase is formatted with **clang-format** using the project [`.clang-format`](.clang-format)
(LLVM base: 4-space indents, 100-column limit, left-aligned pointers, braces on their own line for
classes/structs/functions). Vendored third-party code under `src/vendor/` is excluded.

```bash
clang-format -i path/to/file.cpp path/to/file.h
```

A tracked pre-commit hook at [`scripts/git-hooks/pre-commit`](scripts/git-hooks/pre-commit)
rejects a commit if any staged C/C++ file is not clang-format clean. It is check-only - it never
edits your files. Activate it once per clone:

```bash
git config core.hooksPath scripts/git-hooks
```

If a commit is rejected, run `clang-format -i` on the files it lists, `git add` them again and
commit. If `clang-format` is not on your `PATH`, the hook skips the check rather than blocking.

## License

This project is licensed under the **GNU General Public License, version 2** - see
[COPYING](COPYING).

GPL-2 is required rather than merely chosen: the emulation core is a fork of
[WinUAE](https://github.com/tonioni/WinUAE), which is GPL-2, and the
blitter provenance visualisation is derived from
[ENGINE9000](https://github.com/alpine9000/engine9000-public), also GPL-2.

Everything else Peekaboo is built on, and its licence, is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Acknowledgements

- **[WinUAE](https://github.com/tonioni/WinUAE)** by Toni Wilen - the emulation, in
  [Peekaboo's fork](https://github.com/AdamKeher/peekaboo-winuae).
- **[libretro-uae](https://github.com/libretro/libretro-uae)** - the emulation core before 2.0,
  from which the input mapping, the picture placement and the WHDLoad install were ported.
- **[ENGINE9000](https://github.com/alpine9000/engine9000-public)** by alpine9000 - the blitter
  destination provenance technique used by the *Blit Provenance* overlay, and the raster beam
  view. Rather than reconstructing a blit destination from `bltdpt`/`bltdmod` geometry, it stamps
  a flat provenance map over chip RAM at blitter write time and tags pixels at display-fetch time,
  riding on the emulator's own bitplane DMA path. See
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the upstream files.
- **[FloppyBridge](https://github.com/RobSmithDev/FloppyDriveBridge)** by RobSmithDev - real
  floppy drives.
- **[AmigaBootBlockReader](https://github.com/jasonthesmith79/AmigaBootBlockReader)** by
  jasonthesmith79 - the boot block library, used with permission.
- **[vscode-amiga-debug](https://github.com/BartmanAbyss/vscode-amiga-debug)** by BartmanAbyss -
  the debug resource and profiler conventions Peekaboo follows.
- **[ADFlib](https://github.com/adflib/ADFlib)** - Amiga Disk File access.
- **[TOSEC](https://www.tosecdev.org)** - the disk catalogue.

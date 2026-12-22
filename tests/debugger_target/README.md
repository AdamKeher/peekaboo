# The debugger target

A small bare-metal Amiga program whose every cycle is known from its source, and a runner that
asks Peekaboo's debugger what the program did and checks each answer against that source.

    python tests/debugger_target/run_checks.py            # build/default/peekaboo.exe
    ctest --test-dir build/default -R debugger_target     # the same, as test debugger_target

215 checks in 22 groups, about 20 seconds (25 in the app). The runner starts its own hidden `peekaboo` with a scratch profile, its own
MCP/HTTP/GDB/DAP ports and `--silent`, boots `fixtures/dbgtarget.adf` on the A500 preset, runs
the checks over MCP and the console, and closes that one process. It never touches another
Peekaboo.

## Files

| File | What it is |
|---|---|
| `src/target.s` | The program. 68000, no OS: takes the machine at $20000, runs one fixed frame forever. Stage 2's parts (a sprite, audio, the CIA, an address error, an interrupt, disk reads) run only while the runner asks for them in `StageRequest`. |
| `src/boot.s` | The bootblock: AllocAbs, reads the image to $20000 with trackdisk, jumps to it. |
| `build.py` | vasm + vlink: `fixtures/dbgtarget.{adf,bin,elf}`. Needs `vasmm68k_mot` and `vlink` (or `VASM`/`VLINK`). |
| `dbgtarget.py` | The ELF reader (labels and `K_` equates) and the Peekaboo launcher/MCP client. |
| `run_checks.py` | The checks, by group. |
| `fixtures/` | The built program, checked in so the test needs no assembler. |

Rebuild the fixtures after changing either source: `python tests/debugger_target/build.py`.
Labels a check needs must stay in `target.s`; a function is a label with a `<Name>_End` label
after it (`build.py` types those as ELF functions).

## Where the expected values come from

Never from a run. Each check names its basis:

- `68000`: instruction times and bus accesses from the 68000 manual (a NOP is 4 cycles, 2 colour clocks).
- `HRM`: fixed chipset rules. A PAL frame is 313 lines of 227 colour clocks, a Copper MOVE takes 4, and a blit takes a slot per channel word.
- `source`: what `target.s` does. Its labels and `K_` constants are read from `fixtures/dbgtarget.elf`.
- `8520`: the CIA's timers. An E clock is 10 CPU cycles, 5 colour clocks.
- `Paula`: Paula's disk DMA as WinUAE models it, where it differs from the HRM: a read can store one word less than DSKLEN asks for.
- `cross`: two debugger surfaces must agree. For example, the blitter log's start against the register log's BLTSIZE write.

## Options

    --group NAME     run only some groups (boot memory custom dma clock copper blitter
                     checkpoints profiler disasm console breakpoints watchpoints history
                     savestate; stage 2: sprite bitplanes paula exception irq_timing disk
                     cia); repeatable
    --exe PATH       another peekaboo.exe (e.g. build/release)
    --attach P:T     use a running Peekaboo (port:token) that already booted the target
    --json FILE      every check with expected, actual and basis
    --strict         count the known findings as failures
    -v               print passing checks too

Exit status: 0 passed (known findings allowed), 1 a check failed, 3 no Peekaboo to run
(ctest: skipped).

## Known findings

Checks that fail today for a written-down reason are listed in `KNOWN` in `run_checks.py` and
report `XFAIL` without failing the run. When one is fixed its check reports `XPASS`: delete the
entry.

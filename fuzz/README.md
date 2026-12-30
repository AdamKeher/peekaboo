# Fuzzing the file readers

Peekaboo opens files from anywhere: TOSEC downloads, disks dropped on the window, sessions and
state files from other people, programs and their debug info. Every reader it has of its own
has a fuzz target here, written once (`targets/<name>.cpp`, `PEEKABOO_FUZZ_TARGET(name)`) and
built two ways:

- **Replay, every platform.** The normal build makes `fuzz_replay`, and ctest runs each target
  over its corpus (`fuzz_replay_<name>`, label `fuzz`): `fuzz/corpus/<name>/` plus the fixture
  files `targets.cmake` names. That corpus holds the seeds and every input fuzzing found a bug
  with, so a fixed crash stays fixed on Windows and macOS too, with no fuzzing engine.
  `ctest --test-dir build/default -L fuzz`.
- **libFuzzer, Linux + clang.** `cmake --preset fuzz` builds only the readers and one
  `fuzz_<name>` per target, with ASan, UBSan (fatal, on our code) and coverage on everything,
  adflib and xdms included. No vcpkg: fmt and nlohmann_json are fetched, zlib and libzip come
  from the system. clang 15 or newer.

## Targets

| Target | Reader(s) | Input |
| --- | --- | --- |
| `adf_volume` | `AdfHandler` (adflib): mount, tree, file contents, deleted files, bitmap, block analysis | sparse ADF (`AdfImage.h`) |
| `adf_edit` | `AdfHandler` edits on a damaged volume: mkdir, import, rename, move, protect, delete, restore, scrub | sparse ADF |
| `hardfile` | `HardfileInspector` (RDB) and `AdfHandler` partitions | u32 claimed size + image |
| `dms` | `DmsParser`, `DmsConverter` (xdms) | DMS; the target recomputes its CRCs |
| `fdi` | `FdiConverter` | FDI 1.x / 2.x |
| `scp` | `ScpConverter` (PLL, decode) | SCP |
| `ext_adf` | `ExtAdfConverter` | UAE-1ADF |
| `mfm_track` | `AmigaMfmDecoder`, plus an encode/decode round trip | raw MFM |
| `gzip` | `GzipUtils` (.adz, .adf.gz) | gzip |
| `hunk` | `HunkParser` | hunk file |
| `hunk_debug` | `ReadHunkDebugInfo` (HUNK_SYMBOL, LINE, stabs), `BuildHunkDebugReaders` | hunk file |
| `elf_lines` | `DebugLines` (.debug_line) | ELF |
| `elf_frame` | `DebugFrame` (.debug_frame) and `StackUnwinder` | ELF |
| `elf_symbols` | `DebugSymbols`, `ReadElfSectionBytes` | ELF |
| `elf_inline` | `DebugInline` | ELF |
| `elf_vars` | `DebugVariables`: locals, globals, `Evaluate` | ELF |
| `elf_hunk_map` | `ElfHunkMap`: build, relocate, translate | u32 ELF size + ELF + hunk exe |
| `uss` | `ParseUssState`, `RewriteUssRomPaths` | WinUAE state |
| `uae_savestate` | `ExtractRamRegions` | the core's state (PKWS), or a WinUAE stream |
| `frame_history` | `FrameHistory::Deserialize`, frame rebuilds | framehistory.bin |
| `peek_session` | `SessionSerializer::Read` | entries `[name\0][u32 len][bytes]`, zipped by the target |
| `scenario` | `ScenarioFile::Deserialize` | .pkscn |
| `m3u` | `DiskSwapper::ParseM3u` | text |
| `rip_reports` | xfd-native / prowiz report parsers | 1 selector byte + JSON |

Not fuzzed here: IPF (capsimg, a plugin loaded at run time, decodes it), `.7z` (an external
7-Zip does the extracting), the libretro core's own loaders, and images read by RECOIL / stb /
libopenmpt (third-party, reached only through their own entry points).

## Running libFuzzer

On Ubuntu 22.04 (the `pk-jammy-build` WSL distro is one), whose default clang 14 is too old -
the preset's plain `clang` does where it is 15 or newer:

```bash
apt-get install -y clang-15 lld-15 cmake ninja-build pkg-config zlib1g-dev libzip-dev git
cmake --preset fuzz -DCMAKE_C_COMPILER=clang-15 -DCMAKE_CXX_COMPILER=clang++-15
cmake --build build/fuzz
scripts/fuzz.sh 300                    # every target, 5 minutes each, 4 at a time
scripts/fuzz.sh 600 adf_volume dms     # some targets
FUZZ_KEEP_GOING=1 scripts/fuzz.sh 600  # fuzz on past findings
```

Each target's working corpus is `build/fuzz/work/<name>`; findings (crash, leak, timeout,
OOM) land in `build/fuzz/findings/<name>/` with the run's log beside them. Reproduce one with
`setarch -R build/fuzz/fuzz_<name> <file>` (`setarch -R`: clang 15's ASan can die at start-up,
a bare SIGSEGV, under a Linux 6.5+ kernel's address randomisation). When it is fixed, copy the input into
`fuzz/corpus/<name>/regress-<what>` so the replay test keeps it fixed.

`fuzz/known/<name>/` holds inputs that still crash code that is not ours, for whoever patches
it; the replay tests do not read them. Each reproduces with the libFuzzer binary:

- `dms/xdms-heavy-*` - xdms's Heavy 1/2 decoder (`u_heavy.c`) is not safe on a malformed
  stream: `read_tree_c` / `read_tree_p` write past `c_len` / `pt_len` when a tree's count is
  too large, `DROPBITS` indexes past `mask_bits` when a code is shorter than the bits already
  taken (`decode_c` / `decode_p`), and `decode_c` reads past the end of the packed data. A
  track reaches it only with valid CRCs (the dms target recomputes them), so a damaged archive
  does not - a crafted one does. Checking the tree headers first would close two of these, not
  the over-read; fixing it means patching xdms.

## Seeds

`fuzz/corpus/<name>/seed-*` are generated, never hand-edited (`v1-*` beside them are seeds the
version 1 frame-history and scenario writers made, kept so the replay tests go on reading the
old layout):

- `python fuzz/tools/make_seeds.py` - the byte layouts (RDB, DMS, hunk/LINE/stabs, a minimal
  ELF, .uss, libretro states, .peek entries, .m3u, the rip reports).
- `cmake --build build/default --target fuzz_make_seeds` then
  `build/default/fuzz_make_seeds fuzz/corpus tests/amiga_validation/fixtures/peekaboo_validation.adf`
  - the ones only Peekaboo's own writers make (ADF volumes, MFM tracks, FDI, SCP, extended
  ADF, gzip, frame history, a scenario).

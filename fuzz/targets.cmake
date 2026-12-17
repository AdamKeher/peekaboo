# The fuzz targets: one source each in fuzz/targets/, one corpus directory each in fuzz/corpus/.
# Read by the main build (the fuzz_replay ctests) and by fuzz/CMakeLists.txt (libFuzzer).
set(PEEKABOO_FUZZ_TARGETS
    adf_volume
    adf_edit
    hardfile
    dms
    fdi
    scp
    ext_adf
    mfm_track
    gzip
    hunk
    hunk_debug
    elf_lines
    elf_frame
    elf_symbols
    elf_inline
    elf_vars
    elf_hunk_map
    uss
    uae_savestate
    frame_history
    peek_session
    scenario
    m3u
    rip_reports
)

set(PEEKABOO_FUZZ_TARGET_SOURCES "")
foreach(_fuzz_target IN LISTS PEEKABOO_FUZZ_TARGETS)
    list(APPEND PEEKABOO_FUZZ_TARGET_SOURCES
         "${CMAKE_SOURCE_DIR}/fuzz/targets/${_fuzz_target}.cpp")
endforeach()

# Inputs besides the corpus directory: files the repository already has for its own tests, so
# they are not copied into fuzz/corpus. Paths from the source root; a missing one is skipped.
set(_fuzz_elves
    tests/amiga_validation/fixtures/peekaboo_validation.elf
    tests/native/debugger_test.elf
    tests/images/a.elf)
foreach(_fuzz_target elf_lines elf_frame elf_symbols elf_inline elf_vars)
    set(PEEKABOO_FUZZ_EXTRA_${_fuzz_target} ${_fuzz_elves})
endforeach()
set(PEEKABOO_FUZZ_EXTRA_hunk
    tests/amiga_validation/fixtures/peekaboo_validation.exe)
set(PEEKABOO_FUZZ_EXTRA_hunk_debug
    tests/amiga_validation/fixtures/peekaboo_validation.exe)
set(PEEKABOO_FUZZ_EXTRA_scenario
    tests/smoke/fixtures/boot-a500-pal.pkscn)

#!/usr/bin/env bash
# Runs the libFuzzer fuzz targets built by the `fuzz` preset (fuzz/README.md).
#
#   scripts/fuzz.sh [seconds-per-target] [target...]
#
# With no targets, runs every one. Each target gets its own working corpus under
# build/fuzz/work/<target> (seeded from fuzz/corpus/<target> and the fixtures targets.cmake
# names, never written back into the repository) and keeps what it finds - crashes, leaks,
# timeouts, out-of-memory inputs - under build/fuzz/findings/<target>/. Triage a finding with
# `build/fuzz/fuzz_<target> <file>`; once fixed, copy the input into fuzz/corpus/<target>/ so
# the fuzz_replay ctest keeps it fixed.
#
# Environment: FUZZ_JOBS (targets run at once, default 4), FUZZ_BUILD (default build/fuzz),
# FUZZ_RSS_MB (default 2048), FUZZ_TIMEOUT (seconds an input may take, default 10),
# FUZZ_KEEP_GOING (1: carry on past findings).
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${FUZZ_BUILD:-$ROOT/build/fuzz}"
SECS="${1:-60}"
shift || true
JOBS="${FUZZ_JOBS:-4}"
RSS="${FUZZ_RSS_MB:-2048}"
TIMEOUT="${FUZZ_TIMEOUT:-10}"

if [[ ! -d "$BUILD/fuzz_inputs" ]]; then
    echo "fuzz.sh: no $BUILD/fuzz_inputs - configure and build the fuzz preset first:" >&2
    echo "  cmake --preset fuzz && cmake --build build/fuzz" >&2
    exit 2
fi

targets=("$@")
if [[ ${#targets[@]} -eq 0 ]]; then
    for f in "$BUILD"/fuzz_inputs/*.txt; do
        targets+=("$(basename "$f" .txt)")
    done
fi

run_one() {
    local t="$1"
    local exe="$BUILD/fuzz_$t"
    if [[ ! -x "$exe" ]]; then
        echo "fuzz.sh: $exe not built" >&2
        return 1
    fi
    local work="$BUILD/work/$t" seeds="$BUILD/seeds/$t" findings="$BUILD/findings/$t"
    mkdir -p "$work" "$seeds" "$findings"
    # libFuzzer runs single files instead of fuzzing when handed one, so fixture files go into
    # a seed directory of their own.
    local dirs=()
    while IFS= read -r input; do
        [[ -z "$input" ]] && continue
        if [[ -d "$input" ]]; then
            dirs+=("$input")
        elif [[ -f "$input" ]]; then
            cp -f "$input" "$seeds/"
        fi
    done < "$BUILD/fuzz_inputs/$t.txt"
    dirs+=("$seeds")

    # FUZZ_KEEP_GOING=1 fuzzes on past a finding (libFuzzer's fork mode) instead of stopping.
    local more=()
    if [[ "${FUZZ_KEEP_GOING:-0}" == 1 ]]; then
        more=(-fork=1 -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1)
    fi
    # ASan before clang 18 can crash at start-up (a bare SIGSEGV, no report) under the wider
    # mmap randomisation of Linux 6.5+ (vm.mmap_rnd_bits 32): run with randomisation off.
    local norand=()
    if command -v setarch > /dev/null; then
        norand=(setarch "$(uname -m)" -R)
    fi
    "${norand[@]}" "$exe" "$work" "${dirs[@]}" "${more[@]}" \
        -max_total_time="$SECS" -timeout="$TIMEOUT" -rss_limit_mb="$RSS" \
        -artifact_prefix="$findings/" -close_fd_mask=3 -print_final_stats=1 \
        > "$BUILD/findings/$t.log" 2>&1
    local status=$?
    local found
    found=$(find "$findings" -type f | wc -l)
    local execs
    execs=$(grep -m1 'stat::number_of_executed_units' "$BUILD/findings/$t.log" | awk '{print $2}')
    printf '%-14s exit %3d  %8s execs  %d findings\n' "$t" "$status" "${execs:-?}" "$found"
}

export -f run_one
FUZZ_KEEP_GOING="${FUZZ_KEEP_GOING:-0}"
export BUILD SECS RSS TIMEOUT FUZZ_KEEP_GOING
printf '%s\n' "${targets[@]}" | xargs -P "$JOBS" -I{} bash -c 'run_one "$@"' _ {}

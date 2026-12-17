#!/usr/bin/env bash
# Fetches the 68000 conformance corpus (SingleStepTests/680x0, ~200 MB) into external/680x0 at
# the pinned commit, for peekaboo_cpu_conformance and the cpu_conformance ctest. The corpus is
# not in this repository: it carries no licence.
set -euo pipefail
PIN=e0d5ece9670205cc84a0101081837deb446f86a3
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="$ROOT/external/680x0"
if [ ! -d "$DEST/.git" ]; then
    git init -q "$DEST"
    git -C "$DEST" remote add origin https://github.com/SingleStepTests/680x0.git
fi
git -C "$DEST" fetch -q --depth 1 origin "$PIN"
git -C "$DEST" -c advice.detachedHead=false checkout -q FETCH_HEAD
echo "68000 corpus at $DEST/68000/v1 ($(ls "$DEST/68000/v1" | grep -c '\.json\.gz$') files, $PIN)"

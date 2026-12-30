#!/usr/bin/env python3
"""Runs the vAmigaTS regression suite against peekaboo-headless and scores each picture.

vAmigaTS (github.com/dirkwhoffmann/vAmigaTS) is Dirk Hoffmann's set of chipset test programs.
Each test is a bootable ADF, a RetroShell script that says how to run it, and the picture vAmiga
makes of it as 716x285 raw RGB (`<name>_ocs.raw`). This boots each ADF on Peekaboo's A500
(Kickstart 1.3, OCS, 512K chip + 512K slow - vAmiga's A500_OCS_1MB), runs it as long as the
script waits, and compares the last frame with vAmiga's picture through peekaboo-headless's batch
mode (`--expect`).

vAmiga's picture is not a hardware photo, and its palette is not the core's, so a pass means
"draws what vAmiga draws, within a colour tolerance". A results file from one run is the baseline
for the next: a test that passed there and fails now is a regression, and the exit status says so.
Agnus/Copper is the triaged set (0 failures expected). The whole suite (558 tests, no --filter)
has failures in its other areas on both cores, so judge it against a baseline, not against zero

Two things make the comparison fair. Each run powers on with a black palette
(`--black-palette`), as vAmiga does: WinUAE fills the colour registers with random values at a
hard reset, and some tests show a colour they never set (steal3, copcpu1). And the tests in
KNOWN differ for a reason already looked at - vAmiga's picture disagrees with the photo of a
real Amiga, or the Copper's timing differs from vAmiga's by a few CCK where the photos can't
settle it (the same on WinUAE 6.1's rewritten Copper as on PuAE's 5.3.1). They are reported as
`known` with the reason, not as failures; one that starts to pass is reported too.

    scripts/vamigats_sweep.py --root D:/src/vAmigaTS --filter Agnus/Copper \\
        --results copper.json [--baseline copper-before.json] [--diffs out/diffs]

Exit status: 0 no regressions against the baseline (or no baseline), 1 regressions, 2 usage.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

# vAmiga's default screenshot cutout, in its texture's coordinates (a test's own cutout is given
# in the same ones), and where its top left falls in an A500 capture from peekaboo-headless
# (720 x 287): 22 pixels left of it, same line.
VAMIGA_CUTOUT = (196, 26, 912, 311)
BASE_OFFSET = (-22, 0)
PAL_FPS = 50

# Tests that fail for a reason already investigated, checked
# against the photos of a real Amiga that vAmigaTS keeps next to each test.
KNOWN: dict[str, str] = {
    "Agnus/Copper/oldJump/jump4": (
        "vAmiga's picture is wrong: the colour changes before COPJMP1 match the photo here, "
        "vAmiga's are 7-15 px early"),
    "Agnus/Copper/oldJump/jump5": (
        "vAmiga's picture is wrong: the photo's line stays blue to the right edge, as here; "
        "vAmiga's turns black"),
    "Agnus/Copper/oldJump/jump3": (
        "lines 2-4 match the photo and vAmiga's do not; the first line's green runs ~35 px past "
        "the photo's (COPJMP1 wake-up)"),
    "Agnus/Copper/oldJump/jump3a": "jump3's COPJMP1 wake-up; no photo",
    "Agnus/Copper/Wait/waitblt3": (
        "vAmiga's picture lacks the CPU's colour bars the photo shows; the blit ends 12 CCK "
        "later than vAmiga's"),
    "Agnus/Copper/Wait/waitblt5": "the blit starts and ends 1-2 CCK off vAmiga's; ECS photo only",
    "Agnus/Copper/CopDma/dmatoggle1": (
        "the Copper restarts 1-5 CCK earlier than vAmiga's after DMA toggles; the photo is too "
        "skewed to say which is right"),
}

SKIP_COMMANDS = {
    "amiga set VIDEO_FORMAT NTSC": "NTSC (the A500 preset is PAL)",
}


def parse_script(path: Path) -> dict:
    """What a RetroShell script asks for: run time, cutout, and anything we cannot do."""
    spec = {"seconds": 0, "cutout": None, "skip": None, "notes": []}
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if m := re.fullmatch(r"wait (\d+) seconds", line):
            spec["seconds"] += int(m.group(1))
        elif m := re.fullmatch(r"screenshot set cutout x1=(\d+) y1=(\d+) x2=(\d+) y2=(\d+)", line):
            spec["cutout"] = tuple(int(g) for g in m.groups())
        elif line.startswith("regression setup "):
            if line.split()[2] != "A500_OCS_1MB":
                spec["skip"] = "setup " + line.split()[2]
        elif line.startswith(("regression run ", "screenshot save ")):
            pass
        elif line.startswith("denise set CLX_"):
            if "full collisions" not in spec["notes"]:
                spec["notes"].append("full collisions")
        elif line in SKIP_COMMANDS:
            spec["skip"] = SKIP_COMMANDS[line]
        else:
            spec["skip"] = "script command: " + line
    if spec["seconds"] == 0:
        spec["seconds"] = 9
    return spec


def discover(root: Path, pattern: str) -> list[dict]:
    tests = []
    for script in sorted(root.rglob("*_ocs.retrosh")):
        rel = script.parent.relative_to(root).as_posix()
        name = script.name[: -len("_ocs.retrosh")]
        test_id = f"{rel}/{name}" if script.parent.name != name else rel
        if pattern and pattern not in test_id:
            continue
        tests.append({
            "id": test_id,
            "adf": script.parent / f"{name}.adf",
            "raw": script.parent / f"{name}_ocs.raw",
            "script": script,
        })
    return tests


def run_one(test: dict, args) -> dict:
    spec = parse_script(test["script"])
    result = {"seconds": spec["seconds"]}
    if spec["notes"]:
        result["notes"] = spec["notes"]
    if spec["skip"]:
        return {**result, "status": "skip", "reason": spec["skip"]}
    if not test["adf"].is_file() or not test["raw"].is_file():
        return {**result, "status": "skip", "reason": "no ADF or no _ocs.raw"}

    ox, oy = BASE_OFFSET
    cmd = [
        str(args.headless), "--model", "A500", "--frames", str(spec["seconds"] * PAL_FPS),
        "--expect", str(test["raw"]), "--offset", f"{ox}x{oy}",
        "--search", str(args.search), "--channel-tolerance", str(args.channel_tolerance),
        "--tolerance", str(args.tolerance),
    ]
    if not args.random_palette:
        cmd.append("--black-palette")
    if spec["cutout"]:
        # The picture keeps its size; outside the cutout vAmiga paints a "not part of the test"
        # checkerboard.
        x1, y1, x2, y2 = spec["cutout"]
        bx, by = VAMIGA_CUTOUT[0], VAMIGA_CUTOUT[1]
        cmd += ["--region", f"{x1 - bx},{y1 - by},{x2 - x1},{y2 - y1}"]
    if args.diffs:
        diff = Path(args.diffs) / (test["id"].replace("/", "_") + "_diff.png")
        cmd += ["--diff", str(diff)]
    cmd.append(str(test["adf"]))

    t0 = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=args.timeout)
    except subprocess.TimeoutExpired:
        return {**result, "status": "error", "reason": f"timed out after {args.timeout} s"}
    result["time"] = round(time.monotonic() - t0, 2)
    line = proc.stdout.strip().splitlines()[-1] if proc.stdout.strip() else ""
    try:
        out = json.loads(line)
    except json.JSONDecodeError:
        tail = proc.stderr.strip().splitlines()[-1:] if proc.stderr else []
        return {**result, "status": "error", "reason": f"exit {proc.returncode}",
                "log": tail}
    if proc.returncode not in (0, 3) or "error" in out:
        return {**result, "status": "error", "reason": out.get("error", f"exit {proc.returncode}")}
    status = "pass" if out.get("match") else "fail"
    if status == "fail" and test["id"] in KNOWN:
        status = "known"
        result["reason"] = KNOWN[test["id"]]
    result.update({
        "status": status,
        "differing": out.get("differing"),
        "differingPercent": round(out.get("differingPercent", 0.0), 4),
        "coveragePercent": round(out.get("coveragePercent", 0.0), 2),
        "offset": out.get("offset"),
    })
    return result


def main() -> int:
    here = Path(__file__).resolve().parent
    exe = "peekaboo-headless.exe" if os.name == "nt" else "peekaboo-headless"
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--root", required=True, type=Path, help="a vAmigaTS checkout")
    p.add_argument("--headless", type=Path, default=here.parent / "build" / "default" / exe)
    p.add_argument("--filter", default="", help="only tests whose id contains this, e.g. "
                   "Agnus/Copper")
    p.add_argument("--results", type=Path, help="write the results here (JSON)")
    p.add_argument("--baseline", type=Path, help="an earlier results file: a test that passed "
                   "there and does not now is a regression")
    p.add_argument("--diffs", help="write a diff PNG for every test into this directory")
    p.add_argument("--jobs", type=int, default=max(1, min(8, (os.cpu_count() or 2) // 2)))
    p.add_argument("--channel-tolerance", type=int, default=32,
                   help="vAmiga's palette is not PuAE's (default 32)")
    p.add_argument("--tolerance", type=float, default=0.0,
                   help="percent of pixels allowed to differ (default 0)")
    p.add_argument("--search", type=int, default=0,
                   help="pixels the picture may sit off the expected offset (default 0)")
    p.add_argument("--timeout", type=int, default=180, help="seconds per test")
    p.add_argument("--random-palette", action="store_true",
                   help="keep the core's random power-on palette (default: black, as vAmiga)")
    p.add_argument("--list", action="store_true", help="list the tests and exit")
    args = p.parse_args()

    if not args.root.is_dir():
        print(f"no vAmigaTS checkout at {args.root}", file=sys.stderr)
        return 2
    tests = discover(args.root, args.filter)
    if args.list:
        for t in tests:
            print(t["id"])
        print(f"{len(tests)} tests", file=sys.stderr)
        return 0
    if not args.headless.is_file():
        print(f"no peekaboo-headless at {args.headless}", file=sys.stderr)
        return 2
    if args.diffs:
        Path(args.diffs).mkdir(parents=True, exist_ok=True)

    results: dict[str, dict] = {}
    t0 = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = {pool.submit(run_one, t, args): t for t in tests}
        for i, fut in enumerate(concurrent.futures.as_completed(futures), 1):
            t = futures[fut]
            r = fut.result()
            results[t["id"]] = r
            detail = r.get("reason") or (f"{r.get('differingPercent')}% differ"
                                         if r["status"] == "fail" else "")
            if r["status"] == "pass" and t["id"] in KNOWN:
                detail = "passes now - take it out of KNOWN"
            print(f"[{i}/{len(tests)}] {r['status']:5} {t['id']}  {detail}".rstrip(), flush=True)

    counts: dict[str, int] = {}
    for r in results.values():
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    print()
    print(" ".join(f"{k} {v}" for k, v in sorted(counts.items())) +
          f"  ({time.monotonic() - t0:.0f} s)")

    status = 0
    if args.baseline:
        base = json.loads(args.baseline.read_text(encoding="utf-8")).get("tests", {})
        regressed = sorted(k for k, r in results.items()
                           if base.get(k, {}).get("status") == "pass" and r["status"] != "pass")
        fixed = sorted(k for k, r in results.items()
                       if r["status"] == "pass" and base.get(k, {}).get("status") in (
                           "fail", "error", "known"))
        for k in regressed:
            print(f"REGRESSED {k}: {results[k].get('reason') or results[k]['status']}")
        for k in fixed:
            print(f"fixed     {k}")
        print(f"{len(regressed)} regressed, {len(fixed)} fixed against {args.baseline}")
        status = 1 if regressed else 0

    if args.results:
        meta = {
            "headless": str(args.headless), "filter": args.filter,
            "channelTolerance": args.channel_tolerance, "tolerance": args.tolerance,
            "search": args.search, "blackPalette": not args.random_palette,
            "when": time.strftime("%Y-%m-%d %H:%M:%S"),
            "counts": counts,
        }
        args.results.write_text(json.dumps({"meta": meta, "tests": dict(sorted(results.items()))},
                                           indent=1) + "\n", encoding="utf-8")
    return status


if __name__ == "__main__":
    sys.exit(main())

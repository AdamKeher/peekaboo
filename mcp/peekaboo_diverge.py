#!/usr/bin/env python3
"""Finds the first frame where two Peekaboo machines stop agreeing, and says how they differ.

Two runs that should be the same - one disk on two builds of Peekaboo or its core, or under two
settings, or two versions of a program - are booted side by side in two peekaboo-headless
processes (one process cannot hold two cores) and run in lockstep, a stride of frames at a time,
comparing digests of RAM, the CPU registers and the picture. At the first stride that differs,
both go back to the last state that agreed and run one frame at a time to the first frame that
does not. There the report says what differs: the registers, the custom-register write shadows,
the RAM down to 256-byte blocks and their first differing bytes, and the picture (both saved as
PNGs).

    mcp/peekaboo_diverge.py --disk demo.adf --frames 3000 --option-b puae_cpu_compatibility=normal
    mcp/peekaboo_diverge.py --exe-b ../other/build/default/peekaboo-headless.exe --disk demo.adf
    mcp/peekaboo_diverge.py --disk v1.adf --disk-b v2.adf --stride 10

Exit status: 0 no divergence within --frames, 1 diverged (the report is written), 2 failed.
Only the standard library is used.
"""

from __future__ import annotations

import argparse
import base64
import concurrent.futures
import json
import os
import secrets
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

BLOCK = 0x10000  # first pass over RAM: 64 KB ranges
FINE = 0x100  # second pass inside a differing range


class Machine:
    """One peekaboo-headless process and its MCP connection."""

    def __init__(self, label: str, exe: Path, model: str, disk: str | None, options: list[str],
                 workdir: Path):
        self.label = label
        self.token = secrets.token_hex(16)
        self.profile = workdir / f"profile_{label}"
        self.log = open(workdir / f"headless_{label}.log", "w", encoding="utf-8")
        cmd = [str(exe), "--mcp-token", self.token, "--mcp-port", "0",
               "--profile", str(self.profile), "--model", model]
        if disk:
            cmd.append(str(Path(disk).resolve()))
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=self.log, text=True)
        line = self.proc.stdout.readline().strip()
        if "MCP listening on" not in line:
            raise RuntimeError(f"{label}: peekaboo-headless did not start ({line or 'no output'}); "
                               f"see {self.log.name}")
        self.url = "http://" + line.rsplit(" ", 1)[1]
        for opt in options:
            key, _, value = opt.partition("=")
            r = self.call("set_core_option", {"key": key, "value": value})
            if "error" in r:
                raise RuntimeError(f"{label}: {opt}: {r['error']}")

    def call(self, name: str, args: dict | None = None, timeout: float = 1800) -> dict:
        data = json.dumps({"name": name, "args": args or {}}).encode()
        req = urllib.request.Request(self.url + "/tool", data=data, method="POST",
                                     headers={"X-Peekaboo-Token": self.token,
                                              "Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return json.loads(r.read().decode())
        except urllib.error.HTTPError as e:
            return json.loads(e.read().decode() or "{}")

    def close(self):
        try:
            self.call("shutdown", timeout=10)
            self.proc.wait(timeout=15)
        except Exception:
            self.proc.kill()
        self.log.close()


def both(a: Machine, b: Machine, name: str, args: dict | None = None):
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        fa = pool.submit(a.call, name, args)
        fb = pool.submit(b.call, name, args)
        return fa.result(), fb.result()


def ram_ranges(m: Machine) -> list[tuple[int, int, str]]:
    out = []
    for r in m.call("list_memory_regions").get("regions", []):
        name = r.get("name", "")
        if not r.get("writable", True) or "rom" in name.lower():
            continue
        out.append((int(str(r["base"]).lstrip("$"), 16), int(r["size"]), name))
    return out


def blocks(ranges, size):
    return [{"addr": f"${a:X}", "len": min(size, start + total - a)}
            for start, total, _ in ranges for a in range(start, start + total, size)]


def fingerprint(m: Machine, mem_blocks) -> dict:
    d = m.call("get_digest", {"memory": mem_blocks, "frame": True})
    regs = m.call("get_registers")
    return {
        "memory": [x.get("digest") for x in d.get("memory", [])],
        "frame": (d.get("frame") or {}).get("digest"),
        "regs": {"d": regs.get("d"), "a": regs.get("a"), "pc": regs.get("pc"),
                 "sr": regs.get("sr")},
    }


def differs(fa: dict, fb: dict) -> list[str]:
    what = []
    if fa["regs"] != fb["regs"]:
        what.append("cpu")
    if fa["memory"] != fb["memory"]:
        what.append("ram")
    if fa["frame"] != fb["frame"]:
        what.append("picture")
    return what


def run_to(a: Machine, b: Machine, frame_a: int, frame_b: int):
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        ra = pool.submit(a.call, "run_until_frame", {"frame": frame_a, "turbo": True, "wait": True})
        rb = pool.submit(b.call, "run_until_frame", {"frame": frame_b, "turbo": True, "wait": True})
        return ra.result(), rb.result()


def frame_count(m: Machine) -> int:
    return int(m.call("get_status").get("frameCount", 0))


def hexbytes(m: Machine, addr: int, n: int) -> bytes:
    r = m.call("read_memory", {"addr": f"${addr:X}", "len": n})
    return bytes.fromhex(r.get("hex", "").replace(" ", "").replace("??", "00"))


def report_at(a: Machine, b: Machine, ranges, out: Path) -> dict:
    rep: dict = {}
    ra, rb = a.call("get_registers"), b.call("get_registers")
    regs = {}
    for k in ("pc", "sr"):
        if ra.get(k) != rb.get(k):
            regs[k] = [ra.get(k), rb.get(k)]
    for bank in ("d", "a"):
        for i, (x, y) in enumerate(zip(ra.get(bank, []), rb.get(bank, []))):
            if x != y:
                regs[f"{bank}{i}"] = [x, y]
    rep["registers"] = regs
    rep["disasm"] = [ra.get("disasmAtPc"), rb.get("disasmAtPc")]

    ca, cb = a.call("get_custom_registers"), b.call("get_custom_registers")
    custom = {k: [v, cb.get(k)] for k, v in ca.items() if cb.get(k) != v}
    if custom:
        rep["customRegisters"] = custom

    coarse = blocks(ranges, BLOCK)
    da = a.call("get_digest", {"memory": coarse}).get("memory", [])
    db = b.call("get_digest", {"memory": coarse}).get("memory", [])
    mem = []
    for blk, x, y in zip(coarse, da, db):
        if x.get("digest") == y.get("digest"):
            continue
        start = int(blk["addr"].lstrip("$"), 16)
        fine = [{"addr": f"${s:X}", "len": FINE} for s in range(start, start + blk["len"], FINE)]
        fa = a.call("get_digest", {"memory": fine}).get("memory", [])
        fb = b.call("get_digest", {"memory": fine}).get("memory", [])
        for f, u, v in zip(fine, fa, fb):
            if u.get("digest") != v.get("digest"):
                mem.append(int(f["addr"].lstrip("$"), 16))
    rep["ramBlocksDiffering"] = len(mem)
    detail = []
    for addr in mem[:16]:
        xa, xb = hexbytes(a, addr, FINE), hexbytes(b, addr, FINE)
        diffs = [i for i in range(min(len(xa), len(xb))) if xa[i] != xb[i]]
        detail.append({
            "block": f"${addr:06X}",
            "bytes": len(diffs),
            "first": [{"addr": f"${addr + i:06X}", "a": f"{xa[i]:02X}", "b": f"{xb[i]:02X}"}
                      for i in diffs[:8]],
        })
    rep["ram"] = detail

    for m in (a, b):
        shot = m.call("screenshot")
        if "image_png_base64" in shot:
            path = out / f"diverge_{m.label}.png"
            path.write_bytes(base64.b64decode(shot["image_png_base64"]))
            rep.setdefault("pictures", []).append(str(path))
    return rep


def main() -> int:
    here = Path(__file__).resolve().parent
    exe_name = "peekaboo-headless.exe" if os.name == "nt" else "peekaboo-headless"
    default_exe = here.parent / "build" / "default" / exe_name
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--exe", type=Path, default=default_exe, help="peekaboo-headless for A (and B)")
    p.add_argument("--exe-b", type=Path, help="another peekaboo-headless for B")
    p.add_argument("--model", default="A500")
    p.add_argument("--model-b")
    p.add_argument("--disk", help="the disk both boot (or A boots)")
    p.add_argument("--disk-b", help="the disk B boots instead")
    p.add_argument("--option-a", action="append", default=[], metavar="KEY=VALUE",
                   help="a core option for A only (repeatable)")
    p.add_argument("--option-b", action="append", default=[], metavar="KEY=VALUE",
                   help="a core option for B only (repeatable)")
    p.add_argument("--frames", type=int, default=3000, help="give up after this many frames")
    p.add_argument("--stride", type=int, default=50, help="frames between lockstep compares")
    p.add_argument("--out", type=Path, default=Path("diverge-report"),
                   help="directory for the report, logs and pictures")
    args = p.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="peekaboo-diverge-", dir=args.out))
    a = b = None
    try:
        a = Machine("a", args.exe, args.model, args.disk, args.option_a, work)
        b = Machine("b", args.exe_b or args.exe, args.model_b or args.model,
                    args.disk_b or args.disk, args.option_b, work)
        ra, rb = both(a, b, "start")
        if not ra.get("ok") or not rb.get("ok"):
            raise RuntimeError(f"start failed: {ra} / {rb}")
        ranges = ram_ranges(a)
        if ranges != ram_ranges(b):
            print("note: the two machines have different RAM; only A's ranges are compared")
        mem_blocks = blocks(ranges, BLOCK)
        print("RAM compared: " + ", ".join(f"{n} ${s:06X}+{z // 1024}K" for s, z, n in ranges))

        # start leaves each machine running until the pause lands, so they stop on different
        # frames. The frame counter restarted at 0 on start on both: run both on to one frame
        # past whichever got further, and the lockstep runs to absolute frames from there.
        both(a, b, "pause")
        last_ok = max(frame_count(a), frame_count(b)) + 1
        run_to(a, b, last_ok, last_ok)
        both(a, b, "save_state", {"name": "diverge_ok"})
        diverged_at = None
        t0 = time.monotonic()
        if what := differs(fingerprint(a, mem_blocks), fingerprint(b, mem_blocks)):
            # Different from the first frame compared (two disks, two machine shapes): nothing
            # earlier to narrow to.
            print(f"frame {last_ok}: already differ ({', '.join(what)})")
            diverged_at = last_ok
        first_target = (last_ok // args.stride + 1) * args.stride
        for f in range(first_target, args.frames + 1, args.stride):
            if diverged_at is not None:
                break
            run_to(a, b, f, f)
            what = differs(fingerprint(a, mem_blocks), fingerprint(b, mem_blocks))
            if what:
                print(f"frame {f}: differ ({', '.join(what)}); narrowing from frame {last_ok}")
                diverged_at = f
                break
            last_ok = f
            both(a, b, "save_state", {"name": "diverge_ok"})
            print(f"frame {f}: same", flush=True)

        result = {"frames": args.frames, "stride": args.stride,
                  "a": {"exe": str(args.exe), "model": args.model, "disk": args.disk,
                        "options": args.option_a},
                  "b": {"exe": str(args.exe_b or args.exe), "model": args.model_b or args.model,
                        "disk": args.disk_b or args.disk, "options": args.option_b}}
        if diverged_at is None:
            result["diverged"] = False
            print(f"no divergence in {args.frames} frames ({time.monotonic() - t0:.0f} s)")
            (args.out / "report.json").write_text(json.dumps(result, indent=1) + "\n")
            return 0

        first = None
        if diverged_at == last_ok:
            first = (last_ok, differs(fingerprint(a, mem_blocks), fingerprint(b, mem_blocks)))
        else:
            both(a, b, "load_state", {"name": "diverge_ok"})
        ca, cb = frame_count(a), frame_count(b)
        for k in range(1, diverged_at - last_ok + 1):
            if first is not None:
                break
            run_to(a, b, ca + k, cb + k)
            what = differs(fingerprint(a, mem_blocks), fingerprint(b, mem_blocks))
            if what:
                first = (last_ok + k, what)
                break
        if first is None:
            # Not reproduced from the saved state: report at the stride where it was seen.
            print("note: the difference did not reappear frame by frame from the saved state; "
                  "reporting the stride frame")
            both(a, b, "load_state", {"name": "diverge_ok"})
            ca, cb = frame_count(a), frame_count(b)
            run_to(a, b, ca + diverged_at - last_ok, cb + diverged_at - last_ok)
            first = (diverged_at, differs(fingerprint(a, mem_blocks),
                                          fingerprint(b, mem_blocks)))
        frame, what = first
        print(f"first differing frame: {frame} ({', '.join(what)})")
        result.update({"diverged": True, "frame": frame, "lastSame": frame - 1, "what": what})
        result["at"] = report_at(a, b, ranges, args.out)
        (args.out / "report.json").write_text(json.dumps(result, indent=1) + "\n")
        at = result["at"]
        if at["registers"]:
            print("registers: " + ", ".join(f"{k} {v[0]}/{v[1]}" for k, v in at["registers"].items()))
        print(f"RAM: {at['ramBlocksDiffering']} differing 256-byte blocks"
              + (f", first at {at['ram'][0]['block']}" if at["ram"] else ""))
        print(f"report: {args.out / 'report.json'}")
        return 1
    except Exception as e:  # noqa: BLE001 - the report is the product; say what broke
        print(f"failed: {e}", file=sys.stderr)
        return 2
    finally:
        for m in (a, b):
            if m:
                m.close()


if __name__ == "__main__":
    sys.exit(main())

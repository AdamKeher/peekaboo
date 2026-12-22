#!/usr/bin/env python3
"""Check Peekaboo's debugger against the debugger target.

Boots fixtures/dbgtarget.adf in a Peekaboo it starts itself (hidden, scratch profile, its own
ports), then asks the debugger - over the same MCP tools an agent uses, and the console - what
the program did, and compares every answer with what the program is known to do. The expected
values come from the program's source (labels and equates, read from fixtures/dbgtarget.elf),
the 68000's instruction times and the Hardware Reference Manual's fixed rules; nothing here
was copied from a run. Each check names its basis:

  68000   the 68000 manual's instruction times and bus accesses
  HRM     a fixed chipset rule (slot map, frame geometry, Copper and blitter timing)
  source  what the program's source says it does
  cross   two independent debugger surfaces must agree

Usage:
  run_checks.py [--exe PATH] [--mode app|headless] [--group NAME ...] [--json FILE] [--keep]

Exit status: 0 every check passed or failed as a known finding (KNOWN), 1 a check failed or
the target never booted, 3 there was no Peekaboo to run (ctest reports that as skipped).
"""
import argparse
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import dbgtarget  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
FIXTURES = os.path.join(HERE, "fixtures")

LINE_CCK = 227  # a PAL line, colour clocks
LINES = 313  # a PAL frame (not interlaced: every field long)
FRAME_CCK = LINE_CCK * LINES  # 71,051
REFRESH_PER_LINE = 4

# 68000 instruction times in colour clocks (68000 cycles / 2) for the instructions the timed
# code uses, and the chip-bus accesses each makes.
CCK_NOP = 2  # NOP: 4(1/0)
CCK_ADDQ_W_DN = 2  # ADDQ.W #q,Dn: 4(1/0)
CCK_JSR_ABSL = 10  # JSR (xxx).L: 20(3/2)
CCK_RTS = 8  # RTS: 16(4/0)
CCK_MARK = 10  # MOVE.W #imm,(xxx).L: 20(4/1)
MARK_ACCESSES = 5
# The register log stamps a write 1 colour clock into its bus cycle (the cycle is 2 CCK; the
# 68000 drives the data in its second half). Mark-to-mark gaps cancel it; a gap from an
# instruction's start (a breakpoint's beam) or from an interrupt's handler entry does not.
REGLOG_WRITE_CCK = 1


def hx(v):
    return f"0x{v:x}"


def h16(s):
    return int(str(s).replace("$", ""), 16)


def cck_at(line, hpos):
    return line * LINE_CCK + hpos


# Checks that fail today for a known reason. They are reported as XFAIL and do not fail the
# run; one that starts passing is reported as XPASS so its entry can go. --strict counts them
# as failures.
KNOWN = {}


class SkipGroup(Exception):
    pass


class Run:
    def __init__(self, pb, elf, verbose, strict=False):
        self.pb = pb
        self.elf = elf
        self.verbose = verbose
        self.strict = strict
        self.results = []
        self.group = ""

    # -- recording ------------------------------------------------------------------------

    def _record(self, name, ok, basis, expected, actual, note=""):
        key = f"{self.group}.{name}"
        known = KNOWN.get(key) if not self.strict else None
        status = ("XPASS" if known else "PASS") if ok else ("XFAIL" if known else "FAIL")
        r = {"group": self.group, "check": name, "ok": bool(ok), "status": status,
             "basis": basis, "expected": expected, "actual": actual}
        if note:
            r["note"] = note
        if known:
            r["known"] = known
        self.results.append(r)
        if self.verbose or status != "PASS":
            mark = status
            line = f"  {mark} {self.group}.{name} [{basis}]"
            if not ok or self.verbose:
                line += f"  expected={_short(expected)} actual={_short(actual)}"
            if note and not ok:
                line += f"  ({note})"
            if known:
                line += f"  [{known}]"
            print(line, flush=True)
        return ok

    def eq(self, name, actual, expected, basis, note=""):
        return self._record(name, actual == expected, basis, expected, actual, note)

    def true(self, name, cond, basis, expected, actual, note=""):
        return self._record(name, cond, basis, expected, actual, note)

    # -- the machine ----------------------------------------------------------------------

    def call(self, name, args=None, timeout=600):
        return self.pb.call(name, args, timeout)

    def __getitem__(self, name):
        return self.elf[name]

    def regs(self):
        r = self.call("get_registers")
        return {"d": [h16(x) for x in r["d"]], "a": [h16(x) for x in r["a"]],
                "pc": h16(r["pc"]), "sr": h16(r["sr"])}

    def mem(self, addr, length):
        out = b""
        while length > 0:
            n = min(length, 1024)
            out += bytes.fromhex(self.call("read_memory", {"addr": hx(addr), "len": n})["hex"])
            addr += n
            length -= n
        return out

    def word(self, addr):
        return struct.unpack(">H", self.mem(addr, 2))[0]

    def long(self, addr):
        return struct.unpack(">I", self.mem(addr, 4))[0]

    def beam(self):
        b = self.call("get_status")["beam"]
        return b["vpos"], b["hpos"]

    def run_to(self, label_or_addr, max_frames=5):
        addr = self[label_or_addr] if isinstance(label_or_addr, str) else label_or_addr
        r = self.call("run_until", {"pc": hx(addr), "maxFrames": max_frames})
        if r.get("reason") != "pc":
            raise RuntimeError(f"run_until {label_or_addr}: stopped for {r.get('reason')}")
        self.last_stop = r
        return (r["beam"]["vpos"], r["beam"]["hpos"])

    def clear_traps(self):
        self.call("clear_breakpoints")
        for w in self.call("list_watchpoints").get("watchpoints", []):
            self.call("remove_watchpoint", {"slot": w["slot"]})

    def settle(self, frames=2):
        """Clean slate: no breakpoints or watchpoints, paused at a frame boundary with whole
        frames of telemetry behind it."""
        self.clear_traps()
        self.call("step_frame", {"count": frames})

    def reglog(self):
        writes = self.call("get_register_log", {"limit": 0})["writes"]
        for w in writes:
            w["at"] = cck_at(w["line"], w["clock"])
            w["v"] = h16(w["value"])
            w["off"] = h16(w["offset"])
            w["pcv"] = h16(w["pc"])
        return writes

    def marks(self, writes=None):
        """$1FE writes by value (the first of each), for the program's marks."""
        out = {}
        for w in writes if writes is not None else self.reglog():
            if w["off"] == 0x1FE and w["v"] not in out:
                out[w["v"]] = w
        return out

    def waits_between(self, spans, start, end):
        """Colour clocks the CPU waited in [start, end), absolute, from get_cpu_waits spans."""
        total = 0
        owners = set()
        for row in spans or []:
            for h0, h1, owner in row["runs"]:
                a = cck_at(row["line"], h0)
                b = cck_at(row["line"], h1) + 1
                n = min(b, end) - max(a, start)
                if n > 0:
                    total += n
                    owners.add(owner)
        return total, owners


def _short(v):
    s = json.dumps(v) if not isinstance(v, str) else v
    return s if len(s) <= 160 else s[:157] + "..."


# ---------------------------------------------------------------------------------------------
# Check groups. Each starts from Run.settle() unless it says otherwise.
# ---------------------------------------------------------------------------------------------

def g_boot(r):
    """The program is running and every frame runs its loop once."""
    r.settle()
    r.eq("no_unexpected_exception", r.long(r["FatalFlag"]), 0, "source")
    fc0, tc0 = r.long(r["FrameCounter"]), r.long(r["TrapCount"])
    r.call("step_frame", {"count": 10})
    r.eq("frame_counter_+10_in_10_frames", r.long(r["FrameCounter"]) - fc0, 10, "source",
         "the VERTB handler counts once a frame")
    r.eq("trap_counter_+10_in_10_frames", r.long(r["TrapCount"]) - tc0, 10, "source",
         "FrameWork takes trap #0 once a frame")
    r.run_to("FrameTop")
    regs = r.regs()
    r.eq("stack_at_frame_top", regs["a"][7], r["K_STACK_TOP"], "source",
         "MainLoop runs at the stack's top")
    r.eq("supervisor_ipl0_at_frame_top", (regs["sr"] >> 8) & 0x27, 0x20, "source")


def g_memory(r):
    r.settle()
    with open(os.path.join(FIXTURES, "dbgtarget.bin"), "rb") as f:
        image = f.read()
    end = r["FrameCounter"] - r["K_ORIGIN"]  # code: everything before the data
    got = r.mem(r["K_ORIGIN"], end)
    bad = [i for i in range(end) if got[i] != image[i]]
    r.eq("code_bytes_match_the_image", len(bad), 0, "source",
         "read_memory of the code against dbgtarget.bin"
         + (f"; first at ${r['K_ORIGIN'] + bad[0]:06X}" if bad else ""))
    want = b"PEEKABOO DEBUGGER TARGET\0"
    r.eq("magic_text", r.mem(r["MagicText"], len(want)).decode("latin-1"),
         want.decode("latin-1"), "source")
    r.eq("magic_long", r.mem(r["MagicLong"], 8).hex(), "deadbeef01234567", "source")


def g_custom(r):
    r.settle()
    c = r.call("get_custom_registers")
    r.eq("dmaconr_channels", h16(c["dmaconr"]) & 0x03FF, r["K_DMACON"] & 0x03FF, "source")
    r.eq("intenar", h16(c["intenar"]), r["K_INTENA"] & 0x7FFF, "source")
    for reg, k in (("bplcon0", "K_BPLCON0"), ("diwstrt", "K_DIWSTRT"), ("diwstop", "K_DIWSTOP"),
                   ("ddfstrt", "K_DDFSTRT"), ("ddfstop", "K_DDFSTOP")):
        r.eq(reg, h16(c[reg]), r[k], "source")
    r.eq("cop1lc", h16(c["pointers"]["cop1lc"]), r["CopperList"], "source")
    r.eq("cop2lc", h16(c["pointers"]["cop2lc"]), r["Cop2List"], "source")
    planes = [h16(p) for p in c["pointers"]["bplpt"][:r["K_NPLANES"]]]
    r.eq("bitplane_pointers_at_frame_start", planes,
         [r["K_PLANES"] + n * r["K_PLANE_SIZE"] for n in range(r["K_NPLANES"])], "source",
         "the Copper reloads them at line 0; the display starts at line 44")
    pal = r.elf.words("CopPalette", 32)[1::2]
    r.eq("palette", [h16(x) for x in c["colors"][:16]], pal, "source")
    sm = c["screenMode"]
    r.eq("screen_mode", [sm["bitplanesInUse"], sm["displayWidth"], sm["displayHeight"]],
         [r["K_NPLANES"], _fetch_units(r) * 16, _display_lines(r)], "HRM")
    r.eq("diwhigh", c["diwhigh"], "0000", "HRM", "OCS has no DIWHIGH; nothing writes it")


def _fetch_units(r):
    return (r["K_DDFSTOP"] - r["K_DDFSTRT"]) // 8 + 1


def _display_lines(r):
    vstart = r["K_DIWSTRT"] >> 8
    vstop_lo = r["K_DIWSTOP"] >> 8
    vstop = vstop_lo | (0x100 if not vstop_lo & 0x80 else 0)  # OCS: V8 = !V7
    return vstop - vstart


def check_screen_mode(r, name):
    """DIWHIGH is ECS-only: on this OCS machine, never written, the shadow must hold 0 and the
    display read 320x256."""
    c = r.call("get_custom_registers")
    want = f"{_fetch_units(r) * 16}x{_display_lines(r)} lores {r['K_NPLANES']}bpl"
    r.eq(name, (c["diwhigh"], c["screenMode"]["summary"]), ("0000", want), "HRM")


def g_dma(r):
    """Chip-bus slots: the whole frame, each line, and between the program's marks."""
    r.settle()
    d = r.call("get_dma_slots", {})
    s = d["slots"]
    planes, units, lines = r["K_NPLANES"], _fetch_units(r), _display_lines(r)
    blit_words = (3 * r["K_XOR_W"] * r["K_XOR_H"] + r["K_CLR_W"] * r["K_CLR_H"]
                  + 2 * r["K_COPY_W"] * r["K_COPY_H"])
    r.eq("frame_total", d["total"], FRAME_CCK, "HRM", "313 lines of 227 CCK")
    r.eq("refresh", s["refresh"], REFRESH_PER_LINE * LINES, "HRM")
    r.eq("bitplane", s["bitplane"], planes * units * lines, "HRM",
         "planes x fetch units x display lines")
    r.eq("blitter", s["blitter"], blit_words, "HRM", "one slot per channel word")
    r.eq("sprite_audio_disk", [s["sprite"], s["audio"], s["disk"]], [0, 0, 0], "source")
    r.eq("slots_sum_to_total", sum(s.values()), d["total"], "cross")

    per = r.call("get_dma_slots", {"perLine": True})["perLine"]
    vstart = r["K_DIWSTRT"] >> 8
    want_bpl = [planes * units if vstart <= ln < vstart + lines else 0 for ln in range(LINES)]
    r.eq("bitplane_per_line", [row[4] for row in per], want_bpl, "HRM")
    r.eq("refresh_per_line", sorted({row[8] for row in per}), [REFRESH_PER_LINE], "HRM")
    r.eq("each_line_227", sorted({sum(row[1:]) for row in per}), [LINE_CCK], "HRM")

    def between(a, b):
        return r.call("get_dma_slots", {"from": {"reg": "$1FE", "value": a},
                                        "to": {"reg": "$1FE", "value": b}})

    x = between(0xE001, 0xE002)["slots"]
    r.eq("xor_blit_slots", x["blitter"], 3 * r["K_XOR_W"] * r["K_XOR_H"], "HRM", "A+B+D")
    x = between(0xE003, 0xE004)["slots"]
    r.eq("clear_blit_slots", x["blitter"], r["K_CLR_W"] * r["K_CLR_H"], "HRM", "D only")
    x = between(0xE5, 0xE6)["slots"]
    r.eq("copper_blit_slots", x["blitter"], 2 * r["K_COPY_W"] * r["K_COPY_H"], "HRM", "A+D")
    for (a, b, n) in ((0xA001, 0xA002, r["K_QUIET_N1"]), (0xA002, 0xA003, r["K_QUIET_N2"])):
        q = between(a, b)
        x = q["slots"]
        # [mark write, next mark write): one mark's 5 accesses, the checkpoint's 4 fetches
        # (its write goes to ROM, not the chip bus) and a fetch per NOP.
        r.eq(f"quiet_{n}_cpu_slots", x["cpu"], n + MARK_ACCESSES + 4, "68000")
        r.eq(f"quiet_{n}_no_dma", [x["bitplane"], x["copper"], x["blitter"], x["refresh"]],
             [0, 0, 0, 0], "source")
        r.eq(f"quiet_{n}_span", q["total"], 2 * n + 2 * CCK_MARK, "68000")
    for (a, b, n) in ((0xC1, 0xC2, r["K_MARKS_A_N"]), (0xC3, 0xC4, r["K_MARKS_B_N"])):
        q = between(a, b)
        r.eq(f"copper_{n}_moves_slots", q["slots"]["copper"], 2 * (n + 1), "HRM",
             "2 slots a MOVE")
        r.eq(f"copper_{n}_moves_span", q["total"], 4 * (n + 1), "HRM", "4 CCK a MOVE")


def g_clock(r):
    """Beam time between the program's marks, at breakpoints and at a line/hpos stop."""
    r.settle()
    w = r.reglog()
    m = r.marks(w)
    q1, q2, q3 = m[0xA001], m[0xA002], m[0xA003]
    n1, n2 = r["K_QUIET_N1"], r["K_QUIET_N2"]
    r.eq("quiet_marks_on_their_line", [q1["line"], q2["line"], q3["line"]],
         [r["K_QUIET_LINE"]] * 3, "source", "the block must not cross a line")
    r.eq("quiet_gap_1", q2["at"] - q1["at"], 2 * n1 + 2 * CCK_MARK, "68000",
         "NOPs + checkpoint + mark")
    r.eq("quiet_gap_2", q3["at"] - q2["at"], 2 * n2 + 2 * CCK_MARK, "68000")
    waits = r.call("get_cpu_waits", {"spans": True, "topPcs": 0})
    spans = waits.get("spans")
    n, owners = r.waits_between(spans, q1["at"], q3["at"])
    r.eq("quiet_no_cpu_waits", n, 0, "HRM", "no DMA on the line once refresh is over")

    # BusyTiming crosses lines in the display window: instruction times plus the waits the
    # CPU-wait tracker saw, all of them for bitplane slots.
    b1, b2, b3 = m[0xA011], m[0xA012], m[0xA013]
    bn1, bn2 = r["K_BUSY_N1"], r["K_BUSY_N2"]
    w1, o1 = r.waits_between(spans, b1["at"], b2["at"])
    w2, o2 = r.waits_between(spans, b2["at"], b3["at"])
    r.eq("busy_gap_1", b2["at"] - b1["at"], 2 * bn1 + 2 * CCK_MARK + w1, "cross",
         f"68000 times + {w1} CCK of waits from get_cpu_waits")
    r.eq("busy_gap_2", b3["at"] - b2["at"], 2 * bn2 + CCK_MARK + w2, "cross",
         f"68000 times + {w2} CCK of waits")
    r.true("busy_waits_are_display_dma", (o1 | o2) <= {"bitplane", "refresh", "strobe"}, "HRM",
           "bitplane, refresh or strobe slots", sorted(o1 | o2),
           "nothing else runs on those lines")

    cp = {c["name"]: c for c in r.call("get_checkpoints", {})["checkpoints"]}
    r.eq("checkpoint_quiet16", cp["quiet16"]["cycles"]["last"], 2 * n1 + 2 * CCK_MARK, "68000")
    r.eq("checkpoint_quiet48", cp["quiet48"]["cycles"]["last"], 2 * n2 + 2 * CCK_MARK, "68000")
    r.eq("checkpoint_busy64_vs_marks", cp["busy64"]["cycles"]["last"], b2["at"] - b1["at"],
         "cross", "the checkpoint profiler against the register log")
    ft = {p["name"]: p for p in r.call("get_frame_timing", {})["phases"]}
    r.eq("frame_timing_quiet16", ft["quiet16"]["cck"]["max"], 2 * n1 + 2 * CCK_MARK, "68000")
    r.eq("frame_timing_quiet48", ft["quiet48"]["cck"]["max"], 2 * n2 + 2 * CCK_MARK, "68000")

    # Breakpoints in the quiet block: the beam moves exactly by the instructions between.
    r.clear_traps()
    r.run_to("FrameTop")
    a = cck_at(*r.run_to("QuietNops1"))
    b = cck_at(*r.run_to("QuietNops1End"))
    c = cck_at(*r.run_to("QuietNops2"))
    r.eq("breakpoint_beam_over_nops", b - a, n1 * CCK_NOP, "68000")
    r.eq("breakpoint_beam_over_two_marks", c - b, 2 * CCK_MARK, "68000")
    # A line/hpos stop lands on the first instruction boundary at or after it: inside the
    # second NOP block, PC and beam must agree.
    target = c + 2 * 13 + 1  # an odd colour clock, between two NOP boundaries
    r.run_to("FrameTop")
    st = r.call("run_until", {"line": target // LINE_CCK, "hpos": target % LINE_CCK,
                              "maxFrames": 2})
    at = cck_at(st["beam"]["vpos"], st["beam"]["hpos"])
    pc = h16(st["pc"])
    r.eq("line_hpos_stop_reason", st.get("reason"), "line", "source")
    r.true("line_hpos_stop_at_or_after", target <= at <= target + CCK_NOP, "68000",
           f"[{target}, {target + CCK_NOP}]", at)
    r.eq("line_hpos_stop_pc_matches_beam", pc, r["QuietNops2"] + 2 * ((at - c) // CCK_NOP),
         "cross", "a NOP every 2 bytes and 2 CCK from QuietNops2")

    # A frame is 71,051 colour clocks: FrameTop's cycle stamps one frame apart in the trace.
    r.clear_traps()
    r.call("set_cpu_trace", {"enabled": True})
    r.call("configure_cpu_trace_history", {"enabled": True, "clear": True})
    try:
        r.call("step_frame", {"count": 1})
        r.call("step_frame", {"count": 3})
        fit = r.call("find_in_trace", {"pcLo": hx(r["FrameTop"]), "pcHi": hx(r["FrameTop"] + 2),
                                       "limit": 10})
        r.eq("trace_history_keeps_every_frame", fit["historyFrames"], 4, "source",
             "1 + 3 frames stepped with the history on (it holds ~30)")
        stamps = []
        for _ in range(3):
            r.call("step_frame", {"count": 1})
            m = r.call("find_in_trace", {"pcLo": hx(r["FrameTop"]),
                                         "pcHi": hx(r["FrameTop"] + 2), "limit": 50})["matches"]
            stamps.append(max(x["cycle"] for x in m))
        deltas = sorted({b - a for a, b in zip(stamps, stamps[1:])})
        r.eq("trace_frame_length", deltas, [FRAME_CCK], "HRM",
             "FrameTop's cycle stamp, frame to frame (CCK)")
    finally:
        r.call("set_cpu_trace", {"enabled": False})
        r.call("configure_cpu_trace_history", {"enabled": False})


def g_copper(r):
    r.settle()
    w = r.reglog()
    cop = [x for x in w if x["source"] == "copper"]
    block = [x for x in cop if x["line"] == r["K_MARKS_A_LINE"] and x["off"] == 0x1FE]
    gaps = sorted({b["at"] - a["at"] for a, b in zip(block, block[1:])})
    r.eq("move_every_4_cck", gaps, [4], "HRM")
    r.eq("move_block_pcs", [x["pcv"] for x in block],
         [r["CopMarksA"] + 4 + 4 * k for k in range(r["K_MARKS_A_N"] + 2)], "source")
    red = [x for x in cop if x["off"] == 0x180 and x["v"] == 0x0F00]
    r.eq("red_bar_line_and_pc", [(x["line"], x["pcv"]) for x in red],
         [(r["K_RED_LINE"], r["CopRed"] + 4)], "source")
    coper = [x for x in cop if x["off"] == 0x09C and x["v"] == 0x8010]
    r.eq("coper_lines", [x["line"] for x in coper], [r["K_QUIET_LINE"] - 1, r["K_BUSY_LINE"]],
         "source")
    r.true("coper_after_wait_hpos", coper and coper[0]["clock"] >= r["K_QUIET_WAIT_H"], "HRM",
           f">= {r['K_QUIET_WAIT_H']}", coper and coper[0]["clock"])
    bar = [x for x in cop if x["off"] == 0x180 and x["line"] == r["K_BAR_LINE"]]
    r.call("step_frame", {"count": 1})
    w2 = r.reglog()
    bar2 = [x for x in w2 if x["source"] == "copper" and x["off"] == 0x180
            and x["line"] == r["K_BAR_LINE"]]

    def shape(log):
        return [(x["source"], x["off"], x["line"], x["clock"], x["pcv"],
                 None if x["pcv"] == r["CopBarMove"] else x["v"]) for x in log]

    a, b = shape(w), shape(w2)
    part = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
    extra = (w2 if len(b) > len(a) else w)[part:part + 2]
    r.eq("register_log_same_every_frame", len(b) == len(a) and part == len(a), True, "source",
         f"frames of {len(a)} and {len(b)} writes part at #{part}: "
         + json.dumps([(x["register"], x["value"], x["line"], x["clock"], x["pc"])
                       for x in extra]))
    r.eq("bar_is_the_frame_counter", (bar2[0]["v"] - bar[0]["v"]) & 0xFFF, 1, "source",
         "COLOR00 at the bar line counts frames")

    # Lists: COP1 as assembled, with the words PatchCopper fills in; COP2 the same.
    want = r.elf.words("CopperList", (r["CopperListEnd"] - r["CopperList"]) // 2)
    patch = {"CopBltAptH": r["CopySrc"] >> 16, "CopBltAptL": r["CopySrc"] & 0xFFFF,
             "CopBltDptH": r["CopyDst"] >> 16, "CopBltDptL": r["CopyDst"] & 0xFFFF,
             "CopCop2H": r["Cop2List"] >> 16, "CopCop2L": r["Cop2List"] & 0xFFFF}
    for label, v in patch.items():
        want[(r[label] - r["CopperList"]) // 2 + 1] = v
    bar_index = (r["CopBarValue"] - r["CopperList"]) // 2
    n = len(want) // 2
    lst = r.call("disassemble_copper", {"source": "COP1", "count": n})["instructions"]
    got = [h16(x) for row in lst for x in row["words"]]
    want[bar_index] = got[bar_index] if len(got) > bar_index else None
    r.eq("cop1_words", got, want, "source")
    names = {h16(row["words"][0]): row.get("registerName") for row in lst
             if row["instruction"] in ("MOVE", "NOOP")}
    r.eq("cop1_register_names", [names.get(o) for o in (0x08E, 0x100, 0x180, 0x09C, 0x058)],
         ["DIWSTRT", "BPLCON0", "COLOR00", "INTREQ", "BLTSIZE"], "HRM")
    l2 = r.call("disassemble_copper", {"source": "COP2", "count": 3})["instructions"]
    r.eq("cop2_words", [h16(x) for row in l2 for x in row["words"]],
         r.elf.words("Cop2List", 6), "source")

    tr = r.call("disassemble_copper", {"source": "Trace", "count": 0})["instructions"]
    red_rows = [row for row in tr if [h16(x) for x in row["words"]] == [0x180, 0x0F00]]
    r.eq("trace_red_bar_line", [row["line"] for row in red_rows], [r["K_RED_LINE"]], "cross")
    cop2_rows = [row for row in tr if row.get("list") == "COP2"]
    r.eq("trace_cop2_rows", [h16(row["addr"]) for row in cop2_rows],
         [r["Cop2List"], r["Cop2List"] + 4, r["Cop2List"] + 8][:len(cop2_rows) or 3], "source")
    c1 = r.marks(w)[0xC1]
    trace_c1 = [row for row in tr if h16(row["addr"]) == c1["pcv"]]
    r.eq("trace_vs_register_log", [(row["line"], row["clock"]) for row in trace_c1],
         [(c1["line"], c1["clock"])], "cross")

    # step_copper from the line before block A: the WAIT releases, the first MOVE is mark $C1.
    r.clear_traps()
    r.run_to("FrameTop")
    r.call("run_until", {"line": r["K_MARKS_A_LINE"] - 1, "hpos": 200, "maxFrames": 2})
    s1 = r.call("step_copper", {})
    r.eq("step_copper_first_move", [h16(s1["addr"]), s1["vpos"], s1["hpos"]],
         [r["CopMarksA"] + 4, c1["line"], c1["clock"]], "cross",
         "against the register log's $C1 write")
    s2 = r.call("step_copper", {})
    r.eq("step_copper_next_move_addr", h16(s2["addr"]), r["CopMarksA"] + 8, "source")
    r.true("step_copper_next_move_hpos", c1["clock"] + 4 <= s2["hpos"] <= c1["clock"] + 8,
           "HRM", f"{c1['clock'] + 4} (+ the documented drift)", s2["hpos"])


def g_blitter(r):
    r.settle()
    log = r.call("get_blitter_log", {"limit": 0})
    blits = log["blits"]
    r.eq("counts", [log["totalBlits"], log["cpuBlits"], log["copperBlits"]], [3, 2, 1], "source")
    want = [
        ("cpu", r["K_XOR_BLTCON0"], r["K_XOR_W"], r["K_XOR_H"],
         {"A": r["XorSrcA"], "B": r["XorSrcB"], "D": r["XorDst"]}),
        ("cpu", r["K_CLR_BLTCON0"], r["K_CLR_W"], r["K_CLR_H"], {"D": r["ClearDst"]}),
        ("copper", r["K_COPY_BLTCON0"], r["K_COPY_W"], r["K_COPY_H"],
         {"A": r["CopySrc"], "D": r["CopyDst"]}),
    ]
    got = [(b["trigger"], h16(b["bltcon0"]), b["wordsPerRow"], b["rows"],
            {k: h16(v["addr"]) for k, v in b["channels"].items()}) for b in blits]
    r.eq("blits", got, want, "source")
    sizes = [x for x in r.reglog() if x["off"] == 0x058]
    r.eq("start_is_the_bltsize_write", [(b["line"], b["clock"]) for b in blits],
         [(x["line"], x["clock"]) for x in sizes], "cross", "blitter log vs register log")
    slots = [3 * r["K_XOR_W"] * r["K_XOR_H"], r["K_CLR_W"] * r["K_CLR_H"],
             2 * r["K_COPY_W"] * r["K_COPY_H"]]
    r.true("duration_covers_slots", all(b["dmaCycles"] >= s for b, s in zip(blits, slots)),
           "HRM", slots, [b["dmaCycles"] for b in blits])
    r.eq("bus_percent", round(log["busPercent"], 3),
         round(log["totalDmaCycles"] * 100.0 / FRAME_CCK, 3), "HRM",
         "a PAL frame is 71,051 CCK")

    a = r.elf.words("XorSrcA", r["K_XOR_W"] * r["K_XOR_H"])
    b = r.elf.words("XorSrcB", r["K_XOR_W"] * r["K_XOR_H"])
    xor = [x ^ y for x, y in zip(a, b)]
    n = len(xor)
    r.eq("xor_result", list(struct.unpack(f">{n}H", r.mem(r["XorDst"], 2 * n))), xor, "source")
    nc = r["K_CLR_W"] * r["K_CLR_H"]
    r.eq("clear_result", sorted(set(struct.unpack(f">{nc}H", r.mem(r["ClearDst"], 2 * nc)))),
         [0], "source")
    ncp = r["K_COPY_W"] * r["K_COPY_H"]
    r.eq("copy_result", r.mem(r["CopyDst"], 2 * ncp).hex(), r.mem(r["CopySrc"], 2 * ncp).hex(),
         "source")

    ch = r.call("get_blit_channels", {"index": 0, "words": n, "bitmap": False})
    if "channels" not in ch:
        r.call("step_frame", {"count": 2})
        ch = r.call("get_blit_channels", {"index": 0, "words": n, "bitmap": False})
    chans = ch["channels"]

    def ch_words(name):
        c = chans.get(name) or {}
        return [(h16(a), h16(v)) for a, v in c.get("data", [])]

    r.eq("channel_a", ch_words("A"), [(r["XorSrcA"] + 2 * k, a[k]) for k in range(n)], "cross",
         "the DMA record's A reads")
    r.eq("channel_b", ch_words("B"), [(r["XorSrcB"] + 2 * k, b[k]) for k in range(n)], "cross")
    r.eq("channel_d", ch_words("D"), [(r["XorDst"] + 2 * k, xor[k]) for k in range(n)], "cross")
    r.eq("channel_c_off", chans.get("C", {}).get("used"), False, "source", "BLTCON0 $0D3C")

    one = blit_watch_hits(r)
    r.eq("blitter_watch_hits_per_frame", len(one), n, "source")
    r.eq("blitter_watch_writes", sorted((h16(x["addr"]), h16(x["value"]) & 0xFFFF) for x in one),
         [(r["XorDst"] + 2 * k, xor[k]) for k in range(n)], "cross")
    r.eq("blitter_watch_agent", sorted({x["source"] for x in one}), ["Blitter"], "cross")


def blit_watch_hits(r):
    """BLT-source write hits on XorDst in one whole frame, as (addr, value) pairs."""
    n = r["K_XOR_W"] * r["K_XOR_H"]
    r.call("add_watchpoint", {"addr": hx(r["XorDst"]), "len": 2 * n, "access": "w",
                              "mode": "log", "source": "BLT"})
    try:
        r.call("step_frame", {"count": 1})
        r.call("get_watchpoint_log", {"clear": True})
        r.call("step_frame", {"count": 1})
        hits = r.call("get_watchpoint_log", {"clear": True})["hits"]
    finally:
        r.clear_traps()
    return hits


def g_checkpoints(r):
    r.settle()
    cp = r.call("get_checkpoints", {})
    r.eq("names", [c["name"] for c in cp["checkpoints"]],
         ["frame", "quiet16", "quiet48", "calls", "watch", "idle", "busy64", "busy128", "tail"],
         "source")
    r.eq("written_on_lines", [cp["checkpoints"][i]["writtenOnLine"]["last"] for i in (0, 1, 6)],
         [0, r["K_QUIET_LINE"], r["K_BUSY_LINE"]], "source")
    ctr = cp["counters"][0]
    r.eq("counter_name", ctr["name"], "frames", "source")
    r.eq("counter_is_the_frame_counter", ctr["value"], r.long(r["FrameCounter"]), "cross",
         "written at FrameTop, which ran before this frame boundary")
    p0 = r.call("guest_debug", {})["presents"]
    r.call("step_frame", {"count": 5})
    r.eq("presents_per_frame", r.call("guest_debug", {})["presents"] - p0, 5, "source")


def g_profiler(r):
    r.settle()
    r.call("set_cpu_trace", {"enabled": True})
    try:
        r.call("step_frame", {"count": 2})
        rows = r.call("get_profile", {"view": "instructions", "pcLo": hx(r["Outer"]),
                                      "pcHi": hx(r["Recurse"]), "limit": 100})["instructions"]
        waits = {h16(t["pc"]): t["cck"]
                 for t in r.call("get_cpu_waits", {"topPcs": 1000})["topPcs"]}
        want = {}
        for k in range(4):
            want[r["Outer"] + 6 * k] = (4, CCK_JSR_ABSL)
        want[r["OuterRts"]] = (4, CCK_RTS)
        want[r["Inner"]] = (16, CCK_ADDQ_W_DN)
        want[r["InnerNop"]] = (16, CCK_NOP)
        want[r["InnerRts"]] = (16, CCK_RTS)
        got = {h16(x["pc"]): x for x in rows}
        r.eq("instruction_rows", sorted(got), sorted(want), "source")
        r.eq("instruction_counts", {hx(pc): got[pc]["count"] for pc in sorted(got)},
             {hx(pc): want[pc][0] for pc in sorted(want)}, "source")
        r.eq("instruction_cycles", {hx(pc): got[pc]["totalCycles"] for pc in sorted(got)},
             {hx(pc): want[pc][0] * want[pc][1] + waits.get(pc, 0) for pc in sorted(want)},
             "cross", "68000 times x count + this PC's waits from get_cpu_waits")
        fn = r.call("get_profile", {"view": "functions", "limit": 100})
        names = {f.get("name"): f for f in fn.get("functions", [])}
        inner_total = sum(got[pc]["totalCycles"] for pc in got
                          if r["Inner"] <= pc < r["Inner_End"])
        r.eq("function_view_inner", (names.get("Inner") or {}).get("totalCycles"), inner_total,
             "cross", "functions placed by attach_symbols; the instruction rows' sum")
        # Stopped in Inner, the live stack's top frame is Inner. The target has no .debug_frame
        # (vasm writes none), so the walk ends there; the symbols still name it.
        r.run_to("Inner")
        cs = r.call("get_profile", {"view": "callstack"})
        top = (cs.get("liveStack") or [{}])[0]
        r.eq("live_stack_top", (top.get("name"), h16(top["pc"]) if "pc" in top else None),
             ("Inner", r["Inner"]), "source", cs.get("liveStop", "no live stack"))
        r.clear_traps()
    finally:
        r.call("set_cpu_trace", {"enabled": False})


def g_disasm(r):
    r.settle()
    lines = r.call("disassemble", {"addr": hx(r["Inner"]), "count": 3})["lines"]
    mnem = [ln["text"].split()[0].upper() for ln in lines]
    base = [m.split(".")[0] for m in mnem]
    r.eq("inner_mnemonics", base, ["ADDQ", "NOP", "RTS"], "source",
         "addq.w #1,d5 / nop / rts ($5245 is ADDQ)")
    r.eq("inner_sizes", [m.split(".")[1] if "." in m else None for m in mnem], ["W", None, None],
         "68000", "NOP and RTS have no size")
    r.eq("inner_addresses", [h16(ln["addr"]) for ln in lines],
         [r["Inner"], r["InnerNop"], r["InnerRts"]], "source")
    jsr = r.call("disassemble", {"addr": hx(r["CallOuter1"]), "count": 2})["lines"]
    r.true("jsr_target", f"{r['Outer']:08x}" in jsr[0]["text"].lower(), "source",
           f"JSR ${r['Outer']:08X}", jsr[0]["text"])
    r.eq("jsr_length", h16(jsr[1]["addr"]) - h16(jsr[0]["addr"]),
         r["CallOuter2"] - r["CallOuter1"], "source")
    mk = r.call("disassemble", {"addr": hx(r["QuietTiming"]), "count": 2})["lines"]
    r.true("mark_operands", "fc0020" in mk[0]["text"].lower() and "dff1fe" in mk[1]["text"].lower(),
           "source", ["...$00fc0020", "...$00dff1fe"], [x["text"] for x in mk])


def g_console(r):
    r.settle()
    r.run_to("RevAfter")
    regs = r.regs()
    out = r.call("exec_console", {"cmd": "r"})["output"]
    # PuAE's console says D5=0000000F ... PC=00C0xxxx; WinUAE 6.1's (Q6) "D5 0000000F" and the
    # PC as the address that starts the disassembly line after the registers.
    d5, pc = f"{regs['d'][5]:08X}", f"{regs['pc']:08X}"
    r.true("r_matches_get_registers", (f"D5={d5}" in out or f"D5 {d5}" in out) and
           (f"PC={pc}" in out or re.search(rf"(?m)^{pc} ", out) is not None), "cross",
           f"D5={d5} PC={pc}", out.splitlines()[:2])
    out = r.call("exec_console", {"cmd": f"N {r['MagicText']:X}"})["output"]
    r.true("n_shows_the_text", "PEEKABOO DEBUGGE" in out, "source",
           "PEEKABOO DEBUGGE (16 a line)", out[:120])
    out = r.call("exec_console", {"cmd": f"D {r['Inner']:X}"})["output"]
    tool = r.call("disassemble", {"addr": hx(r["Inner"]), "count": 1})["lines"][0]["text"]
    # WinUAE 6.1's console disassembles in lower case, the tool in upper (the host's mnemonics).
    r.true("d_matches_disassemble", tool.lower() in out.lower(), "cross", tool,
           out.splitlines()[:1])


def g_breakpoints(r):
    r.settle()
    inner = hx(r["Inner"])
    # Inner runs 16 times a frame and D5 counts the calls before this one.
    r.run_to("FrameTop")
    r.call("add_breakpoint", {"addr": inner})
    seen = []
    for _ in range(20):
        st = r.call("resume", {"collect": ["get_registers"]})
        reg = st["collected"][0]["result"]
        seen.append((h16(reg["pc"]), h16(reg["d"][5]) & 0xFFFF))
    r.eq("stops_and_d5", seen, [(r["Inner"], k) for k in list(range(16)) + list(range(4))],
         "source")
    hits = [b["hits"] for b in r.call("list_breakpoints")["breakpoints"]
            if h16(b["addr"]) == r["Inner"]]
    r.eq("hit_count", hits, [20], "cross")

    r.clear_traps()
    r.run_to("FrameTop")
    r.call("add_breakpoint", {"addr": inner, "ignoreCount": 5})
    r.call("resume", {"collect": ["get_registers"]})
    r.eq("ignore_count_5", r.regs()["d"][5] & 0xFFFF, 5, "source")

    r.clear_traps()
    r.run_to("FrameTop")
    r.call("add_breakpoint", {"addr": inner, "register": "D5", "operator": "==", "value": 9})
    r.call("resume", {"collect": ["get_registers"]})
    reg = r.regs()
    r.eq("condition_d5_eq_9", (reg["pc"], reg["d"][5] & 0xFFFF), (r["Inner"], 9), "source")

    r.clear_traps()
    r.run_to("FrameTop")
    fc = r.long(r["FrameCounter"])
    r.call("add_breakpoint", {"addr": hx(r["FrameTop"]), "register": f"M${r['FrameCounter'] + 2:X}.W",
                              "operator": "==", "value": (fc + 3) & 0xFFFF})
    r.call("resume", {"collect": ["get_registers"]})
    r.eq("memory_condition", (r.regs()["pc"], r.long(r["FrameCounter"])),
         (r["FrameTop"], fc + 3), "source")

    # A stop partway through a frame counts that frame once: FrameTop runs once a frame, so
    # from one stop there to the next the host counts one frame, as the VERTB counter does.
    r.clear_traps()
    r.run_to("FrameTop")
    runs = []
    for _ in range(3):
        fc = r.long(r["FrameCounter"])
        st = r.call("run_until", {"pc": hx(r["FrameTop"]), "maxFrames": 5})
        runs.append((st.get("reason"), st.get("framesRun"), r.long(r["FrameCounter"]) - fc))
    r.eq("stop_counts_frame_once", runs, [("pc", 1, 1)] * 3, "source")

    r.clear_traps()
    r.run_to("FrameTop")
    r.call("add_breakpoint", {"addr": hx(r["RevSite"]), "oneShot": True})
    r.call("resume", {"collect": ["get_registers"]})
    r.eq("one_shot_stops", r.regs()["pc"], r["RevSite"], "source")
    left = [b for b in r.call("list_breakpoints")["breakpoints"]
            if h16(b["addr"]) == r["RevSite"]]
    r.eq("one_shot_removed", left, [], "source")

    # Stepping.
    r.clear_traps()
    r.run_to("RevSite")
    d2 = r.regs()["d"][2]
    r.call("step", {"count": 1})
    reg = r.regs()
    r.eq("step_one", (reg["pc"], reg["d"][2] - d2), (r["RevAfter"], 7), "source")
    r.run_to("CallOuter1")
    d5 = r.regs()["d"][5]
    r.call("step_over", {"collect": ["get_registers"]})
    reg = r.regs()
    r.eq("step_over_jsr", (reg["pc"], (reg["d"][5] - d5) & 0xFFFF), (r["CallOuter2"], 4),
         "source", "over Outer: 4 Inner calls")
    r.run_to("Inner")
    d5 = r.regs()["d"][5]
    r.call("step_out", {"collect": ["get_registers"]})
    reg = r.regs()
    r.eq("step_out_of_inner", (reg["pc"], (reg["d"][5] - d5) & 0xFFFF), (r["OuterCall2"], 1),
         "source", "back in Outer after its first call")

    # Reverse: one instruction back undoes addq.w #7,d2.
    r.run_to("FrameTop")
    r.run_to("RevAfter")
    stop_frame = r.last_stop.get("frameCount")
    before = r.regs()
    back = r.call("reverse_step", {"count": 1})
    reg = r.regs()
    r.eq("reverse_step", (reg["pc"], reg["d"][2]), (r["RevSite"], before["d"][2] - 7), "source")
    r.eq("reverse_step_frame", back.get("frame"), stop_frame, "source",
         "RevSite is one instruction before RevAfter, on the same line: the stop's frame")
    r.run_to("RevAfter")
    r.call("add_breakpoint", {"addr": hx(r["CallOuter2"])})
    r.call("reverse_continue", {})
    reg = r.regs()
    r.eq("reverse_continue", (reg["pc"], reg["d"][5] & 0xFFFF), (r["CallOuter2"], 4), "source",
         "the newest earlier CallOuter2: after Outer's first 4 Inner calls")
    r.clear_traps()


def g_watchpoints(r):
    r.settle()
    ww, wv, rd = r["WatchWord"], r["WatchVar"], r["WatchRead"]
    r.call("add_watchpoint", {"addr": hx(ww), "len": 2, "access": "w", "mode": "log"})
    r.call("get_watchpoint_log", {"clear": True})
    r.call("step_frame", {"count": 3})
    hits = r.call("get_watchpoint_log", {"clear": True})["hits"]
    frames = sorted({x["frame"] for x in hits})
    r.eq("one_hit_a_frame", len(hits), len(frames), "source")
    last = hits[-1]
    r.eq("writer_value_size", (h16(last["pc"]), h16(last["value"]), last["size"]),
         (r["WatchWriteSite"], r["K_WATCH_WORD_V"], 2), "source")
    m = r.marks()[0xB001]
    spans = r.call("get_cpu_waits", {"spans": True, "topPcs": 0}).get("spans")
    at = cck_at(last["line"], last["hpos"])
    wt, _ = r.waits_between(spans, m["at"], at)
    r.eq("beam_one_instruction_after_mark", at - m["at"], CCK_MARK + wt, "cross",
         f"watch log vs register log; {wt} CCK of waits")
    r.clear_traps()

    r.call("add_watchpoint", {"addr": hx(ww), "len": 2, "access": "w", "mode": "log",
                              "changedOnly": True})
    r.call("step_frame", {"count": 3})
    r.eq("changed_only_never_fires", r.call("get_watchpoint_log", {"clear": True})["hits"], [],
         "source", "WatchWriteSite writes the same value every frame")
    r.clear_traps()

    fc = r.long(r["FrameCounter"])
    r.call("add_watchpoint", {"addr": hx(wv), "len": 2, "access": "w", "mode": "log",
                              "value": (fc + 2) & 0xFFFF})
    r.call("step_frame", {"count": 4})
    vals = [h16(x["value"]) & 0xFFFF for x in r.call("get_watchpoint_log", {"clear": True})["hits"]]
    r.eq("value_filter", vals, [(fc + 2) & 0xFFFF], "source")
    r.clear_traps()

    r.run_to("FrameTop")
    r.call("add_watchpoint", {"addr": hx(wv), "len": 2, "access": "w"})
    r.call("resume", {"collect": ["get_registers"]})
    reg = r.regs()
    r.eq("break_stops_after_writer", reg["pc"], r["WatchReadSite"], "source",
         "a watchpoint stops at the next instruction boundary")
    r.eq("break_value_written", r.word(wv), r.long(r["FrameCounter"]) & 0xFFFF, "source")
    r.clear_traps()

    r.call("add_watchpoint", {"addr": hx(rd), "len": 2, "access": "r", "mode": "log"})
    r.call("step_frame", {"count": 2})
    hits = r.call("get_watchpoint_log", {"clear": True})["hits"]
    r.eq("read_watch_pc", sorted({h16(x["pc"]) for x in hits}), [r["WatchReadSite"]], "source")
    r.clear_traps()

    r.run_to("FrameTop")
    r.run_to("WatchEnd")
    lw = r.call("last_writer", {"address": hx(wv), "size": 2})
    wr = lw.get("write") or {}
    r.eq("last_writer", (h16(wr.get("pc", "0")), wr.get("source"), h16(wr.get("value", "0"))),
         (r["WatchVarSite"], "cpu", r.word(wv)), "cross")
    r.eq("last_writer_leaves_the_machine", h16(r.call("get_registers")["pc"]), r["WatchEnd"],
         "source", "without seek the machine is put back")


def g_history(r):
    """goto_frame and rewind land on recorded frames and re-run them (FrameTimeline.cpp)."""
    r.settle(3)
    steady = len(r.reglog())
    data = [{"addr": hx(r["FrameCounter"]), "len": r["ImageEnd"] - r["FrameCounter"]}]

    def at(frame=None, rewind=None):
        if rewind:
            r.call("rewind", {"frames": rewind})
        else:
            r.call("goto_frame", {"frame": frame})
        return (r.long(r["FrameCounter"]), r.word(r["CopBarValue"]),
                r.call("get_digest", {"memory": data}).get("digest"))

    newest = r.call("get_frame_history", {})["newestFrame"]
    a = at(newest - 2)
    b = at(newest - 1)
    r.eq("next_frame_counter", b[0] - a[0], 1, "source")
    r.eq("next_frame_bar", (b[1] - a[1]) & 0xFFF, 1, "source", "FrameWork writes the counter")
    r.eq("bar_is_the_counter", b[1], b[0] & 0xFFF, "source")
    r.eq("goto_regenerates_the_register_log", len(r.reglog()), steady, "source",
         "goto_frame re-runs the frame, 'regenerating that frame's debugger telemetry'")
    check_screen_mode(r, "screen_mode_after_goto")
    at(newest)
    c = at(rewind=1)
    r.eq("rewind_equals_goto", c, b, "cross", "counter, bar and the data's digest")
    r.eq("rewind_regenerates_the_register_log", len(r.reglog()), steady, "source",
         "rewind: 'the blitter log, copper trace, DMA record and CPU trace all repopulate'")
    at(newest)
    r.call("step_frame", {"count": 1})
    r.eq("first_frame_after_a_seek_logs_one_frame", len(r.reglog()), steady, "source")
    r.settle(3)


def g_savestate(r):
    """save_state is frame-granular: it holds the machine at a frame boundary, and 'the restore
    is exact: 0 bytes of RAM differ from an uninterrupted run after 1 or 100 frames' (the tool's
    own description). PuAE restores its frame-start capture at vpos 0 (the machine was paused at
    line 3, so those lines run again); the WinUAE core's load runs on to its frame end, line 4,
    where the machine stood (core-api.md F31, F49). Either is a frame boundary; the checks after
    it say whether the restore is exact."""
    r.settle()
    saved_at = r.beam()
    ram = [{"addr": "0x0", "len": 0x80000}]

    def now():
        return (r.long(r["FrameCounter"]), r.call("get_digest", {"memory": ram}).get("digest"))

    before = r.call("get_custom_registers")
    sv = r.call("save_state", {"name": "dbgtarget"})
    r.call("step_frame", {"count": 1})
    one = now()
    r.call("step_frame", {"count": 4})
    five = now()
    pic5 = r.call("get_digest", {"frame": True}).get("frame")
    r.call("load_state", {"name": "dbgtarget"})
    try:
        landed = r.beam()[0]
        r.true("load_lands_at_a_frame_boundary", landed in (0, saved_at[0]), "source",
               f"vpos 0 or {saved_at[0]} (where it was saved)", landed,
               f"capturedAt {sv.get('capturedAt')}")
        after = r.call("get_custom_registers")
        r.eq("load_keeps_diwhigh", after["diwhigh"], "0000", "HRM",
             f"OCS has no DIWHIGH; before the load it read {before['diwhigh']}")
        r.eq("load_keeps_screen_mode", after["screenMode"]["summary"],
             f"{_fetch_units(r) * 16}x{_display_lines(r)} lores {r['K_NPLANES']}bpl", "HRM")
        r.call("step_frame", {"count": 1})
        r.eq("one_frame_after_load", now(), one, "source", "frame counter and all of Chip RAM")
        r.call("step_frame", {"count": 4})
        r.eq("five_frames_after_load", now(), five, "source")
        r.eq("five_frames_after_load_picture", r.call("get_digest", {"frame": True}).get("frame"),
             pic5, "cross")
    finally:
        r.call("delete_state", {"name": "dbgtarget"})


# ---------------------------------------------------------------------------------------------
# Stage 2: more of the machine. Each group arms its part of the program by writing StageRequest
# (target.s, "Stage 2"), which the frame's tail reads, and writes K_REQ_OFF when it is done,
# which puts the frame back as stage 1 has it. A frame with no request is stage 1's frame.
# ---------------------------------------------------------------------------------------------

def stage(r, bits, frames=3):
    """Arm the program's stage 2 parts in `bits`; they run from the next frame's tail."""
    r.clear_traps()
    r.call("write_memory", {"addr": hx(r["StageRequest"]), "hex": f"{bits:04x}"})
    if frames:
        r.call("step_frame", {"count": frames})


def stage_off(r):
    r.clear_traps()
    r.call("write_memory", {"addr": hx(r["StageRequest"]), "hex": f"{r['K_REQ_OFF']:04x}"})
    r.call("step_frame", {"count": 3})


def events_subscribe(r, levels):
    r.call("subscribe_events", {"kinds": ["interrupt"], "interruptLevels": levels})
    return events_since(r, 0)[1]


def events_since(r, seq):
    """Every queued event after `seq`, and the cursor after them."""
    out = []
    while True:
        p = r.call("poll_events", {"since": seq, "max": 1000})
        if not p["events"]:
            return out, seq
        out += p["events"]
        seq = p["next"]


def irq_events(r, seq, level):
    evs, seq = events_since(r, seq)
    return [e for e in evs if e.get("kind") == "interrupt" and e.get("level") == level], seq


def events_off(r):
    r.call("subscribe_events", {"kinds": []})


def ev_at(e):
    """An interrupt event's beam, in colour clocks from its frame's start."""
    return cck_at(e["beam"]["vpos"], e["beam"]["hpos"])


def rgb12(v):
    """A 12-bit Amiga colour as the 8-bit RGB the picture holds (each nibble x 17)."""
    return tuple(((v >> s) & 0xF) * 17 for s in (8, 4, 0))


def near(a, b, tol=8):
    """Two RGB colours alike within `tol` a channel: the picture may be RGB565 or XRGB8888."""
    return a is not None and b is not None and all(abs(x - y) <= tol for x, y in zip(a, b))


def png_rgb(data):
    """A non-interlaced 8-bit RGB or RGBA PNG as (width, height, rows of (r, g, b))."""
    import zlib
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG"
    pos, idat, w, h, bpp = 8, b"", 0, 0, 3
    while pos < len(data):
        n = struct.unpack(">I", data[pos:pos + 4])[0]
        kind = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype = struct.unpack(">IIBB", body[:10])
            assert depth == 8 and ctype in (2, 6), f"PNG type {ctype}/{depth}"
            bpp = 3 if ctype == 2 else 4
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride = w * bpp
    rows, prev, p = [], bytearray(stride), 0
    for _ in range(h):
        ft = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if ft == 1:
                line[i] = (line[i] + a) & 0xFF
            elif ft == 2:
                line[i] = (line[i] + b) & 0xFF
            elif ft == 3:
                line[i] = (line[i] + (a + b) // 2) & 0xFF
            elif ft == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        rows.append([tuple(line[i:i + 3]) for i in range(0, stride, bpp)])
        prev = line
    return w, h, rows


def index_frame(r):
    """get_index_frame at lores resolution: (pixel(line, x), reply). x is DIWSTRT's lores x;
    255 is no playfield."""
    import base64
    try:
        f = r.call("get_index_frame", {"resolution": "lores", "lineInfo": True})
    except dbgtarget.ToolError:  # the first call turns capture on: run a frame
        r.call("step_frame", {"count": 1})
        f = r.call("get_index_frame", {"resolution": "lores", "lineInfo": True})
    data = base64.b64decode(f["data_base64"])
    w, h, rps, ppl = f["width"], f["height"], f["rowsPerScanline"], f["pixelsPerLores"]

    def at(line, x):
        row, col = line * rps, int(x * ppl)
        return data[row * w + col] if 0 <= col < w and 0 <= row < h else None
    return at, f


def playfield_index(r, x):
    """The program's playfield: lores x (DIWSTRT's units) is in word column c, index c & 15."""
    return ((x - (r["K_DIWSTRT"] & 0xFF)) // 16) & 15


def g_sprite(r):
    """Sprite 0 from the program's own sprite DMA: registers, DMA slots and pixels."""
    r.settle()
    vs, n, hs = r["K_SPR_VSTART"], r["K_SPR_H"], r["K_SPR_HSTART"]
    vstop = vs + n
    stage(r, r["K_REQ_SPRITE"], 3)
    try:
        # A whole frame's sprite slots, by line: the 8 channels' POS/CTL on one line as the
        # vertical blank ends, then 2 a line for sprite 0's DATA/DATB and 2 for its next POS/CTL.
        r.settle()
        per = r.call("get_dma_slots", {"perLine": True})["perLine"]
        lines = {row[0]: row[5] for row in per if row[5]}
        first = min(lines) if lines else -1
        want = {first: 16}
        for ln in range(vs, vstop):
            want[ln] = want.get(ln, 0) + 2
        want[vstop] = want.get(vstop, 0) + 2
        r.eq("slots_by_line", lines, want, "HRM",
             "2 slots a channel for POS/CTL, then DATA/DATB on each of its lines")
        r.true("first_fetch_ends_vertical_blank", 20 <= first < r["K_DIWSTRT"] >> 8, "HRM",
               f"a line in [20, {r['K_DIWSTRT'] >> 8})", first,
               "sprite DMA starts as the vertical blank ends")

        # The pixels: the pens' colours, from the left edge the HRM gives. HSTART $80 is the
        # left edge of a $81 display window, so the sprite's first pixel is at lores x HSTART + 1.
        import base64
        shot = r.call("screenshot", {})
        w, h, img = png_rgb(base64.b64decode(shot["image_png_base64"]))
        o = shot.get("origin") or {}
        ppl, rpl = o.get("pixelsPerLores", 1), o.get("rowsPerLine", 1)
        pens = {p: rgb12(r[f"K_SPR_COLOR{p}"]) for p in (17, 18, 19)}

        def pen(c):
            return next((p for p, v in pens.items() if near(c, v)), None)
        hits = [(x, y) for y in range(h) for x in range(w) if pen(img[y][x])]
        box, row = None, None
        if hits:
            x0, x1 = min(x for x, _ in hits), max(x for x, _ in hits)
            y0, y1 = min(y for _, y in hits), max(y for _, y in hits)
            box = [o.get("x", 0) + x0 / ppl, (x1 - x0 + 1) / ppl,
                   o.get("line", 0) + y0 / rpl, (y1 - y0 + 1) / rpl]
            row = [pen(img[y0][x0 + int(k * ppl)]) for k in range(12)]
        r.eq("pixels_box", box, [hs + 1, 12, vs, n], "HRM",
             "lores x, width, line, lines: pens 19, 18 and 17 are 4 pixels each")
        r.eq("pixels_pens", row, [19] * 4 + [18] * 4 + [17] * 4, "source",
             "DATA $F0F0, DATB $FF00")
        if hits:
            pal = r.elf.words("CopPalette", 32)[1::2]
            xs = [hs + 1 + 12 + k for k in range(4)]
            got = [img[y0][x0 + int((x - hs - 1) * ppl)] for x in xs]
            r.true("transparent_shows_playfield",
                   all(near(g, rgb12(pal[playfield_index(r, x)])) for g, x in zip(got, xs)),
                   "HRM", [rgb12(pal[playfield_index(r, x)]) for x in xs], got,
                   "pen 0 of a sprite is transparent")

        # The index frame has the playfield only ("Sprites are not in it").
        at, _ = index_frame(r)
        xs = list(range(hs + 1, hs + 13))
        r.eq("index_frame_has_no_sprite", [at(vs + 1, x) for x in xs],
             [playfield_index(r, x) for x in xs], "cross",
             "get_index_frame: the playfield under the sprite")

        # Mid-sprite: the pointers as the program wrote them, POS/CTL/DATA/DATB as sprite 0's DMA
        # loaded them.
        r.clear_traps()
        r.run_to("FrameTop")
        r.call("run_until", {"line": vs + n // 2, "hpos": 100, "maxFrames": 2})
        c = r.call("get_custom_registers")
        r.eq("pointers", [h16(p) for p in c["pointers"]["sprpt"]],
             [r["TestSprite"]] + [r["NullSprite"]] * 7, "source",
             "SpriteRun writes them at the tail of the frame before")
        spr = c.get("sprites") or []
        r.eq("spr0_registers", [[h16(s[k]) for k in ("pos", "ctl", "data", "datb")]
                                for s in spr[:1]],
             [[r["K_SPR_POS"], r["K_SPR_CTL"], r["K_SPR_DATA"], r["K_SPR_DATB"]]], "source",
             "TestSprite's POS and CTL, and a line's DATA and DATB, as sprite 0's DMA loads them")
        r.eq("spr1_7_pos_ctl", [(h16(s["pos"]), h16(s["ctl"])) for s in spr[1:8]],
             [(0, 0)] * 7, "source", "NullSprite: VSTART = VSTOP = 0")
    finally:
        stage_off(r)


def g_bitplanes(r):
    """The playfield's pixels in the index frame, and each bitplane masked off in turn."""
    r.settle()
    diw_h = r["K_DIWSTRT"] & 0xFF
    vstart, lines = r["K_DIWSTRT"] >> 8, _display_lines(r)
    width = _fetch_units(r) * 16
    probe_lines = (vstart, vstart + lines // 2, vstart + lines - 1)
    probe_x = [diw_h + 16 * c + k for c in range(_fetch_units(r)) for k in (0, 15)]

    def colours(at):
        return [[at(ln, x) for x in probe_x] for ln in probe_lines]

    def want(mask=0xF):
        return [[playfield_index(r, x) & mask for x in probe_x] for _ in probe_lines]

    at, f = index_frame(r)
    r.eq("index_known_pixels", colours(at), want(), "source",
         "plane p of word column c is set when bit p of c is")
    np_ = f["noPlayfield"]
    r.eq("index_outside_the_window",
         [at(vstart, diw_h - 1), at(vstart, diw_h + width), at(vstart - 1, diw_h),
          at(vstart + lines, diw_h)], [np_] * 4, "HRM",
         "left, right, above, below the display window: no playfield")
    try:
        for p in range(r["K_NPLANES"]):
            keep = [q + 1 for q in range(r["K_NPLANES"]) if q != p]
            r.call("set_display_masks", {"bitplanes": keep})
            r.call("step_frame", {"count": 1})
            at, _ = index_frame(r)
            r.eq(f"plane_{p + 1}_masked", colours(at), want(0xF & ~(1 << p)), "source",
                 f"BPL{p + 1} hidden: bit {p} clear in every pixel")
    finally:
        r.call("set_display_masks", {"reset": True})
        r.call("step_frame", {"count": 1})


def g_paula(r):
    """Audio channel 0 at a known period and length, DMA on: registers, slots, interrupts."""
    r.settle()
    word = 2 * r["K_AUD_PER"]  # colour clocks a word lasts: two samples
    block = r["K_AUD_LEN"] * word
    seq = events_subscribe(r, [4])
    try:
        c0 = r.long(r["AudIntCount"])
        stage(r, r["K_REQ_AUDIO"], 4)
        ev, seq = irq_events(r, seq, 4)
        r.settle()
        p = r.call("get_paula_state")
        ch = p["channels"]
        c = ch[0]
        r.eq("aud0_registers", [int(c["lc"]), c["len"], c["per"], c["vol"], c["dmaOn"]],
             [r["AudSample"], r["K_AUD_LEN"], r["K_AUD_PER"], r["K_AUD_VOL"], True], "source")
        r.eq("other_channels_off", [x["dmaOn"] for x in ch[1:]], [False] * 3, "source")
        per = r.call("get_dma_slots", {"perLine": True})["perLine"]
        audio = [row[0] for row in per if row[7]]
        r.eq("audio_slot_most_one_a_line", max(row[7] for row in per), 1, "HRM",
             "one slot a line per channel")
        r.eq("audio_slot_line_gaps", sorted({b - a for a, b in zip(audio, audio[1:])}),
             [word // LINE_CCK], "source", f"a word lasts {word} CCK: one every 2 lines")
        r.true("audio_slots_frame", len(audio) in (LINES // 2, LINES // 2 + 1), "source",
               f"{LINES // 2} or {LINES // 2 + 1}", len(audio))
        # The gaps once the channel runs: its first interrupt comes as it fetches its first
        # word at the start (HRM, the audio state machine's state 1), not at a period's end.
        ev2, seq = irq_events(r, seq, 4)
        ev = [e for e in ev + ev2 if "beam" in e]
        run = [e for e in ev2 if "beam" in e]
        t = [ev_at(e) + FRAME_CCK * e["frame"] for e in run]
        gaps = [b - a for a, b in zip(t, t[1:])]
        common = max(set(gaps), key=gaps.count) if gaps else None
        r.eq("interrupt_gap", common, block, "HRM",
             f"{r['K_AUD_LEN']} words x {word} CCK, the most common gap of {len(gaps)}")
        r.true("interrupt_gaps_near", gaps and all(abs(g - block) <= 40 for g in gaps), "HRM",
               f"{block} +- 40 (the CPU finishes its instruction first)", sorted(set(gaps)))
        r.eq("handler_counts_them", r.long(r["AudIntCount"]) - c0 >= len(ev) > 0, True,
             "source", f"{len(ev)} events")
        r.eq("interrupt_causes", sorted({x for e in ev for x in e.get("causes", [])}),
             ["AUD0"], "source")
    finally:
        events_off(r)
        stage_off(r)


def g_exception(r):
    """An address error at a known PC: the program's handler recovers; the debugger's view."""
    r.settle()
    n0, fc0 = r.long(r["AddrErrCount"]), r.long(r["FrameCounter"])
    stage(r, r["K_REQ_ADDRERR"], 2)
    try:
        r.eq("one_a_frame", r.long(r["AddrErrCount"]) - n0, 2, "source")
        r.eq("program_carries_on", (r.long(r["FatalFlag"]), r.long(r["FrameCounter"]) - fc0),
             (0, 2), "source", "no guru: the handler resumes at AddrErrResume")
        site = r["AddrErrSite"]
        ir = r.elf.words("AddrErrSite", 1)[0]
        seen = r.mem(r["AddrErrSeen"], 14)
        ssw, addr, irw, sr, pc = struct.unpack(">HIHHI", seen)
        r.eq("frame_access_word", hx(ssw & 0x1F), hx(0x15), "68000",
             "R/W 1 (read), I/N 0 (processing an instruction), FC 5 (supervisor data)")
        r.eq("frame_access_address", hx(addr), hx(r["OddTarget"]), "source")
        r.eq("frame_instruction_register", hx(irw), hx(ir), "68000",
             "the faulting instruction's opcode")
        r.eq("frame_sr", hx(sr), hx(0x2004), "source", "supervisor, IPL 0, Z from moveq #0")
        r.true("frame_pc", site + 2 <= pc <= site + 10, "68000",
               f"${site + 2:X}..${site + 10:X}: 2 to 10 bytes past the instruction", hx(pc))

        # The exception break: the run stops with the frame on the stack.
        out = r.call("set_exception_break", {"arguments": "3"})
        try:
            st = r.call("step_frame", {"count": 1})
            reg = r.regs()
            r.eq("break_stops_in_the_handler", hx(reg["pc"]), hx(r["AddrErrHandler"]), "source",
                 f"{json.dumps(out)[:80]} / {json.dumps(st)[:120]}")
            stack = r.mem(reg["a"][7], 14)
            r.eq("stack_holds_the_frame", stack.hex(), seen.hex(), "cross",
                 "at A7 at the stop, against the frame the handler kept a frame earlier")
            ins = r.call("inspect_stack", {"arguments": "4"})
            txt = json.dumps(ins).upper()
            longs = [f"{v:08X}" for v in struct.unpack(">3I", stack[:12])]
            r.true("inspect_stack_shows_it", all(x in txt for x in longs), "cross", longs,
                   txt[:200])
            r.eq("no_fatal_path", r.long(r["FatalFlag"]), 0, "source",
                 "the break doesn't take the guru path")
        finally:
            r.call("set_exception_break", {"arguments": "OFF"})
            r.clear_traps()
    finally:
        stage_off(r)


def g_irq_timing(r):
    """A level-3 request the CPU makes itself, and its handler's first instruction."""
    r.settle()
    seq = events_subscribe(r, [3])
    try:
        stage(r, r["K_REQ_IRQTIME"], 2)
        # A whole frame: the request in the register log, the interrupt in the events.
        _, seq = irq_events(r, seq, 3)
        r.call("step_frame", {"count": 1})
        req = [x for x in r.reglog() if x["off"] == 0x09C and x["v"] == 0x8010
               and x["source"] == "cpu"]
        spans = r.call("get_cpu_waits", {"spans": True, "topPcs": 0}).get("spans")
        ev, seq = irq_events(r, seq, 3)
        ev = [e for e in ev if r["IrqSled"] <= h16(e["pc"]) < r["IrqSledEnd"]]
        r.eq("request_from_the_cpu", [x["pcv"] for x in req], [r["IrqRequestSite"]], "source",
             "the Copper's COPER requests aside")
        r.eq("taken_in_the_sled", len(ev), 1, "source", "the interrupted PC is one of the NOPs")
        # The same frame again, to breakpoints: the request's instruction, the handler.
        r.clear_traps()
        r.run_to("FrameTop")
        a = cck_at(*r.run_to("IrqRequestSite", max_frames=2))
        hnd = cck_at(*r.run_to("Level3Handler", max_frames=2))
        reg = r.regs()
        ssr, spc = struct.unpack(">HI", r.mem(reg["a"][7], 6))
        r.clear_traps()
        if not (req and ev):
            return
        e = ev[-1]
        rq, beam = req[0]["at"], ev_at(e)
        nops = (h16(e["pc"]) - r["IrqSled"]) // 2
        r.eq("event_beam_is_the_handlers_entry", beam, hnd, "cross",
             "the interrupt event's beam against a breakpoint on the handler")
        r.eq("stacked_pc_is_the_events", hx(spc), hx(h16(e["pc"])), "cross",
             "the return PC on the handler's stack")
        r.eq("stacked_sr", hx(ssr & 0xFF00), hx(0x2000), "68000",
             "supervisor, IPL 0 when it was taken")
        wq, _ = r.waits_between(spans, a, rq)
        r.eq("request_write_in_its_instruction", rq - a, 4 + REGLOG_WRITE_CCK + wq, "68000",
             f"MOVE.W #imm,(d16,An): 2 reads, then the write; + {wq} CCK of waits")
        r.true("taken_within_two_nops", 0 <= nops <= 2, "68000", "0..2", nops,
               "the request reaches the CPU within an instruction or two")
        w, _ = r.waits_between(spans, a, hnd)
        r.eq("request_to_handler", hnd - a, 8 + CCK_NOP * nops + 22 + w, "68000",
             f"the MOVE (16 cycles), the {nops} NOPs it finishes, the interrupt's 44 cycles "
             f"and {w} CCK of waits")
    finally:
        events_off(r)
        stage_off(r)


def mfm_long(words, i):
    """The AmigaDOS long whose odd bits are at words[i:i+2] and even bits at words[i+2:i+4]."""
    odd = (words[i] << 16) | words[i + 1]
    even = (words[i + 2] << 16) | words[i + 3]
    return ((odd & 0x55555555) << 1) | (even & 0x55555555)


def disk_read(r, words, spin):
    """Start a read of `words` words (after `spin` frames) and step until it ends: the frames
    stepped, the disk slots in them and the most in a line."""
    r.call("write_memory", {"addr": hx(r["K_DISK_BUF"]), "hex": "00" * (2 * words + 8)})
    r.call("write_memory", {"addr": hx(r["DiskWords"]), "hex": f"{words:04x}"})
    r.call("write_memory", {"addr": hx(r["DiskWait"]), "hex": f"{spin:04x}"})
    r.call("write_memory", {"addr": hx(r["DiskState"]), "hex": "0001"})
    slots, line_max, frames = 0, 0, 0
    for _ in range(spin + 40):
        r.call("step_frame", {"count": 1})
        frames += 1
        s = r.call("get_dma_slots", {"perLine": True})
        slots += s["slots"]["disk"]
        line_max = max([line_max] + [row[6] for row in s["perLine"]])
        if r.word(r["DiskState"]) == 3:
            break
    return frames, slots, line_max


def g_disk(r):
    """DSKLEN reads of the program's own disk: the disk log, the slots, the buffer."""
    import hashlib
    r.settle()
    n = r["K_DISK_WORDS"]
    d0 = r.word(r["DiskDone"])
    stage(r, r["K_REQ_DISK"], 1)  # the motor goes on at this frame's tail
    try:
        frames, slots, line_max = disk_read(r, n, r["K_DISK_SPIN"])
        r.eq("read_finished", r.word(r["DiskDone"]) - d0, 1, "source", f"{frames} frames")
        log = r.call("get_disk_log", {"limit": 1, "direction": "read"})
        t = (log.get("transfers") or [{}])[0]
        stored = (t.get("bytes") or 0) // 2
        # DSKLEN asks for n words. WinUAE's Paula stores n - 1 when its FIFO is empty as the
        # count reaches 0, or when the line's last disk slot leaves one word in it ("Paula bug:
        # ... FIFO status is checked too early", disk.c); otherwise n.
        r.true("stored_words", stored in (n - 1, n), "Paula", f"{n - 1} or {n}", stored)
        r.eq("disk_slots_are_the_stored_words", slots, stored, "cross",
             "get_dma_slots' disk slots against the disk log's bytes")
        r.true("disk_slots_per_line", 0 < line_max <= 3, "HRM", "<= 3 a line", line_max)
        r.eq("log_transfer", [t.get("direction"), hx(h16(t.get("dskpt", "0"))), t.get("words"),
                              t.get("drive"), t.get("cyl"), t.get("side")],
             ["read", hx(r["K_DISK_BUF"]), n, 0, 0, 0], "source", json.dumps(t)[:300])
        r.eq("log_end", hx(h16(t.get("dskptEnd", "0"))), hx(r["K_DISK_BUF"] + 2 * stored),
             "cross", "words is DSKLEN's count; bytes and dskptEnd what was stored")
        r.eq("log_pc", hx(h16(t.get("pc", "0"))), hx(r["DskLenSite"]), "source",
             "the second DSKLEN write starts the transfer")

        buf = r.mem(r["K_DISK_BUF"], 2 * max(stored, 1))
        words = list(struct.unpack(f">{len(buf) // 2}H", buf))
        base = 1 if words[0] == r["K_DISK_SYNC"] else 0
        r.eq("buffer_starts_with_sync", hx(words[0]), hx(r["K_DISK_SYNC"]), "HRM",
             "WORDSYNC starts the DMA after the first of the sector's two sync words")
        info = mfm_long(words, base)
        fmt_, track, sector = info >> 24, (info >> 16) & 0xFF, (info >> 8) & 0xFF
        r.eq("header_format_and_track", (hx(fmt_), track), (hx(0xFF), 0), "source",
             "AmigaDOS: format $FF, track 0 (cylinder 0, side 0)")
        with open(os.path.join(FIXTURES, "dbgtarget.adf"), "rb") as f:
            f.seek((track * 11 + sector) * 512)
            adf = f.read(8)
        data = base + 4 + 16 + 4 + 4  # info, label, header and data checksums
        got = [((((words[data + k] << 16) | words[data + k + 1]) & 0x55555555) << 1) |
               (((words[data + 256 + k] << 16) | words[data + 256 + k + 1]) & 0x55555555)
               for k in (0, 2)]
        r.eq("first_data_longs", [hx(x) for x in got],
             [hx(x) for x in struct.unpack(">2I", adf)], "source",
             f"sector {sector}: the ADF's bytes at {(track * 11 + sector) * 512}")

        # More reads, a word longer each: each ends at another point of the line's disk slots.
        # The log's SHA-1 is of the bytes it says were stored, so it must be memory's.
        mism = []
        for words_ in [n] + list(range(n + 1, n + 6)):
            if words_ != n:
                disk_read(r, words_, 1)
                t = r.call("get_disk_log", {"limit": 1, "direction": "read"})["transfers"][0]
            b = r.mem(r["K_DISK_BUF"], t["bytes"])
            if t["words"] != words_ or t["sha1"].lower() != hashlib.sha1(b).hexdigest():
                mism.append((words_, t["words"], t["bytes"] // 2))
        r.eq("log_sha1_is_memorys", mism, [], "cross",
             f"reads of {n}-{n + 5} words: (DSKLEN, logged, stored) where the log's SHA-1 "
             "differs from the stored bytes'")
        r.eq("reads_finished", r.word(r["DiskDone"]) - d0, 6, "source")
    finally:
        stage_off(r)


def g_cia(r):
    """CIA-A timer A one-shot: the counter, ICR, and the level-2 interrupt's time."""
    r.settle()
    k = r["K_CIA_COUNT"]
    seq = events_subscribe(r, [2])
    try:
        c0 = r.long(r["CiaCount"])
        stage(r, r["K_REQ_CIA"], 3)
        r.eq("once_a_frame", r.long(r["CiaCount"]) - c0, 3, "source")
        r.eq("icr_read_in_the_handler", hx(r.mem(r["CiaIcr"], 1)[0]), hx(0x81), "8520",
             "IR and TA")
        ca = r.call("get_cia_registers")["ciaa"]
        r.eq("timer_reloaded_after_underflow", (h16(ca["tahi"]) << 8) | h16(ca["talo"]), k,
             "8520", "one-shot: the latch goes back into the counter")
        r.eq("cra_one_shot_stopped", hx(h16(ca["cra"]) & 0x09), hx(0x08), "8520",
             "RUNMODE set, START cleared at the underflow")
        r.eq("icr_mask_ta", hx(h16(ca["imask"]) & 0x1F), hx(0x01), "source", "TA only")
        _, seq = irq_events(r, seq, 2)
        r.call("step_frame", {"count": 1})
        m = r.marks()
        spans = r.call("get_cpu_waits", {"spans": True, "topPcs": 0}).get("spans")
        ev, seq = irq_events(r, seq, 2)
        r.eq("level2_once", len(ev), 1, "source")
        if ev and 0xF002 in m and 0xF003 in m:
            taken = ev_at(ev[0])
            # The TAHI write is the instruction before mark $F002, whose write comes 6 CCK
            # into it; before that, the TAHI write's own prefetch (2 CCK).
            start = m[0xF002]["at"] - 6 - REGLOG_WRITE_CCK - 2
            lo, hi = (k + 1) * 5 + 22, (k + 4) * 5 + 22 + 10
            r.true("underflow_to_handler", lo <= taken - start <= hi, "8520",
                   f"[{lo}, {hi}]: {k} + 1 E clocks of 5 CCK, the start and interrupt "
                   "pipelines (up to 3 E clocks), the CPU's 44-cycle exception",
                   taken - start)
            w, _ = r.waits_between(spans, taken, m[0xF003]["at"])
            r.eq("handler_mark", m[0xF003]["at"] - taken, 6 + REGLOG_WRITE_CCK + w, "68000",
                 f"the mark, the handler's first instruction, writes 6 CCK in; + {w} CCK of "
                 "waits")
            # The counter part-way: one less every E clock (10 CPU cycles).
            line = (m[0xF002]["at"] + 20 * LINE_CCK) // LINE_CCK
            r.clear_traps()
            r.run_to("FrameTop")
            r.call("run_until", {"line": line, "hpos": 0, "maxFrames": 2})
            ca = r.call("get_cia_registers")["ciaa"]
            left = (h16(ca["tahi"]) << 8) | h16(ca["talo"])
            want_left = k - (line * LINE_CCK - start) // 5
            r.true("counter_part_way", abs(left - want_left) <= 3, "8520",
                   f"{want_left} +- 3 (one an E clock)", left)
            r.eq("cra_running_part_way", hx(h16(ca["cra"]) & 0x09), hx(0x09), "8520",
                 "START set while it counts")
    finally:
        events_off(r)
        stage_off(r)


GROUPS = [
    ("boot", g_boot), ("memory", g_memory), ("custom", g_custom), ("dma", g_dma),
    ("clock", g_clock), ("copper", g_copper), ("blitter", g_blitter),
    ("checkpoints", g_checkpoints), ("profiler", g_profiler), ("disasm", g_disasm),
    ("console", g_console), ("breakpoints", g_breakpoints), ("watchpoints", g_watchpoints),
    ("history", g_history), ("savestate", g_savestate),
    # stage 2; the CIA last, as its E-clock waits move the CPU's timing
    ("sprite", g_sprite), ("bitplanes", g_bitplanes), ("paula", g_paula),
    ("exception", g_exception), ("irq_timing", g_irq_timing), ("disk", g_disk), ("cia", g_cia),
]


def default_exe(mode):
    name = "peekaboo-headless.exe" if mode == "headless" else "peekaboo.exe"
    for preset in ("default", "release"):
        p = os.path.join(REPO, "build", preset, name)
        if os.path.exists(p):
            return p
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--exe", help="peekaboo.exe (or peekaboo-headless.exe with --mode headless)")
    ap.add_argument("--mode", choices=("app", "headless"), default="app")
    ap.add_argument("--core", help="the emulator core to start Peekaboo with (its --core)")
    ap.add_argument("--group", action="append", help="run only these groups")
    ap.add_argument("--json", help="write every result here")
    ap.add_argument("--keep", action="store_true", help="leave the instance and profile")
    ap.add_argument("--attach", metavar="PORT:TOKEN",
                    help="use a running Peekaboo that has the target booted; left running")
    ap.add_argument("-v", "--verbose", action="store_true", help="print passing checks too")
    ap.add_argument("--strict", action="store_true",
                    help="count the known findings (KNOWN) as failures")
    args = ap.parse_args()

    exe = args.exe or default_exe(args.mode)
    if not args.attach and (not exe or not os.path.exists(exe)):
        print("run_checks: no Peekaboo executable (pass --exe)", file=sys.stderr)
        return 3
    elf = dbgtarget.Elf.load(os.path.join(FIXTURES, "dbgtarget.elf"))
    adf = os.path.join(FIXTURES, "dbgtarget.adf")
    work = tempfile.mkdtemp(prefix="dbgtarget-")
    groups = [g for g in GROUPS if not args.group or g[0] in args.group]
    print(f"debugger target: {args.attach or exe} ({'attached' if args.attach else args.mode}), "
          f"{len(groups)} groups")
    t0 = time.time()
    try:
        if args.attach:
            port, token = args.attach.split(":", 1)
            pb = dbgtarget.Attached(port, token)
        else:
            pb = dbgtarget.Peekaboo(exe, adf, os.path.join(work, "profile"), mode=args.mode,
                                    extra_args=("--core", args.core) if args.core else (),
                                    log_path=os.path.join(work, "peekaboo.log"))
    except Exception as e:
        print(f"run_checks: could not start Peekaboo: {e}", file=sys.stderr)
        return 3
    run = Run(pb, elf, args.verbose, args.strict)
    try:
        try:
            boot = pb.call("run_until", {"pc": hx(elf["FrameTop"]), "turbo": True,
                                         "maxFrames": 3000})
        except dbgtarget.ToolError as e:
            if not args.core:
                raise
            # A core that can't stop at an address yet: run the target into its loop, and
            # let each group show what the core does give.
            print(f"  setup: {e}; running 600 frames instead")
            pb.call("run_until_frame", {"frame": 600, "turbo": True, "wait": True})
            boot = {"reason": "pc"}
        if boot.get("reason") != "pc" and args.core and boot.get("ok"):
            # It ran, but stops at frame ends only: the target is in its loop by now.
            print(f"  setup: run_until ended with {boot.get('reason')}; the target runs its loop")
            boot = {"reason": "pc"}
        if boot.get("reason") != "pc":
            print(f"run_checks: the target never reached FrameTop ({boot})", file=sys.stderr)
            return 1
        for name, args_ in (("attach_symbols", {"elf": os.path.join(FIXTURES, "dbgtarget.elf"),
                                                "text": hx(elf["K_ORIGIN"])}),
                            ("get_frame_history", {"record": True}),
                            ("get_cpu_waits", {"enable": True}),
                            ("get_frame_timing", {"mode": "on"})):
            try:
                pb.call(name, args_)
            except dbgtarget.ToolError as e:
                print(f"  setup: {e}")
        try:
            pb.call("get_dma_slots", {})  # the first call turns DMA recording on
        except dbgtarget.ToolError:
            pass
        pb.call("step_frame", {"count": 3})

        for name, fn in groups:
            run.group = name
            before = len(run.results)
            try:
                fn(run)
            except dbgtarget.ToolError as e:
                run._record("error", False, "tool", "the group to run", str(e))
            except Exception as e:
                run._record("error", False, "runner", "the group to run",
                            f"{type(e).__name__}: {e}")
                if args.verbose:
                    traceback.print_exc()
            done = run.results[before:]
            tally = {k: sum(1 for x in done if x["status"] == k)
                     for k in ("PASS", "FAIL", "XFAIL", "XPASS")}
            print(f"{name}: " + ", ".join(f"{v} {k.lower()}" for k, v in tally.items() if v),
                  flush=True)
    finally:
        if not args.keep:
            pb.close()
            shutil.rmtree(work, ignore_errors=True)
        elif pb.proc:
            print(f"kept: pid {pb.proc.pid}, port {pb.port}, token {pb.token}, {work}")

    failed = [x for x in run.results if x["status"] == "FAIL"]
    known = [x for x in run.results if x["status"] == "XFAIL"]
    xpass = [x for x in run.results if x["status"] == "XPASS"]
    passed = len(run.results) - len(failed) - len(known) - len(xpass)
    print(f"\n{passed} passed, {len(failed)} failed, {len(known)} known findings (xfail), "
          f"{len(xpass)} known now passing (xpass) - {len(run.results)} checks "
          f"in {time.time() - t0:.0f} s")
    for x in xpass:
        print(f"  XPASS {x['group']}.{x['check']}: remove it from KNOWN ({x['known']})")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(run.results, f, indent=1)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

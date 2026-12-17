#!/usr/bin/env python3
"""Writes the fuzz seeds that are plain byte layouts into fuzz/corpus/<target>/.

    python fuzz/tools/make_seeds.py [repo-root]

Deterministic: running it again rewrites the same bytes. The layouts follow the builders in the
readers' unit tests (UssStateTest, UaeSavestateTest, HunkDebugInfoTest, RipToolsTest). The seeds that need Peekaboo's own writers - ADF volumes, hardfiles, MFM tracks,
FDI, SCP, extended ADF, gzip, frame history, scenarios - come from fuzz_make_seeds
(fuzz/README.md).
"""

import json
import os
import struct
import sys

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", ".."))
CORPUS = os.path.join(ROOT, "fuzz", "corpus")


def write(target, name, data):
    d = os.path.join(CORPUS, target)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)
    print(f"{target}/{name}: {len(data)} bytes")


def fixture(rel):
    with open(os.path.join(ROOT, rel), "rb") as f:
        return f.read()


def be32(x):
    return struct.pack(">I", x & 0xFFFFFFFF)


def be16(x):
    return struct.pack(">H", x & 0xFFFF)


# --- dms: uncompressed and RLE tracks; the target fixes the CRCs itself ----------------------

def crc16(data):
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def dms_track(number, packed, unpacked_len, mode, usum):
    th = bytearray(20)
    th[0:2] = b"TR"
    th[2:4] = be16(number)
    th[6:8] = be16(len(packed))
    th[8:10] = be16(len(packed))
    th[10:12] = be16(unpacked_len)
    th[12] = 0
    th[13] = mode
    th[14:16] = be16(usum)
    th[16:18] = be16(crc16(packed))
    th[18:20] = be16(crc16(th[0:18]))
    return bytes(th) + packed


def dms_file(tracks, lo, hi):
    h = bytearray(56)
    h[0:4] = b"DMS!"
    h[16:18] = be16(lo)
    h[18:20] = be16(hi)
    h[25:28] = (901120).to_bytes(3, "big")
    h[46:48] = be16(111)
    h[50:52] = be16(1)  # AmigaOS 1.0 OFS
    h[54:56] = be16(crc16(h[4:54]))
    return bytes(h) + b"".join(tracks)


def seeds_dms():
    adf = fixture("tests/amiga_validation/fixtures/peekaboo_validation.adf")
    t0 = adf[0:5632]
    t1 = adf[5632:11264]
    write("dms", "seed-nocomp", dms_file([
        dms_track(0, t0, len(t0), 0, sum(t0) & 0xFFFF),
        dms_track(1, t1, len(t1), 0, sum(t1) & 0xFFFF)], 0, 1))
    rle = bytes([0x90, 0xFF, 0x00]) + be16(5632)  # 5632 zero bytes
    lit = bytes([0x41, 0x90, 0x00]) + bytes([0x90, 0xFF, 0x42]) + be16(5630)
    write("dms", "seed-rle", dms_file([
        dms_track(0, rle, 5632, 1, 0),
        dms_track(1, lit, 5632, 1, (0x41 + 0x90 + 0x42 * 5630) & 0xFFFF)], 0, 1))
    banner = b"FILE_ID.DIZ seed\n"
    write("dms", "seed-banner", dms_file([dms_track(80, banner, len(banner), 0, sum(banner) & 0xFFFF)], 0, 0))


# --- hunk executables, LINE blocks and stabs (HunkDebugInfoTest) ----------------------------

def name_longs(s):
    p = s.encode()
    p += b"\0" * (((len(s) + 4) & ~3) - len(s))
    return be32(len(p) // 4) + p


def line_block(fname, base, rows):
    p = fname.encode()
    p += b"\0" * (((len(fname) + 4) & ~3) - len(fname))
    out = be32(0x3F1) + be32(3 + len(p) // 4 + len(rows) * 2)
    out += be32(base) + be32(0x4C494E45) + name_longs(fname)
    for line, off in rows:
        out += be32(line) + be32(off)
    return out


def vasm_shaped():
    h = b"".join(be32(x) for x in [0x3F3, 0, 2, 0, 1, 7, 1])
    h += be32(0x3E9) + be32(7) + be32(0x4E714E71) * 7
    h += be32(0x3F7) + be16(1) + be16(1) + be16(4) + be16(0)
    h += be32(0x3F0) + name_longs("start") + be32(0) + name_longs("bump") + be32(0x16) + be32(0)
    h += line_block("src/lt.s", 0, [(4, 0), (5, 2), (7, 8), (8, 0xA), (13, 0x16)])
    h += be32(0x3F2)
    h += be32(0x3EA) + be32(1) + be32(0)
    h += be32(0x3F0) + name_longs("counter") + be32(0) + be32(0)
    h += line_block("src/lt.s", 0, [(18, 0)])
    h += be32(0x3F2)
    return h


def stab(strx, typ, desc, value):
    return be32(strx) + bytes([typ, 0]) + be16(desc) + be32(value)


def stabs_exe():
    # One code hunk of 8 longwords, then a stabs HUNK_DEBUG the way GNU ld's amigaos back end
    # appends it: a unit table (header entry first), N_SO, N_FUN, N_SLINE rows, N_STSYM.
    h = b"".join(be32(x) for x in [0x3F3, 0, 1, 0, 0, 8])
    h += be32(0x3E9) + be32(8) + be32(0x4E714E71) * 8 + be32(0x3F2)
    strings = b"\0"
    def s(text):
        nonlocal strings
        at = len(strings)
        strings += text.encode() + b"\0"
        return at
    unit = s("main.c")
    rows = [
        stab(s("/src/"), 0x64, 0, 0),
        stab(s("main.c"), 0x64, 0, 0),
        stab(s("main:F1"), 0x24, 3, 0),
        stab(0, 0x44, 4, 0),
        stab(0, 0x44, 5, 4),
        stab(0, 0x44, 7, 12),
        stab(s("counter:S1"), 0x26, 0, 0x1C),
        stab(0, 0x24, 0, 0x20),
    ]
    table = stab(unit, 0, len(rows), len(strings)) + b"".join(rows)
    payload = be32(0x10B) + be32(len(table)) + be32(len(strings)) + table + strings
    payload += b"\0" * ((-len(payload)) % 4)
    h += be32(0x3F1) + be32(len(payload) // 4) + payload + be32(0x3F2)
    return h


def seeds_hunk():
    write("hunk", "seed-vasm", vasm_shaped())
    lib = b"".join(be32(x) for x in [0x3FA, 4]) + be32(0x3E9) + be32(1) + be32(0x4E75) + be32(0x3F2)
    write("hunk", "seed-lib", lib)
    obj = be32(0x3E7) + name_longs("unit") + be32(0x3E8) + name_longs("code") + be32(0x3E9) + be32(1) + be32(0x4E75) + be32(0x3F2)
    write("hunk", "seed-object", obj)
    write("hunk_debug", "seed-vasm-line", vasm_shaped())
    write("hunk_debug", "seed-stabs", stabs_exe())


# --- ELF: a minimal symbol table, and the ELF + hunk pairs ElfHunkMap matches ----------------

def minimal_elf():
    # ELF32 big-endian m68k: a NULL section, .text (8 bytes), .symtab (2 entries), .strtab,
    # .shstrtab.
    text = be32(0x4E714E75) + be32(0x4E754E75)
    strtab = b"\0main\0"
    symtab = b"\0" * 16 + be32(1) + be32(0) + be32(8) + bytes([0x12, 0]) + be16(1)
    shstr = b"\0.text\0.symtab\0.strtab\0.shstrtab\0"
    off_text = 52
    off_sym = off_text + len(text)
    off_str = off_sym + len(symtab)
    off_shstr = off_str + len(strtab)
    off_sh = (off_shstr + len(shstr) + 3) & ~3
    body = text + symtab + strtab + shstr
    body += b"\0" * (off_sh - 52 - len(body))

    def sh(name, typ, flags, addr, off, size, link, info, align, entsize):
        return b"".join(be32(x) for x in [name, typ, flags, addr, off, size, link, info, align, entsize])

    shdrs = sh(0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    shdrs += sh(1, 1, 6, 0, off_text, len(text), 0, 0, 2, 0)
    shdrs += sh(7, 2, 0, 0, off_sym, len(symtab), 3, 1, 4, 16)
    shdrs += sh(15, 3, 0, 0, off_str, len(strtab), 0, 0, 1, 0)
    shdrs += sh(23, 3, 0, 0, off_shstr, len(shstr), 0, 0, 1, 0)
    ident = b"\x7fELF" + bytes([1, 2, 1]) + b"\0" * 9
    ehdr = ident + be16(2) + be16(4) + be32(1) + be32(0) + be32(0) + be32(off_sh)
    ehdr += be32(0) + be16(52) + be16(32) + be16(0) + be16(40) + be16(5) + be16(4)
    return ehdr + body + shdrs


def seeds_elf():
    elf = minimal_elf()
    for t in ("elf_lines", "elf_frame", "elf_symbols", "elf_inline", "elf_vars"):
        write(t, "seed-minimal", elf)
    for name, e, x in [("validation", "tests/amiga_validation/fixtures/peekaboo_validation.elf",
                        "tests/amiga_validation/fixtures/peekaboo_validation.exe")]:
        eb = fixture(e)
        write("elf_hunk_map", "seed-" + name, be32(len(eb)) + eb + fixture(x))


# --- .uss and libretro save states (UssStateTest, UaeSavestateTest) --------------------------

def chunk(name, body, packed_from=0):
    out = name.encode() + be32(len(body) + 12 + (4 if packed_from else 0)) + be32(1 if packed_from else 0)
    if packed_from:
        out += be32(packed_from)
    out += body + b"\0" * (4 - (len(body) & 3))
    return out


def cstr(s):
    return s.encode() + b"\0"


def uss_a500():
    f = chunk("ASF ", be32(0) + cstr("UAE") + cstr("6.0.0"))
    f += chunk("CPU ", be32(68000) + be32(0xFE000001))
    dsk = be32(0xFFFFFFFF) + bytes([0x21, 0x2A, 0x01, 0x0E]) + be32(0x1054B) + be32(0xD2DC8D91)
    dsk += cstr("C:\\disks\\demo.adf") + b"\0\0\0\0"
    f += chunk("DSK0", dsk)
    f += chunk("CRAM", b"\xAA" * 37, 512 * 1024)
    f += chunk("BRAM", b"\x55" * 512)
    rom = be32(0xF80000) + be32(0x80000) + be32(0) + be32(0x220005) + be32(0xC4F0F55F)
    rom += cstr("Kickstart 34.5") + cstr("C:\\roms\\kick13.rom")
    f += chunk("ROM ", rom)
    f += chunk("CIAA", bytes([1, 2, 3, 4, 5]))
    f += b"END " + be32(8)
    f += b"CONF....config_description=x\n"
    return f


def chip_payload():
    runs = [(0x000, 0x01E, 2), (0x020, 0x020, 4), (0x024, 0x046, 2), (0x048, 0x054, 4),
            (0x058, 0x07E, 2), (0x080, 0x084, 4), (0x088, 0x09E, 2), (0x0E0, 0x0FC, 4),
            (0x100, 0x11E, 2), (0x180, 0x1FE, 2)]
    p = be32(2)
    for first, last, width in runs:
        off = first
        while off <= last:
            p += be32(0xAA000000 | off) if width == 4 else be16(0x1000 | off)
            off += width
    return p + be32(0)


def seeds_states():
    write("uss", "seed-a500", uss_a500())
    s = chunk("ASF ", b"\0" * 16) + chunk("CPU ", b"\0" * 64) + chunk("CHIP", chip_payload())
    s += chunk("CRAM", bytes(range(256)) * 4) + chunk("BRAM", b"\x11" * 512) + chunk("FRAM", b"\x22" * 256)
    s += b"END " + be32(8)
    write("uae_savestate", "seed-chip-ram", s)


# --- .peek sessions: the entry format of fuzz/targets/peek_session.cpp -----------------------

def entry(name, data):
    if isinstance(data, str):
        data = data.encode()
    return name.encode() + b"\0" + be32(len(data)) + data


def seeds_peek():
    manifest = {
        "format": "adm.peek", "version": 2, "appVersion": "0.9.4", "coreVersion": "1.126.0",
        "model": "a500", "activeDocumentId": 1,
        "snapshot": {"present": True, "ownerDocumentId": 1, "df0DocumentId": 1, "fileExt": "adf",
                     "wasPaused": True},
        "frameHistory": {"present": False},
        "hostMounts": [None, {"enabled": True, "path": "C:/hd", "readOnly": True}],
        "cdImage": "",
        "bridgedSlots": [{"drive": 1, "driver": 2, "allowWrites": False, "hardwareName": "GW"}],
    }
    doc = {"id": 1, "name": "seed.adf", "originalPath": "C:/seed.adf", "zipEntryName": "",
           "sourceKind": "adf", "writeProtected": True, "isIpf": False, "kind": "diskImage",
           "windowState": {"open": True}}
    hostdoc = {"id": 2, "name": "hd", "kind": "hostDirectory", "canonicalPath": "C:/nowhere",
               "assignedDevice": {"device": 0}, "volumeLabel": "Work", "readOnly": True,
               "fingerprint": "1:2:3"}
    data = entry("manifest.json", json.dumps(manifest))
    data += entry("snapshot.bin", bytes(range(64)))
    data += entry("documents/1/doc.json", json.dumps(doc))
    data += entry("documents/1/disk.adf", b"DOS\0" + b"\0" * 1020)
    data += entry("documents/2/doc.json", json.dumps(hostdoc))
    data += entry("breakpoints.json", json.dumps([{"address": 0xFC0000, "enabled": True}]))
    data += entry("view_state.json", json.dumps({"hex": {"block": 880}}))
    data += entry("notes.txt", "seed")
    write("peek_session", "seed-session", data)


# --- text: .m3u playlists and the rip tools' JSON reports (RipToolsTest) ---------------------

def seeds_text():
    write("m3u", "seed-playlist",
          b"\xEF\xBB\xBF#EXTM3U\r\n# comment\r\ndisk1.adf|Disk One\r\n../other/disk2.adz\n"
          b"C:\\games\\disk3.dms\n\n   spaced name.ipf   \n#EXTINF:0,x\nfinal.adf")
    xfd = {"program": "xfdnative", "version": "0.5.0", "schema": 1, "mode": "decrunch", "files": [
        {"path": "in/0", "size": 1680, "status": "decrunched", "packer": "Imploder",
         "type": "executable", "protection": None,
         "layers": [{"packer": "Imploder", "type": "executable", "protection": None, "size": 3000}],
         "linker": None, "output": {"path": "out/0", "size": 5000, "header": None},
         "address": {"load": 2048, "jump": 2052}, "error": None}], "error": None}
    unlink = {"schema": 1, "mode": "unlink", "files": [{"path": "in", "size": 200,
              "status": "unlinked", "linker": "4EF9 Linker",
              "parts": [{"size": 68, "path": "part1"}, {"size": 120, "path": "part2"}],
              "error": None}], "error": None}
    slaves = {"schema": 1, "mode": "list", "slaves": [
        {"name": "CrunchMania Data", "type": "data", "source": "internal"}], "count": 1, "error": None}
    prowiz = {"program": "prowiz", "version": "2.2.0", "schema": 1, "engine": "Pro-Wizard 1.70a",
              "input": {"path": "in.bin", "size": 17722}, "findings": [
                  {"index": 0, "format": "StarTrekker Packer module", "format_id": 21,
                   "kind": "music", "status": "truncated", "offset": 3000, "size": 9614,
                   "missing": 40, "ext": "mod", "header_rebuilt": False, "restored": True,
                   "files": [{"name": "0.mod", "path": "out/0.mod", "role": "rip", "size": 9614,
                              "written": True}]}],
              "summary": {"found": 1, "saved": 1, "files": 1}, "error": None}
    write("rip_reports", "seed-xfd", b"\0" + json.dumps(xfd).encode())
    write("rip_reports", "seed-unlink", b"\1" + json.dumps(unlink).encode())
    write("rip_reports", "seed-slaves", b"\2" + json.dumps(slaves).encode())
    write("rip_reports", "seed-prowiz", b"\3" + json.dumps(prowiz).encode())
    write("rip_reports", "seed-version", b"\4" + b"xfdnative 0.5.0 (2026-11-30)\n")


if __name__ == "__main__":
    seeds_dms()
    seeds_hunk()
    seeds_elf()
    seeds_states()
    seeds_peek()
    seeds_text()

#!/usr/bin/env python3
"""Build the debugger target: src/target.s -> fixtures/dbgtarget.{elf,bin,adf}.

One assembly makes an ELF object (symbols and DWARF lines); vlink links it to the raw image at
K_ORIGIN, so the image and the symbols the checks use come from the same bytes. The object is
kept as dbgtarget.elf: everything is in one section, so a symbol's address is K_ORIGIN plus its
value (vlink 0.17 cannot write an ELF executable from it - "elf32_makeshdrs(): PHDR"). The ADF
holds boot.s in its bootblock and the image from the next sector on.

Needs vasmm68k_mot and vlink on PATH (or VASM / VLINK set). The fixtures are checked in, so
the checks do not need them.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "src")
FIXTURES = os.path.join(HERE, "fixtures")
ORIGIN = 0x20000  # K_ORIGIN in target.s
ALLOC_END = 0x80000  # the image, the bitplanes at $50000 and the stack below $80000
ADF_BYTES = 901120

sys.path.insert(0, HERE)
import dbgtarget  # noqa: E402


def tool(env, name):
    path = os.environ.get(env) or shutil.which(name)
    if not path:
        sys.exit(f"build.py: {name} not found on PATH (or set {env})")
    return path


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        sys.exit(f"build.py: failed: {' '.join(cmd)}")
    return r.stdout


def mark_functions(elf_bytes):
    """Type every label L that has an L_End label as an ELF function (STT_FUNC) of size
    L_End - L. vasm types every label NOTYPE, and the profiler's function view and the call
    stack only take FUNC symbols (DebugSymbols.cpp). Returns the patched bytes and the names."""
    data = bytearray(elf_bytes)
    shoff, = struct.unpack_from(">I", data, 32)
    shentsize, shnum = struct.unpack_from(">HH", data, 46)
    sections = [struct.unpack_from(">IIIIIIIIII", data, shoff + i * shentsize)
                for i in range(shnum)]
    symtab = next(s for s in sections if s[1] == 2)
    strtab = sections[symtab[6]]
    entries = {}
    for off in range(symtab[4], symtab[4] + symtab[5], 16):
        st_name, st_value, _, _, _, st_shndx = struct.unpack_from(">IIIBBH", data, off)
        if st_name and st_shndx not in (0, 0xFFF1):
            start = strtab[4] + st_name
            name = data[start:data.index(b"\0", start)].decode("ascii")
            entries[name] = (off, st_value, st_shndx)
    functions = []
    for name, (off, value, shndx) in entries.items():
        end = entries.get(name + "_End")
        if end is None or end[2] != shndx or end[1] <= value:
            continue
        info = data[off + 12]
        struct.pack_into(">I", data, off + 8, end[1] - value)  # st_size
        data[off + 12] = (info & 0xF0) | 2  # STT_FUNC, binding kept
        functions.append(name)
    return bytes(data), sorted(functions)


def bootblock_checksum(block):
    total = 0
    for (word,) in struct.iter_unpack(">I", block):
        total += word
        if total > 0xFFFFFFFF:
            total = (total & 0xFFFFFFFF) + 1
    return ~total & 0xFFFFFFFF


def main():
    vasm = tool("VASM", "vasmm68k_mot")
    vlink = tool("VLINK", "vlink")
    os.makedirs(FIXTURES, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        obj = os.path.join(tmp, "target.o")
        image = os.path.join(tmp, "target.bin")
        boot = os.path.join(tmp, "boot.bin")
        run([vasm, "-quiet", "-m68000", "-no-opt", "-Felf", "-dwarf=3", "-o", obj,
             os.path.join(SRC, "target.s")])
        run([vlink, "-w", "-brawbin1", "-Ttext", f"0x{ORIGIN:x}", "-o", image, obj])
        with open(image, "rb") as f:
            image_bytes = f.read()
        with open(obj, "rb") as f:
            elf_bytes, functions = mark_functions(f.read())

        elf = dbgtarget.Elf(elf_bytes)
        if elf.constants.get("K_ORIGIN") != ORIGIN:
            sys.exit("build.py: K_ORIGIN in target.s does not match ORIGIN here")
        if len(image_bytes) != elf.text_size:
            sys.exit(f"build.py: image is {len(image_bytes)} bytes, the ELF text {elf.text_size}")

        sectors = (len(image_bytes) + 511) // 512
        run([vasm, "-quiet", "-m68000", "-no-opt", "-Fbin", "-o", boot,
             f"-DORIGIN={ORIGIN}", f"-DALLOC_BYTES={ALLOC_END - ORIGIN}",
             f"-DIMAGE_BYTES={sectors * 512}", os.path.join(SRC, "boot.s")])
        with open(boot, "rb") as f:
            block = bytearray(f.read())
        if len(block) > 1024:
            sys.exit(f"build.py: the bootblock is {len(block)} bytes, over 1024")
        block += bytes(1024 - len(block))
        struct.pack_into(">I", block, 4, bootblock_checksum(block))

        adf = bytearray(ADF_BYTES)
        adf[0:1024] = block
        adf[1024:1024 + len(image_bytes)] = image_bytes

    with open(os.path.join(FIXTURES, "dbgtarget.elf"), "wb") as f:
        f.write(elf_bytes)
    with open(os.path.join(FIXTURES, "dbgtarget.bin"), "wb") as f:
        f.write(image_bytes)
    with open(os.path.join(FIXTURES, "dbgtarget.adf"), "wb") as f:
        f.write(adf)
    print(f"dbgtarget: {len(image_bytes)} bytes at ${ORIGIN:X}, {sectors} sectors, "
          f"{len(elf.labels)} labels ({len(functions)} functions), {len(elf.constants)} "
          f"constants -> {FIXTURES}")


if __name__ == "__main__":
    main()

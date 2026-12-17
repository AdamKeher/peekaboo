# fdi2raw

`fdi2raw.c` and `fdi2raw.h` are libretro-uae's at 2b0ed42fe565fb997a0627aaa8f44e0948b527f8 - the
commit `scripts/build_puae.ps1` pins the core to - with the core's own patch to it
(`patches/series/1650-fdi2raw-raw-and-flux.patch`) applied, so the browser decodes an FDI's
tracks with exactly the code the emulated drive reads them with. GPL-2.0-or-later; copyright
Toni Wilen, Vincent Joguin and Thomas Harte (see the file).

Patch 1650's changes, each marked `Peekaboo:` in `fdi2raw.c`: two upstream bugs -
`decode_raw_track` read the bit count as cells and never set the track's length, so every
raw-MFM track reached the drive empty, and a pulse stream without an index stream read its
made-up index table through three offsets nobody set - and three bounds checks: the flux
decoder's cell and timing output, and the sector-sync bit that skipped `bit_add`'s overflow
check. Nothing a well-formed image decodes to changes. Change the two together: the patch is
`diff -u` of upstream's file against this one. The browser opens files without being asked to
run them, so it also never hands `fdi2raw` a pulse stream as the file stores it: `FdiConverter`
decompresses the stream itself, with bounds, and passes an uncompressed copy (fdi2raw's own
Huffman decoder recurses on the file's bits).

The rest is Peekaboo's: `compat/` holds the handful of UAE definitions the file includes, and
`fdi2raw_mem.c` answers its `zfile` calls from a buffer in memory. A core bump that changes
`fdi2raw.c` upstream should be copied across here too.

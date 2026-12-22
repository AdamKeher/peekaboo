# The WHDLoad files

This folder is the `WHDLoad:` volume Peekaboo boots for a WHDLoad launch: WHDLoad itself, the
AmigaOS commands and libraries its startup-sequence uses, and a few freeware libraries. Peekaboo
copies `WHDLoad_files/` into its save folder before the launch, and `WHDLoad.prefs` into its
system folder, editing the prefs with the WHDLoad settings (`src/core/WhdloadInstall.cpp`).

## Where the files come from

They are the bytes the libretro-uae (PUAE) emulator core compiles in and installs on a WHDLoad
launch, unchanged:

- `retrodep/WHDLoad_files.zip.c` (a zip of libretro-uae's `whdload/WHDLoad_files/`) gives
  `WHDLoad_files/`;
- `retrodep/WHDLoad_prefs.gz.c` (the default `WHDLoad.prefs`, gzipped) gives `WHDLoad.prefs`;

from https://github.com/libretro/libretro-uae at commit
`2b0ed42fe565fb997a0627aaa8f44e0948b527f8`, the commit Peekaboo's PUAE core is built from.
`scripts/unpack_whdload_payload.py <libretro-uae>` writes this folder and `MANIFEST.txt` (each
file's size and FNV-1a hash) from those two arrays; with `--check` it compares them. Run it again
if those files are ever taken again from a newer libretro-uae. The emulator core has no copy of
its own (since the WinUAE core, Peekaboo installs this folder itself).

Git must not change their line ends: the AmigaDOS scripts break with CRLF. `.gitattributes`
marks the folder `-text`, and a unit test (`WhdloadPayload.*`) checks every file against the
manifest.

## Owners and licences, as the files state them

Only what the files themselves say is given here. None of them carries a licence text.

| Files | Owner, as the file states it | Licence the file states |
|---|---|---|
| `C/WHDLoad` (20.0, build 7051, 27.03.2026), `S/WHDLoad.prefs`, `S/WHDLoad.prefs.default`, `WHDLoad.prefs`, `Devs/Kickstarts/*.RTB` (WHDLoad's Kickstart relocation tables) | WHDLoad: "©1994-2026 Wepl" (Bert Jahn, https://www.whdload.de). The prefs and the tables carry no notice; they come from the WHDLoad distribution | none |
| AmigaOS commands: `C/Assign`, `Copy`, `Delete`, `Dir`, `Execute`, `IconX`, `List`, `MakeDir`, `MEmacs`, `Rename`, `RequestChoice`, `RequestFile`, `Type` (37.x-40.x) | Commodore-Amiga (`MEmacs`: "Copyright 1986 Commodore-Amiga, Inc."; the others carry no notice) | none |
| `C/SetPatch` 43.6 | "© 1985-1997 Amiga International, Inc." | none |
| AmigaOS libraries and devices: `Libs/asl.library` 40.6, `commodities.library` 40.2, `diskfont.library` 39.3, `lowlevel.library` 40.35, `mathieeedoubbas.library` 38.2; `Devs/Monitors/NTSC`, `PAL` 40.4; `Devs/system-configuration*` (preferences data) | Commodore-Amiga (no notice in the files) | none |
| `C/xfdDecrunch` 1.9, `Libs/xfdmaster.library` | "© 1994-2003 Georg Hörmann, Dirk Stöcker" | none |
| `Libs/xpkmaster.library`, `Libs/compressors/xpk*.library` | per library, where stated: BLZW "Copyright 1992 Bryan Ford"; DLTA "© 1992 Stephan Fuhrmann"; GZIP "Copyright 1995-2002 Jean-loup Gailly", "Mark Adler" (zlib); HFMN "© Martin Hauner"; RAKE "© Karsten Dageförde"; SHRI "(c) 1996 Matthias Meixner"; CBR0, DUKE, FAST, FRLE, HUFF, IMPL, MASH, NONE, NUKE, RLEN, SMPL, SQSH and the master library: no owner stated | none |
| `Libs/reqtools.library` 38.1210, `Libs/powerpacker.library` (pplib 35.254), `Libs/parm.library` 13.8 | no owner stated | none |
| `C/MemClear` 2.0 | "© 1997 Dave Jones" | none |
| `C/ClickNot` 37.3, `C/JoyPad`, `C/MultiView` (muchmore 4.6), `C/RequestString` 39.1, `C/WBRun` 2.2 | no owner stated | none |
| `S/Startup-Sequence`, `S/KSCopy`, `S/MkCustom`, `S/WBSelect`, `S/WHDLoad-Startup`, `S/WHDLoad-Cleanup` | libretro-uae's own scripts (no notice in the files); libretro-uae is GPL-2.0 | none in the files |

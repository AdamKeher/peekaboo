# Freezer cartridge ROMs

`action-replay-5.rom` is **Action Replay 5, version 5.2.0** (31 Oct 2025), by REbEL/Quartex. It is
the "Action Replay 5 (built-in)" choice under Emulator > Preferences > Freezer Cartridge, plugged in
as an Action Replay III board: the ROM at $400000, its RAM at $440000.

- Source: https://github.com/dmcoles/ActionReplay5, release V5.2.0 (`ar520.lha`), the file
  `ROM/Action Replay and DeMon v1/ActionReplay5.2.0-DeMoN-v1.rom`, unmodified.
- SHA-1: `43ccd1a54fe1a903366eea040b77a5f72fa233af`, 262,144 bytes.
- The v1 build is the one for an original Action Replay III cart, a DeMoN v1 and WinUAE. The DeMoN v2
  build in the same release is for that board only.

**Licence.** Action Replay 5 is based on Datel Electronics' Action Replay MKIII and Parcon
Software's Action Replay IV. Its author says that, for that reason, it is published under no
open-source licence. It is shipped here unmodified, as its author distributes it, with this credit.
It is not covered by Peekaboo's GPL.

To update it, replace the file, then update the SHA-1 here, in `scripts/PeekabooSystemFiles.ps1`
(the public package and source export refuse any other `.rom`) and in `THIRD_PARTY_NOTICES.md`.

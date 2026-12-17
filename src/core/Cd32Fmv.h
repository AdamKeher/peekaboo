#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "SystemFiles.h"

namespace adm::core {

// The CD32 Full Motion Video module: Commodore's MPEG-1 decoder for the CD32's expansion port,
// which plays Video CDs and the CD32's FMV titles. The core has the board (cd32_fmv.c, the CL450
// decoder through libmpeg2) but only builds it from a config row, and the board needs a ROM of
// its own that Peekaboo does not ship - Amiga Forever has it (amiga-crt-310-cd32-fmv.rom).
//
// It goes in through the generated .uae every CD32 boots from (UaeConfigBuilder::Build), not
// through a core option: the core's own cartridge option only takes a file in its system folder
// whose name says "CD32", and writes its rows where the .uae launch path never reads them.
struct Cd32FmvSettings
{
    bool enabled = false;
    // The ROM. Empty: the first file in the ROM folder that is one, whatever it is called.
    std::filesystem::path rom;

    bool operator==(const Cd32FmvSettings&) const = default;
};

// Whether a machine preset (AmigaModelInfo::id) takes the module: the two CD32s. Every other
// machine ignores the setting.
bool TakesCd32Fmv(const std::string& modelId);

// The ROM the module would load. The database knows two dumps (rommgr.c ids 23 and 74), both
// 256 KB; neither the file's name nor its folder is trusted.
struct Cd32FmvRomLookup
{
    std::optional<RomIdentity> rom;
    std::string problem; // why there is none, when `rom` is empty
};

// `configured` when it is set - it has to identify as the FMV ROM, so a wrong file is reported
// rather than handed to the board - otherwise the first file in `romDirectory`, by name, that
// does. Amiga Forever's encrypted form is identified through the rom.key beside it.
Cd32FmvRomLookup FindCd32FmvRom(const std::filesystem::path& configured,
                                const std::filesystem::path& romDirectory,
                                const RomIdentifier& identify);

// The .uae rows that plug the module, with the ROM at `romUtf8`, into a CD32:
//   cart_file=         the cartridge slot, which is where WinUAE keeps the FMV ROM too. The
//                      libretro glue only frames the FMV picture while a cartridge file is set,
//                      and ar.c maps no Action Replay while the module is in.
//   cd32fmv=true       what WinUAE writes for the board.
//   cd32fmv_rom_file=  the board's own ROM (expansion.c "cd32fmv", ROMTYPE_CD32CART), so a
//                      freezer cartridge's cart_file row after these cannot take it away.
std::string Cd32FmvConfigRows(const std::string& romUtf8);

// The UAE debugger's memory map ("dm") lists the module's banks as "CD32 FMV ROM", "CD32 FMV
// RAM" and "CD32 FMV IO" once the Kickstart has configured the board. The ROM bank's address
// from that listing; nullopt when it is not there.
std::optional<uint32_t> FindCd32FmvRomBank(const std::string& memoryMap);

} // namespace adm::core

#pragma once

#include <filesystem>

namespace adm::core {

// The PCMCIA slot of an A600 or A1200 (core 1.135.0), as AmigaEmulator, the console (PCMCIA),
// MCP (pcmcia) and the Drives menu see it.
enum class PcmciaCardKind { None = 0, Sram = 1, CompactFlash = 2, Other = 3 };

struct PcmciaStatus
{
    bool hasSlot = false; // a machine runs and it has a PCMCIA slot
    PcmciaCardKind kind = PcmciaCardKind::None;
    bool readOnly = false;         // the card is write-protected
    bool insertPending = false;    // a card is on its way in
    bool ejectPending = false;     // the card is on its way out
    bool lastInsertFailed = false; // the last card's image would not open
    // An SRAM card the Amiga cannot read: RAM or a board sits at $600000 where its memory
    // goes (the A600 and A1200 presets' 8 MB of Fast RAM does, as on the real machine).
    bool memoryHidden = false;
    std::filesystem::path image; // the card's image, when Peekaboo put it in
};

// "none", "SRAM", "CompactFlash", "other"
inline const char* PcmciaCardKindName(PcmciaCardKind kind)
{
    switch (kind) {
        case PcmciaCardKind::Sram:
            return "SRAM";
        case PcmciaCardKind::CompactFlash:
            return "CompactFlash";
        case PcmciaCardKind::Other:
            return "other";
        default:
            return "none";
    }
}

} // namespace adm::core

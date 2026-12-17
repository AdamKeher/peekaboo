#pragma once

#include <cstdint>
#include <vector>

#include "../../core/AmigaEmulator.h"
#include "../../core/CdTrace.h"

namespace adm::ui {

// CD Trace: the CD32 drive's commands with their emulated times (core/CdTrace.h, core 1.132.0),
// as the console's CDTRACE and MCP's get_cd_trace give them, from the Debug menu. The commands
// are listed on top; the selected one's bytes, reply and stamps are below.
class CdTraceView
{
public:
    explicit CdTraceView(adm::AmigaEmulator* emu) : m_emu(emu) {}

    void Open() { m_isOpen = true; }
    void Restore()
    {
        m_isOpen = true;
        m_noFocusOnAppearing = true;
    }
    void Close() { m_isOpen = false; }
    bool IsOpen() const { return m_isOpen; }
    bool* GetOpenStatePtr() { return &m_isOpen; }

    void Draw();

private:
    void DrawTable(const std::vector<core::CdTraceRecord>& trace, double hz);
    void DrawDetails(const core::CdTraceRecord& r, double hz);

    adm::AmigaEmulator* m_emu = nullptr;
    bool m_isOpen = false;
    bool m_noFocusOnAppearing = false;
    uint32_t m_selSeq = 0; // the selected record; 0 none
    bool m_follow = true;  // keep the newest record in view
};

} // namespace adm::ui

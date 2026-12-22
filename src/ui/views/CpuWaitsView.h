#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../../core/AmigaEmulator.h"

namespace adm::core {
class BreakpointModel;
}

namespace adm::ui {

// Who made the CPU wait for the chip bus (core 1.113.0): every colour clock the CPU waited,
// charged to the channel that held the bus and to the waiting instruction. Track is the core's
// CPU wait capture, which stays as set when the window closes (the console's CPUWAIT and the
// raster overlay use it too).
class CpuWaitsView
{
public:
    explicit CpuWaitsView(adm::AmigaEmulator* emu);

    void Open() { m_isOpen = true; }
    void Restore()
    {
        m_isOpen = true;
        m_noFocusOnAppearing = true;
    }
    void Close() { m_isOpen = false; }
    bool IsOpen() const { return m_isOpen; }
    bool* GetOpenStatePtr() { return &m_isOpen; }

    // Wired after construction (the breakpoint store is built later): the table's gutter sets a
    // CPU breakpoint on a row's instruction.
    void SetBreakpoints(core::BreakpointModel* breakpoints) { m_breakpoints = breakpoints; }

    void Draw();

    // A row was clicked: show its instruction in the Disassembly.
    std::function<void(uint32_t pc)> m_onJumpToDisasm;

private:
    // The instructions that waited longest, most first.
    static constexpr size_t kTopPcs = 32;

    void Refresh(bool on);
    void DrawContent();
    void DrawBreakpointGutter(uint32_t pc);

    adm::AmigaEmulator* m_emu = nullptr;
    core::BreakpointModel* m_breakpoints = nullptr;
    bool m_isOpen = false;
    bool m_noFocusOnAppearing = false;

    // Refreshed once per emulated run.
    std::optional<adm::core::CpuWaitReport> m_report;
    std::vector<std::string> m_text; // disassembly per m_report->topPcs entry
    uint64_t m_lastRun = UINT64_MAX;
    uint32_t m_selectedPc = UINT32_MAX; // the row last shown in the Disassembly
};

} // namespace adm::ui

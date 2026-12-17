#pragma once

#include <imgui.h>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

#include "../../core/BreakpointModel.h"
#include "AddressActions.h"

namespace adm::ui {

class EmulatorView;

// The Breakpoints window: the table, the Add popup, the exception / beam / disk / KPrintF
// sections and the last-hit row, drawn over the machine's core::BreakpointModel, which keeps the
// breakpoints themselves (and is all that peekaboo-headless has of this window).
class BreakpointsView
{
public:
    explicit BreakpointsView(EmulatorView& emulatorView);
    ~BreakpointsView();

    // The breakpoints this window draws: the machine's.
    core::BreakpointModel& Model() { return m_model; }

    void Draw();
    void Restore(bool open);
    bool* GetOpenPtr() { return &m_open; }

    // Bring the window to the front on the next Draw(). Used when a breakpoint is armed from
    // another view (e.g. right-clicking a colour clock on the raster overlay) so the user can
    // see what was set in the window that owns it.
    void RequestFocus() { m_requestFocus = true; }
    void SetAddressContext(const AddressActionContext* ctx) { m_addrCtx = ctx; }

    // Resolve a runtime address to source file:line, for the Source column. Supplied by
    // Application, which owns the DWARF line table and the runtime->link mapping. Resolving at
    // draw time rather than storing the answer keeps it correct across a reload, where the same
    // program comes back at a different base.
    using SourceResolver =
        std::function<bool(uint32_t address, std::string& outFile, uint32_t& outLine)>;
    void SetSourceResolver(SourceResolver resolver) { m_sourceResolver = std::move(resolver); }

private:
    // The table's selection follows the entries.
    void OnEntriesChanged(core::BreakpointModel::EntriesChange change);

    core::BreakpointModel& m_model;
    const AddressActionContext* m_addrCtx = nullptr;

    void DrawBreakpointList();          // toolbar + the breakpoint/watchpoint table
    void DrawAddPopup();                // "Add Breakpoint" modal
    void DrawLastHitStatus();           // bottom status row: which breakpoint fired + its source
    void DrawExceptionAndBeamSection(); // CPU-exception checkboxes + raster (beam) break controls
    void DrawKprintfSection();          // break-on-KPrintF-text rules

    EmulatorView& m_emulatorView;

    bool m_open = false;
    bool m_requestFocus = false;
    bool m_noFocus = false;

    int m_selectedRow = -1;

    // Add popup state
    bool m_showAddPopup = false;
    char m_addAddress[32] = {};
    int m_addTypeIndex = 0; // 0=PC, 1=Read, 2=Write, 3=R+W, 4=Exec
    // 0=byte(1), 1=word(2), 2=long(4), 3=custom range (m_addLength); watchpoints only
    int m_addSizeIndex = 1;
    char m_addLength[16] = {}; // custom range length, hex
    bool m_addLogOnly = false; // record hits and keep running instead of breaking
    char m_addMaxHits[12] = {};
    int m_addSourceIndex = 0; // 0=CPU, 1=Copper, 2=Blitter, 3=DMA, 4=All; watchpoints only
    // Symbolic register picker (watchpoints only)
    bool m_addUseRegister = false; // pick a named register instead of typing an address
    int m_addRegGroup = 0;         // index into WatchRegisterGroups()
    int m_addRegIndex = 0;         // index into the selected group's regs
    // Value condition (watchpoints only)
    bool m_addValueEnabled = false;
    char m_addValue[16] = {};
    // Smart PC breakpoint controls (Add popup; PC type only)
    bool m_addCondEnabled = false;
    int m_addCondRegIndex = 0;  // index into the condition register list
    int m_addCondOperIndex = 0; // index into the condition operator list
    char m_addCondValue[16] = {};
    char m_addCondMask[16] = {};
    char m_addIgnoreCount[12] = {};
    bool m_addOneShot = false;

    // KPrintF section: add-form state (the rules themselves live in AmigaEmulator).
    char m_kprintfText[128] = {};
    int m_kprintfMatchIndex = 0; // 0=Contains, 1=Exact, 2=Prefix, 3=Regex
    bool m_kprintfCaseSensitive = false;
    bool m_kprintfOneShot = false;
    bool m_kprintfAddFailed = false; // last Add was rejected (duplicate / bad regex)

    SourceResolver m_sourceResolver;

    // Minimum height of the breakpoint table, in rows. Small enough to leave room for the
    // sections below in a short window, large enough that the list is still a list.
    static constexpr float kMinTableRows = 4.0f;

    // Watchpoint conditions beyond a value (Add popup).
    bool m_addOldEnabled = false;
    char m_addOld[16] = {};
    bool m_addChangedOnly = false;
    int m_addAccessSizeIndex = 0; // 0=any, 1=byte, 2=word, 3=long
    char m_addValueMask[16] = {};
    bool m_addAddrMaskEnabled = false;
    char m_addAddrMask[16] = {};
    // Only the instruction at this address fires the watchpoint (UAE memwatch's PC flag).
    bool m_addPcEnabled = false;
    char m_addPc[16] = {};
    // A PC breakpoint condition on memory rather than a register (core 1.119.0).
    char m_addCondMemAddr[16] = {};
    int m_addCondMemSize = 1; // 0=byte, 1=word, 2=long
};

} // namespace adm::ui

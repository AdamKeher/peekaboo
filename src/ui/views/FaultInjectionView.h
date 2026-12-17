#pragma once

#include <cstdint>
#include <string>

#include "../../core/AmigaEmulator.h"
#include "../../core/FaultInjection.h"

namespace adm::ui {

// Fault Injection: the bus error ranges and floppy fault rules (core/FaultInjection.h) the
// console's FAULT and MCP's inject_fault arm, from the Debug menu. The rules are listed on top;
// the selected rule's settings are below it, to change it or to add another like it.
class FaultInjectionView
{
public:
    explicit FaultInjectionView(adm::AmigaEmulator* emu) : m_emu(emu) {}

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
    void DrawTable(const core::FaultStatus& status);
    void DrawEditor(const core::FaultStatus& status);
    void Select(const core::FaultStatus& status, bool bus, int index);
    // The editor's rule; false with m_message set when a field does not parse.
    bool BuildBus(core::BusFaultRule& out);
    bool BuildDisk(core::DiskFaultRule& out);
    // Replaces (index >= 0) or appends (index < 0) a rule of the editor's kind.
    void Commit(const core::FaultStatus& status, int index);
    void Remove(const core::FaultStatus& status);

    adm::AmigaEmulator* m_emu = nullptr;
    bool m_isOpen = false;
    bool m_noFocusOnAppearing = false;

    // The selected row: bus or disk, its index; -1 none.
    bool m_selBus = true;
    int m_selIndex = -1;

    // The editor.
    int m_kind = 0; // 0 bus error, 1 floppy
    std::string m_start = "$00BFD000";
    std::string m_last = "$00BFDFFF";
    bool m_read = true, m_write = true, m_fetch = false;
    int m_diskFault = 0; // DiskFaultKind - 1
    float m_ratePct = 100.0f;
    int m_drive = 0; // 0 any, 1-4 DF0-DF3
    bool m_allCyls = true;
    int m_cylLo = 0, m_cylHi = 79;
    int m_side = 0; // 0 either, 1 side 0, 2 side 1
    std::string m_seed = "1";
    std::string m_message;
};

} // namespace adm::ui

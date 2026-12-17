#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "../../core/AmigaEmulator.h"
#include "../../core/ChipChecks.h"
#include "../../core/SmcReport.h"
#include "AddressActions.h"

namespace adm::ui {

// Chipset Checks: two detectors in one list.
//  - UAE's register-access validator (core 1.114.0): byte writes, reads of write-only registers,
//    mirror addresses and the rest.
//  - The self-modifying code detector (core 1.115.0): writes onto code the CPU had run, and
//    writes into the 68000's prefetch.
// Counted findings from both, most frequent first, with the selected one explained below. Each
// detector runs in the core only while switched on - here, from the console (CHIPCHECK ON,
// SMC ON) or over MCP (get_chipset_report / get_smc_report with enable:true).
class ChipChecksView
{
public:
    explicit ChipChecksView(adm::AmigaEmulator* emu);

    void Open() { m_isOpen = true; }
    void Restore()
    {
        m_isOpen = true;
        m_noFocusOnAppearing = true;
    }
    void Close() { m_isOpen = false; }
    bool IsOpen() const { return m_isOpen; }
    bool* GetOpenStatePtr() { return &m_isOpen; }
    void SetAddressContext(const AddressActionContext* ctx) { m_addrCtx = ctx; }

    void Draw();

private:
    // A row of the list: a finding from either detector.
    struct Row
    {
        bool smc = false;
        size_t index = 0; // into m_cc.entries or m_smc.entries
        uint32_t count = 0;
    };
    // What identifies a finding across refreshes, which re-sort the list by count.
    struct Key
    {
        bool valid = false;
        bool smc = false;
        uint8_t kind = 0, source = 0, write = 0;
        uint32_t pc = 0, where = 0; // where: the register, or for DMA the 64 KB block
        bool operator==(const Key&) const = default;
    };

    void Refresh();
    Key KeyOf(const Row& r) const;
    std::string RegName(uint16_t reg) const;
    const std::string& Instruction(uint32_t pc);
    void DrawToolbar(bool coreLoaded, bool ccOk, bool smcOk);
    void DrawTable();
    void DrawDetails(const core::chipcheck::RawEntry& e);
    void DrawDetails(const core::smc::RawEntry& e);
    void DrawPc(const char* id, uint32_t pc, bool code);

    adm::AmigaEmulator* m_emu = nullptr;
    const AddressActionContext* m_addrCtx = nullptr;
    bool m_isOpen = false;
    bool m_noFocusOnAppearing = false;

    core::chipcheck::Report m_cc;
    core::smc::Report m_smc;
    std::vector<Row> m_rows;         // both, most frequent first
    uint64_t m_lastRun = UINT64_MAX; // emulator run count of the last refresh
    int m_kindFilter = 0;            // 0 every kind; 1-11 a register check; 100 + an SMC kind
    int m_selected = -1;             // index into m_rows
    Key m_selKey;                    // re-finds the selection after a refresh

    nlohmann::json m_regs;                              // assets/custom_registers.json
    std::unordered_map<uint32_t, std::string> m_disasm; // per PC, cleared on each refresh
};

} // namespace adm::ui

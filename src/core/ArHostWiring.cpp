#include "ArHostWiring.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

#include <fmt/format.h>

#include "AmigaCustom.h"
#include "AmigaEmulator.h"
#include "BreakpointModel.h"
#include "Constants.h"
#include "EmulatorStateStore.h"
#include "UaeAssembler.h"

namespace adm::core {

void WireArEmulatorHooks(ArHost& host, std::function<adm::AmigaEmulator*()> emulator)
{
    host.supportsProtections = [emulator]() {
        auto* emu = emulator();
        return emu && emu->SupportsProtections();
    };

    host.getCpuState = [emulator](ArCpuState& out) {
        auto* emu = emulator();
        if (!emu)
            return false;
        adm::AmigaEmulator::CpuState st;
        if (!emu->GetCpuState(st))
            return false;
        std::memcpy(out.d, st.d, sizeof(out.d));
        std::memcpy(out.a, st.a, sizeof(out.a));
        out.pc = st.pc;
        out.sr = st.sr;
        return true;
    };
    host.getCpuExtState = [emulator](CpuExtendedState& out) {
        auto* emu = emulator();
        return emu && emu->GetCpuExtState(out);
    };
    host.setCpuRegister = [emulator](const std::string& reg, uint32_t value) {
        auto* emu = emulator();
        if (!emu || !emu->HasDebugCommand())
            return false;
        // UAE matches SR, USP, VBR ... case-sensitively; only D/A/P are case-blind.
        std::string name = reg;
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        std::string out;
        return emu->ExecuteDebugCommand(fmt::format("r {} {:x}", name, value), out);
    };
    host.execUaeCommand = [emulator](const std::string& cmd, std::string& out) {
        auto* emu = emulator();
        if (!emu || !emu->HasDebugCommand())
            return false;
        return emu->ExecuteDebugCommand(cmd, out);
    };

    host.getCopperLc = [emulator](int list, uint32_t& lcAddr) {
        auto* emu = emulator();
        if (!emu)
            return false;
        Custom regs{};
        if (!emu->GetCustomRegisters(regs))
            return false;
        lcAddr = DecodeAmigaPtr((list == 1) ? regs.cop1lc : regs.cop2lc);
        return true;
    };

    host.assembler = std::make_shared<UaeAssembler>(
        [emulator](const std::string& src, uint32_t addr, uint16_t* words, int maxWords) {
            auto* emu = emulator();
            return emu ? emu->Assemble(src, addr, words, maxWords) : -2;
        });

    host.getAppVersion = []() -> std::string { return std::string(constants::AppVersion); };
    host.getCoreVersion = [emulator]() -> std::string {
        auto* emu = emulator();
        return emu ? emu->GetCoreVersion() : std::string();
    };
    host.getFrameCount = [emulator]() -> uint64_t {
        auto* emu = emulator();
        return emu ? emu->GetTotalFrameCount() : 0;
    };

    host.setCpuTrace = [emulator](bool on) {
        if (auto* emu = emulator())
            emu->SetCpuTraceEnabled(on);
    };
    host.isCpuTrace = [emulator]() {
        auto* emu = emulator();
        return emu && emu->IsCpuTraceEnabled();
    };

    // BPL / SPR / PF / DISPLAY. The emulator owns the masks (shared with the Display and
    // Sprites windows and MCP) and re-renders the frame itself when they change.
    host.getDisplayMasks = [emulator]() -> DisplayMasks {
        auto* emu = emulator();
        return emu ? emu->GetDisplayMasks() : DisplayMasks{};
    };
    host.setDisplayMasks = [emulator](const DisplayMasks& masks) {
        if (auto* emu = emulator())
            emu->SetDisplayMasks(masks);
    };
    host.getCustomRegisters = [emulator](Custom& regs) {
        auto* emu = emulator();
        return emu && emu->GetCustomRegisters(regs);
    };

    host.readDiskTrack = [emulator](int drive, int track, uint8_t* buf, int len) {
        auto* emu = emulator();
        if (!emu)
            return -1;
        return emu->ReadDiskTrack(drive, track, buf, len);
    };
    host.writeDiskBytes = [emulator](int drive, uint32_t byteOffset, const uint8_t* data,
                                     uint32_t len) {
        auto* emu = emulator();
        if (!emu)
            return false;
        return emu->WriteDiskBytes(drive, byteOffset, data, len);
    };

    host.armBootblockBreak = [emulator](bool on) {
        if (auto* e = emulator())
            e->ArmBreakOnBootblock(on);
    };
    host.isBootblockArmed = [emulator]() {
        auto* e = emulator();
        return e && e->IsBootblockArmed();
    };
    host.consumeBootblockHit = [emulator]() {
        auto* e = emulator();
        return e && e->ConsumeBootblockHit();
    };
    host.bootblockEntry = [emulator]() -> uint32_t {
        auto* e = emulator();
        return e ? e->BootblockEntry() : 0u;
    };
    host.consumeWatchpointHit = [emulator]() -> std::optional<ArHost::WatchpointHit> {
        auto* e = emulator();
        if (!e)
            return std::nullopt;
        adm::AmigaEmulator::MemwatchHit hit;
        if (!e->GetLastMemwatchHit(hit))
            return std::nullopt;
        ArHost::WatchpointHit out;
        out.pc = hit.pc;
        out.addr = hit.addr;
        out.val = hit.val;
        out.rwi = hit.rwi;
        out.size = hit.size;
        out.accessMask = hit.accessMask;
        return out;
    };

    // Break-on-KPrintF-text: read-clear the matched line so the break banner names it exactly
    // once. (The rule store itself is wired by WireBreakpointHostHooks, shared with MCP.)
    host.consumeKprintfHit = [emulator]() -> std::optional<KprintfHit> {
        auto* e = emulator();
        KprintfHit hit;
        if (e && e->ConsumeKprintfHit(hit))
            return hit;
        return std::nullopt;
    };
    host.consumeExceptionHit = [emulator]() -> std::optional<int> {
        auto* e = emulator();
        if (!e)
            return std::nullopt;
        int vec = -1;
        if (e->ConsumeExceptionHit(vec))
            return vec;
        return std::nullopt;
    };
    host.consumeBeamHit = [emulator]() {
        auto* e = emulator();
        return e && e->ConsumeBeamHit();
    };
    host.consumeDiskHit = [emulator]() -> std::optional<ArHost::DiskBreakHit> {
        auto* e = emulator();
        if (!e)
            return std::nullopt;
        adm::AmigaEmulator::DiskDmaEvent ev{};
        if (!e->ConsumeDiskBreakHit(ev))
            return std::nullopt;
        ArHost::DiskBreakHit h;
        h.isWrite = ev.direction == 3;
        h.drive = ev.drive;
        h.cyl = ev.cyl;
        h.side = ev.side;
        h.pc = ev.pc;
        h.dskpt = ev.dskptStart;
        // The break fires at arm time, before any bytes have moved, so report the
        // programmed length rather than the (still zero) captured payload.
        h.bytes = static_cast<uint32_t>(ev.words) * 2u;
        return h;
    };
}

void WireArBreakpointHooks(ArHost& host, BreakpointModel* bps,
                           std::function<adm::AmigaEmulator*()> emulator)
{
    host.clearAllWatchpoints = [bps]() {
        if (bps) {
            bps->ClearAllByType("Read");
            bps->ClearAllByType("Write");
            bps->ClearAllByType("R+W");
        }
    };
    WireWatchpointHostHooks(host, bps);
    host.ignoreLastWatchHit = [bps](int slot) -> std::optional<uint32_t> {
        return bps ? bps->IgnoreLastWatchHit(slot) : std::nullopt;
    };
    host.clearWatchIgnores = [bps](int slot) { return bps && bps->ClearWatchIgnores(slot); };

    // Break-on-CPU-exception (EB): armed through the model so the mask persists and re-arms.
    host.armExceptionBreak = [bps](uint64_t mask) {
        if (bps)
            bps->SetExceptionMask(mask);
    };
    // Break-on-beam-position (BL).
    host.armBeamBreak = [bps](int vpos, int hpos) {
        if (bps)
            bps->SetBeamBreak(vpos, hpos);
    };
    // Break-on-disk-DMA (BDSK).
    host.armDiskBreak = [bps, emulator](int access, int cyl, int side, int sector, uint32_t addrLo,
                                        uint32_t addrHi) {
        if (!bps)
            return false;
        auto* e = emulator();
        if (e && !e->HasDiskBreak())
            return false; // core predates the disk breakpoint exports
        BreakpointModel::DiskBreak db;
        db.access = access;
        db.cyl = cyl;
        db.side = side;
        db.sector = sector;
        db.addrLo = addrLo;
        db.addrHi = addrHi;
        bps->SetDiskBreak(db);
        return true;
    };
    // Break-on-copper-instruction (BC).
    host.toggleCopperBreakpoint = [bps](uint32_t addr) {
        if (bps)
            bps->ToggleCopperBreakpointAt(addr);
    };
}

void WireArStateStoreHooks(ArHost& host, EmulatorStateStore* states)
{
    if (!states)
        return;
    host.deleteState = [states](const std::string& name) { return states->Remove(name); };
    host.listStates = [states]() {
        std::vector<ArHost::StateEntry> out;
        for (const auto& s : states->List())
            out.push_back({s.name, s.bytes, s.frame, s.persisted, s.created});
        return out;
    };
}

} // namespace adm::core

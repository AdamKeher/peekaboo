#include "HeadlessConsole.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

#include <fmt/format.h>

#include "HeadlessMachine.h"
#include "core/AmigaCustom.h"
#include "core/CdMedia.h"
#include "core/Constants.h"
#include "core/CopperDisassembler.h"
#include "core/EmulatorMemoryAccess.h"
#include "core/EmulatorStateOps.h"
#include "core/HexUtil.h"
#include "core/Logger.h"
#include "core/MemoryAnnotations.h"
#include "core/SegListResolver.h"
#include "core/UaeAssembler.h"

namespace adm::headless {

namespace {

// A scrolling dump (MQ / NQ) is paged by the window's redraw, a screenful at a time. Here it is
// paged to its end at once, up to this many pages (of 32 lines), then cancelled.
constexpr int kMaxScrollPages = 64;

} // namespace

HeadlessConsole::HeadlessConsole(HeadlessMachine* machine, core::EmulatorStateStore* states,
                                 core::MemoryAnnotations* annotations)
    : m_machine(machine), m_states(states), m_annotations(annotations),
      m_disassembler([machine](uint32_t pc, char* mnemo, int mnemoSz, char* hex, int hexSz,
                               uint32_t& nextPc) {
          return machine->GetEmulator()->Disassemble(pc, mnemo, mnemoSz, hex, hexSz, nextPc);
      })
{
    LoadCustomRegisterNames();
    BuildInterpreter();
}

// The names half of ARConsoleView::LoadCustomRegisterNames. The bit-field tables DCHIP prints
// (custom_registers_docs.json) are not loaded.
void HeadlessConsole::LoadCustomRegisterNames()
{
    try {
        std::ifstream f("assets/custom_registers.json");
        if (!f.is_open())
            return;
        m_customRegsDef = nlohmann::json::parse(f, nullptr, false);
        if (!m_customRegsDef.is_object())
            return;
        for (auto it = m_customRegsDef.begin(); it != m_customRegsDef.end(); ++it) {
            if (!it.value().is_object() || !it.value().contains("name") ||
                !it.value()["name"].is_string())
                continue;
            std::string key = it.key();
            if (!key.empty() && key[0] == '$')
                key.erase(0, 1);
            else if (key.size() > 2 && key[0] == '0' && (key[1] == 'x' || key[1] == 'X'))
                key.erase(0, 2);
            auto offset = core::ParseHexAddress(key);
            if (!offset)
                continue;
            uint32_t off = *offset & 0x1FE;
            const auto& v = it.value();
            m_customRegNames[off] = v["name"].get<std::string>();
            if (v.contains("full_name") && v["full_name"].is_string())
                m_customRegDesc[off] = v["full_name"].get<std::string>();
            else if (v.contains("description") && v["description"].is_string())
                m_customRegDesc[off] = v["description"].get<std::string>();
        }
    } catch (...) {
        core::Logger::Warn("Console: failed to parse assets/custom_registers.json — register "
                           "names unavailable");
    }
}

std::string HeadlessConsole::CustomRegisterName(uint32_t offset) const
{
    auto it = m_customRegNames.find(offset & 0x1FE);
    return it != m_customRegNames.end() ? it->second : std::string();
}

std::string HeadlessConsole::CustomRegisterDescription(uint32_t offset) const
{
    auto it = m_customRegDesc.find(offset & 0x1FE);
    return it != m_customRegDesc.end() ? it->second : std::string();
}

// ARConsoleView::BuildInterpreter with the application's windows taken away: every hook here
// reaches the emulator, the machine or a core store, in the words that function uses.
void HeadlessConsole::BuildInterpreter()
{
    core::ArHost host;
    host.annotations = m_annotations;
    auto* machine = m_machine;
    auto emulator = [machine]() -> adm::AmigaEmulator* { return machine->GetEmulator(); };

    // Seglist anchors need the running process's segment bases. Resolved on demand rather
    // than cached: a program that has not loaded yet has no seglist.
    host.getSegments = [this]() -> std::vector<core::AmigaSegment> {
        if (!m_mem.HasRegions())
            return {};
        auto readLong = [this](uint32_t a, bool& ok) { return m_mem.ReadLong(a, &ok); };
        auto readByte = [this](uint32_t a, bool& ok) { return m_mem.ReadByte(a, &ok); };
        return core::SegListResolver::ResolveActiveProcess(readLong, readByte);
    };
    host.supportsProtections = [emulator]() { return emulator()->SupportsProtections(); };

    // Execution control, shared with the MCP host.
    WireMachineHostHooks(host, machine);

    host.getCpuState = [emulator](core::ArCpuState& out) {
        adm::AmigaEmulator::CpuState st;
        if (!emulator()->GetCpuState(st))
            return false;
        memcpy(out.d, st.d, sizeof(out.d));
        memcpy(out.a, st.a, sizeof(out.a));
        out.pc = st.pc;
        out.sr = st.sr;
        return true;
    };
    host.getCpuExtState = [emulator](core::CpuExtendedState& out) {
        return emulator()->GetCpuExtState(out);
    };
    host.setCpuRegister = [emulator](const std::string& reg, uint32_t value) {
        auto* emu = emulator();
        if (!emu->HasDebugCommand())
            return false;
        // UAE matches SR, USP, VBR ... case-sensitively; only D/A/P are case-blind.
        std::string name = reg;
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        std::string out;
        return emu->ExecuteDebugCommand(fmt::format("r {} {:x}", name, value), out);
    };
    host.disassembleOne = [this](uint32_t addr, core::Disassembler::Line& out) {
        return m_disassembler.DisassembleOne(addr, out);
    };
    host.execUaeCommand = [emulator](const std::string& cmd, std::string& out) {
        auto* emu = emulator();
        if (!emu->HasDebugCommand())
            return false;
        return emu->ExecuteDebugCommand(cmd, out);
    };

    host.getCopperLc = [emulator](int list, uint32_t& lcAddr) {
        core::Custom regs{};
        if (!emulator()->GetCustomRegisters(regs))
            return false;
        lcAddr = core::DecodeAmigaPtr((list == 1) ? regs.cop1lc : regs.cop2lc);
        return true;
    };
    host.disasmCopperIns = [this](uint16_t w1, uint16_t w2) {
        auto ins = core::CopperDisassembler::Disassemble(w1, w2, m_customRegsDef);
        if (ins.details.empty())
            return ins.name;
        return ins.name + " " + ins.details;
    };
    host.customRegName = [this](uint32_t offset) { return CustomRegisterName(offset); };
    host.customRegDesc = [this](uint32_t offset) { return CustomRegisterDescription(offset); };

    host.loadDocument = [machine](const std::string& path, bool /*force*/) -> bool {
        std::string error;
        if (machine->LoadDocument(path, error))
            return true;
        core::Logger::Error("Console: {}", error);
        return false;
    };
    host.getOpenDocuments = [machine]() -> std::vector<std::string> {
        if (!machine->HasDocument())
            return {};
        return {machine->DocumentPath()};
    };
    host.runDocumentByIndex = [machine](int idx) {
        if (idx == 0 && machine->HasDocument())
            machine->Start();
    };

    // Whole-machine snapshots: the store the save_state / load_state MCP tools use, through the
    // same checks (EmulatorStateOps).
    host.saveState = [this, machine](const std::string& name, bool persist,
                                     std::string& outWarning) -> std::string {
        const auto r = core::SaveEmulatorState(*machine->GetEmulator(), *m_states, name,
                                               machine->DocumentPath(), persist);
        outWarning = r.warning;
        return r.error;
    };
    host.loadState = [this, machine](const std::string& name) -> std::string {
        const auto r = core::LoadEmulatorState(*machine->GetEmulator(), *m_states, name,
                                               machine->DocumentPath());
        return r.ok ? std::string{} : r.error;
    };
    host.deleteState = [this](const std::string& name) { return m_states->Remove(name); };
    host.listStates = [this]() {
        std::vector<core::ArHost::StateEntry> out;
        for (const auto& s : m_states->List())
            out.push_back({s.name, s.bytes, s.frame, s.persisted, s.created});
        return out;
    };

    host.resetEmulator = [machine]() {
        if (machine->IsRunning())
            machine->Reset();
    };
    host.toggleTurbo = [machine]() { machine->ToggleTurbo(); };
    host.isTurbo = [machine]() { return machine->IsTurbo(); };

    host.getModelId = [emulator]() -> std::string {
        return adm::GetAmigaModelInfo(emulator()->GetCurrentModel()).id;
    };
    host.listModels = [emulator]() {
        std::vector<core::ArHost::ModelInfo> models;
        for (const auto& info : adm::GetAllAmigaModels()) {
            core::ArHost::ModelInfo model;
            model.id = info.id;
            model.name = info.displayName;
            model.unavailableReason = core::MachineRoms::MissingRoms(
                info.id, std::filesystem::u8path(emulator()->GetSystemDirectory()));
            model.available = model.unavailableReason.empty();
            models.push_back(std::move(model));
        }
        return models;
    };
    host.selectModel = [machine](const std::string& id, std::string& error) {
        if (machine->SelectModel(id))
            return true;
        error = "unknown machine";
        return false;
    };

    host.assembler = std::make_shared<core::UaeAssembler>(
        [emulator](const std::string& src, uint32_t addr, uint16_t* words, int maxWords) {
            return emulator()->Assemble(src, addr, words, maxWords);
        });

    host.getAppVersion = []() -> std::string {
        return std::string(adm::core::constants::AppVersion);
    };
    host.getCoreVersion = [emulator]() -> std::string { return emulator()->GetCoreVersion(); };

    host.setCpuTrace = [emulator](bool on) { emulator()->SetCpuTraceEnabled(on); };
    host.isCpuTrace = [emulator]() { return emulator()->IsCpuTraceEnabled(); };

    // BPL / SPR / PF / DISPLAY. The emulator owns the masks (shared with MCP) and re-renders
    // the frame itself when they change.
    host.getDisplayMasks = [emulator]() { return emulator()->GetDisplayMasks(); };
    host.setDisplayMasks = [emulator](const core::DisplayMasks& masks) {
        emulator()->SetDisplayMasks(masks);
    };
    host.getCustomRegisters = [emulator](core::Custom& regs) {
        return emulator()->GetCustomRegisters(regs);
    };

    host.readDiskTrack = [emulator](int drive, int track, uint8_t* buf, int len) {
        return emulator()->ReadDiskTrack(drive, track, buf, len);
    };
    host.writeDiskBytes = [emulator](int drive, uint32_t byteOffset, const uint8_t* data,
                                     uint32_t len) {
        return emulator()->WriteDiskBytes(drive, byteOffset, data, len);
    };

    host.armBootblockBreak = [emulator](bool on) { emulator()->ArmBreakOnBootblock(on); };
    host.isBootblockArmed = [emulator]() { return emulator()->IsBootblockArmed(); };
    host.consumeBootblockHit = [emulator]() { return emulator()->ConsumeBootblockHit(); };
    host.bootblockEntry = [emulator]() -> uint32_t { return emulator()->BootblockEntry(); };
    host.consumeWatchpointHit = [emulator]() -> std::optional<core::ArHost::WatchpointHit> {
        adm::AmigaEmulator::MemwatchHit hit;
        if (!emulator()->GetLastMemwatchHit(hit))
            return std::nullopt;
        core::ArHost::WatchpointHit out;
        out.pc = hit.pc;
        out.addr = hit.addr;
        out.val = hit.val;
        out.rwi = hit.rwi;
        out.size = hit.size;
        out.accessMask = hit.accessMask;
        return out;
    };
    // Break-on-KPrintF-text: read-clear the matched line so the break banner names it exactly
    // once. (The rule store itself is wired by WireMachineHostHooks, shared with MCP.)
    host.consumeKprintfHit = [emulator]() -> std::optional<core::KprintfHit> {
        core::KprintfHit hit;
        if (emulator()->ConsumeKprintfHit(hit))
            return hit;
        return std::nullopt;
    };
    host.consumeExceptionHit = [emulator]() -> std::optional<int> {
        int vec = -1;
        if (emulator()->ConsumeExceptionHit(vec))
            return vec;
        return std::nullopt;
    };
    host.consumeBeamHit = [emulator]() { return emulator()->ConsumeBeamHit(); };

    m_interp = std::make_unique<core::ArCommandInterpreter>(&m_mem, std::move(host));
    m_interp->emitLine = [this](const core::ArLine& line) {
        if (!m_captureSink)
            return;
        if (!m_captureSink->empty())
            *m_captureSink += '\n';
        *m_captureSink += line.text;
    };
    // CLS / CLEAR: there is no screen to clear.
    m_interp->clearScreen = []() {};
}

void HeadlessConsole::RefreshMemoryRegions()
{
    if (!m_machine->IsRunning()) {
        m_mem.SetRegions({});
        return;
    }
    core::BuildEmulatorMemoryAccess(m_mem, m_machine->GetEmulator());
}

std::string HeadlessConsole::RunCommandCapture(const std::string& cmd)
{
    RefreshMemoryRegions();

    std::string captured;
    m_captureSink = &captured;
    // The window refreshes the line being executed in place, and a captured run does not
    // return that line; nor does this one.
    m_interp->rewriteLine = [](const core::ArLine&) {};
    try {
        m_interp->ExecuteLine(cmd);
        for (int page = 0; m_interp->IsScrolling() && page < kMaxScrollPages; ++page)
            m_interp->Tick();
        if (m_interp->IsScrolling())
            m_interp->CancelInteractive();
    } catch (const std::exception& e) {
        // a backstop: a command that throws costs that command, not the process
        m_interp->emitLine(core::ArLine(std::string("Error: ") + e.what(), core::ArColor::Error));
    }
    m_interp->rewriteLine = nullptr;
    m_captureSink = nullptr;
    return captured;
}

void HeadlessConsole::OnDebugBreak()
{
    RefreshMemoryRegions();
    m_interp->OnDebugBreak();
}

} // namespace adm::headless

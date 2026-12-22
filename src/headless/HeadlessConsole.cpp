#include "HeadlessConsole.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <utility>

#include <fmt/format.h>

#include "HeadlessHost.h"
#include "core/ArHostWiring.h"
#include "core/CdMedia.h"
#include "core/CopperDisassembler.h"
#include "core/EmulatorMemoryAccess.h"
#include "core/HexUtil.h"
#include "core/Logger.h"
#include "core/MemoryAnnotations.h"
#include "core/SegListResolver.h"

namespace adm::headless {

namespace {

// A scrolling dump (MQ / NQ) is paged by the window's redraw, a screenful at a time. Here it is
// paged to its end at once, up to this many pages (of 32 lines), then cancelled.
constexpr int kMaxScrollPages = 64;

} // namespace

HeadlessConsole::HeadlessConsole(HeadlessHost* headless, core::MemoryAnnotations* annotations,
                                 DocumentLoader loadDocument)
    : m_headless(headless), m_annotations(annotations), m_loadDocument(std::move(loadDocument)),
      m_disassembler([headless](uint32_t pc, char* mnemo, int mnemoSz, char* hex, int hexSz,
                                uint32_t& nextPc) {
          return headless->Machine().Emulator().Disassemble(pc, mnemo, mnemoSz, hex, hexSz, nextPc);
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
    auto* headless = m_headless;
    auto* machine = &headless->Machine();
    auto emulator = [machine]() -> adm::AmigaEmulator* { return &machine->Emulator(); };

    // Seglist anchors need the running process's segment bases. Resolved on demand rather
    // than cached: a program that has not loaded yet has no seglist.
    host.getSegments = [this]() -> std::vector<core::AmigaSegment> {
        if (!m_mem.HasRegions())
            return {};
        auto readLong = [this](uint32_t a, bool& ok) { return m_mem.ReadLong(a, &ok); };
        auto readByte = [this](uint32_t a, bool& ok) { return m_mem.ReadByte(a, &ok); };
        return core::SegListResolver::ResolveActiveProcess(readLong, readByte);
    };

    // Execution control and breakpoints, shared with the MCP host; and the hooks that reach
    // nothing but the emulator, shared with the application's console window.
    WireHeadlessHostHooks(host, *headless);
    core::WireArEmulatorHooks(host, emulator);
    core::WireArBreakpointHooks(host, &machine->Breakpoints(), emulator);
    host.catches = [machine]() { return &machine->Catches(); };
    // A console command can change the core's breakpoints behind the model's back ("f", "w"):
    // re-read them, as the application's Breakpoints window does after every command.
    host.onStateChanged = [machine]() { machine->Breakpoints().MarkNeedsRefresh(); };

    host.disassembleOne = [this](uint32_t addr, core::Disassembler::Line& out) {
        return m_disassembler.DisassembleOne(addr, out);
    };
    host.disasmCopperIns = [this](uint16_t w1, uint16_t w2) {
        auto ins = core::CopperDisassembler::Disassemble(w1, w2, m_customRegsDef);
        if (ins.details.empty())
            return ins.name;
        return ins.name + " " + ins.details;
    };
    host.customRegName = [this](uint32_t offset) { return CustomRegisterName(offset); };
    // Each looks at m_ripHost when the command runs (SetRipHost comes after construction).
    host.rip.service = [this]() -> core::RipToolsService* {
        return m_ripHost.service ? m_ripHost.service() : nullptr;
    };
    host.rip.listDisk = [this](core::ArDiskListing& out, std::string& error) {
        if (!m_ripHost.listDisk) {
            error = "No disk document is open";
            return false;
        }
        return m_ripHost.listDisk(out, error);
    };
    host.rip.readDiskFile = [this](const std::string& path, std::vector<uint8_t>& out,
                                   std::string& error) {
        if (!m_ripHost.readDiskFile) {
            error = "No disk document is open";
            return false;
        }
        return m_ripHost.readDiskFile(path, out, error);
    };
    host.rip.readDiskImage = [this](std::vector<uint8_t>& out, std::string& error) {
        if (!m_ripHost.readDiskImage) {
            error = "No disk image is open";
            return false;
        }
        return m_ripHost.readDiskImage(out, error);
    };
    host.customRegDesc = [this](uint32_t offset) { return CustomRegisterDescription(offset); };

    // The one load path: a .uss is a machine to restore, and the disk tools, the debug info and
    // the Exocet pack follow the document, as after the load_document tool.
    host.loadDocument = [this](const std::string& path, bool /*force*/) -> bool {
        std::string error = "no document loader";
        if (m_loadDocument && m_loadDocument(path, error))
            return true;
        core::Logger::Error("Console: {}", error);
        return false;
    };
    host.getOpenDocuments = [headless]() -> std::vector<std::string> {
        if (!headless->HasDocument())
            return {};
        return {headless->DocumentPath()};
    };
    host.runDocumentByIndex = [headless](int idx) {
        if (idx == 0 && headless->HasDocument())
            headless->Start();
    };

    // Whole-machine snapshots: saving and restoring are the machine's and came with
    // WireHeadlessHostHooks; listing and deleting are on its store, the one the save_state /
    // load_state MCP tools use.
    core::WireArStateStoreHooks(host, &machine->States());

    host.resetEmulator = [machine]() {
        if (machine->IsRunning())
            machine->Reset();
    };
    host.toggleTurbo = [machine]() { machine->Run().ToggleTurbo(); };
    host.isTurbo = [machine]() { return machine->Run().IsTurbo(); };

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
    host.selectModel = [headless](const std::string& id, std::string& error) {
        if (headless->SelectModel(id))
            return true;
        error = "unknown machine";
        return false;
    };

    m_interp = std::make_unique<core::ArCommandInterpreter>(&m_mem, std::move(host));
    m_interp->emitLine = [this](const core::ArLine& line) {
        if (!m_captureSink) {
            // A tool job's lines, after the command that started it returned.
            if (m_collectLate) {
                if (!m_lateOutput.empty())
                    m_lateOutput += '\n';
                m_lateOutput += line.text;
            }
            return;
        }
        if (!m_captureSink->empty())
            *m_captureSink += '\n';
        *m_captureSink += line.text;
    };
    // CLS / CLEAR: there is no screen to clear.
    m_interp->clearScreen = []() {};
}

void HeadlessConsole::RefreshMemoryRegions()
{
    if (!m_headless->Machine().IsRunning()) {
        m_mem.SetRegions({});
        return;
    }
    core::BuildEmulatorMemoryAccess(m_mem, &m_headless->Machine().Emulator());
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
    m_lateOutput.clear();
    m_collectLate = ToolJobsPending();
    return captured;
}

std::string HeadlessConsole::TakeLateOutput()
{
    m_collectLate = false;
    return std::exchange(m_lateOutput, std::string());
}

void HeadlessConsole::OnDebugBreak()
{
    RefreshMemoryRegions();
    m_interp->OnDebugBreak();
}

} // namespace adm::headless

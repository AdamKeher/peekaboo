#include "CompiledProgram.h"
#include <algorithm>
#include <iterator>

#include <filesystem>
#include <fstream>
#include <vector>

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"
#include "DebugFrame.h"
#include "DebugInline.h"
#include "DebugLines.h"
#include "DebugSymbols.h"
#include "DebugVariables.h"
#include "EmulatorMemoryAccess.h"
#include "HunkDebugInfo.h"
#include "Logger.h"
#include "PeekabooHttpServer.h"
#include "SegListResolver.h"

namespace adm::core {

namespace {

} // namespace

// The DWARF readers are held by unique_ptr to forward-declared types, so both of these have to
// be defined where those types are complete.
CompiledProgram::CompiledProgram() = default;
CompiledProgram::~CompiledProgram() = default;

void CompiledProgram::Init(Ops ops, PeekabooHttpServer* httpServer)
{
    m_ops = std::move(ops);
    m_httpServer = httpServer;
}

void CompiledProgram::ClearDebugInfo()
{
    ++m_debugEpoch;
    m_debugSymbols.reset();
    m_debugLines.reset();
    m_debugInline.reset();
    m_debugFrame.reset();
    m_debugVariables.reset();
}

void CompiledProgram::BeginWaitForLoad(uint64_t generation)
{
    m_awaitingLoad = true;
    m_loaded = false;
    m_generation = generation;
}

ActiveDebugInfo CompiledProgram::Resolve(const ActiveDebugInfo& docFallback) const
{
    ActiveDebugInfo info;
    info.symbols = m_debugSymbols.get();
    info.lines = m_debugLines.get();
    info.inlines = m_debugInline.get();
    info.frames = m_debugFrame.get();
    info.variables = m_debugVariables.get();
    // Exactly the original condition: the document only wins when it actually has symbols, so a
    // compiled target with line info but no symbol table still gets its line info used.
    if (!info.symbols && docFallback.symbols)
        return docFallback;
    return info;
}
void CompiledProgram::PublishRunState()
{
    core::PeekabooRunState state;
    state.sectionMap = m_hunkMap.IsLoaded();
    state.droppedBreakpoints = m_droppedBreakpoints;
    state.paused = m_ops.isPaused && m_ops.isPaused();
    state.running = m_ops.isRunning && m_ops.isRunning();

    // Walking the seglist costs a handful of emulated-memory reads, so only do it while someone
    // is waiting for the answer, and only every few frames. Once found it stays found: the
    // seglist does not move until the next program is loaded, which re-arms the wait.
    if (m_awaitingLoad && (++m_frameCounter % 10) == 0) {
        std::string err;
        if (RelocateHunkMap(err)) {
            m_loaded = true;
            m_awaitingLoad = false;
            m_lastError.clear();
        } else if (err != m_lastError) {
            // Say why, once per distinct reason. Discarding this string made a stuck wait
            // indistinguishable from a slow boot: the VS Code adapter sits in
            // waitForProgramLoaded printing "still booting" for its full three minutes and
            // never attaches, while the one message naming the cause was computed here and
            // thrown away ten times a second.
            m_lastError = err;
            Logger::Warn("Peekaboo run: program not located yet - {}", err);
        }
    }
    state.programLoaded = m_loaded;
    state.generation = m_generation;
    state.segments = m_loaded ? static_cast<int>(m_hunkMap.Sections().size()) : 0;
    if (m_httpServer)
        m_httpServer->PublishRunState(state);
}

bool CompiledProgram::RelocateHunkMap(std::string& outError)
{
    if (!m_hunkMap.IsLoaded()) {
        outError = "no section map has been built";
        return false;
    }
    auto* emu = Emu();
    if (!emu) {
        outError = "no emulator";
        return false;
    }

    // Same seglist walk the profiler uses: ExecBase -> ThisTask -> pr_CLI -> cli_Module, then
    // the BPTR chain. No core hook needed.
    core::ArMemoryAccess mem;
    // Rebuilt per call — cheap, and staying fresh across bank reallocation (reset/model change)
    // is the point. Same pattern as McpToolHandler's RefreshMem.
    BuildEmulatorMemoryAccess(mem, emu);
    auto readLong = [&mem](uint32_t addr, bool& ok) { return mem.ReadLong(addr, &ok); };
    auto readByte = [&mem](uint32_t addr, bool& ok) { return mem.ReadByte(addr, &ok); };

    const auto segments = core::SegListResolver::ResolveActiveProcess(readLong, readByte);
    if (segments.empty()) {
        outError = "no AmigaDOS process seglist found (is the program running?)";
        return false;
    }
    return m_hunkMap.Relocate(segments, outError);
}

bool CompiledProgram::AttachSymbols(const std::string& elfPath,
                                    const std::map<std::string, uint32_t>& given,
                                    const std::vector<MemorySpan>& memory,
                                    std::vector<AttachedSection>& sections, std::string& outError)
{
    sections.clear();
    std::vector<uint8_t> elf;
    {
        std::ifstream in(std::filesystem::u8path(elfPath), std::ios::binary);
        elf.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (elf.empty()) {
        outError = "cannot read " + elfPath;
        return false;
    }
    std::vector<ElfSectionBytes> elfSections;
    if (!ReadElfSectionBytes(elf, elfSections, outError))
        return false;
    // Whatever the ELF carries: an assembler program may have a line table and no function
    // symbols, and that is still worth having.
    auto symbols = std::make_unique<core::DebugSymbols>();
    auto lines = std::make_unique<core::DebugLines>();
    const bool haveSymbols = symbols->LoadFromElf(elfPath);
    const bool haveLines = lines->LoadFromElf(elfPath);
    if (!haveSymbols && !haveLines) {
        outError = "no function symbols and no line table in " + elfPath;
        return false;
    }

    ++m_debugEpoch;
    m_debugSymbols = haveSymbols ? std::move(symbols) : nullptr;
    m_debugLines = haveLines ? std::move(lines) : nullptr;
    m_debugInline.reset();
    m_debugFrame.reset();
    m_debugVariables.reset();
    if (auto inlines = std::make_unique<core::DebugInline>(); inlines->LoadFromElf(elfPath))
        m_debugInline = std::move(inlines);
    if (auto frames = std::make_unique<core::DebugFrame>(); frames->LoadFromElf(elfPath))
        m_debugFrame = std::move(frames);
    if (auto vars = std::make_unique<core::DebugVariables>(); vars->LoadFromElf(elfPath))
        m_debugVariables = std::move(vars);
    // Not a compile-and-run: nothing is waiting for a seglist that will never come.
    m_awaitingLoad = false;

    std::vector<MappedSection> mapped;
    for (const auto& s : elfSections) {
        MappedSection m;
        m.name = s.name;
        m.linkAddr = s.linkAddr;
        m.size = s.size;
        m.bss = s.bss;
        m.chip = s.name.find("MEMF_CHIP") != std::string::npos;
        mapped.push_back(std::move(m));
    }
    m_hunkMap.SetSections(std::move(mapped));

    bool firstText = true, firstData = true, firstBss = true;
    for (size_t i = 0; i < elfSections.size(); ++i) {
        const ElfSectionBytes& s = elfSections[i];
        AttachedSection a{s.name, s.linkAddr, s.size};
        // The kind keys name the first section of each kind only; the rest go by name.
        std::string kind;
        if (s.exec && firstText) {
            kind = "text";
            firstText = false;
        } else if (s.bss && firstBss) {
            kind = "bss";
            firstBss = false;
        } else if (!s.exec && !s.bss && firstData) {
            kind = "data";
            firstData = false;
        }
        auto it = given.find(s.name);
        if (it == given.end() && !kind.empty())
            it = given.find(kind);
        if (it != given.end()) {
            a.placed = true;
            a.runtimeBase = it->second;
            a.how = "given";
        } else if (s.bss) {
            a.how = "not placed: a bss section has no bytes to find - pass its address";
        } else {
            const auto hits = FindSectionImage(s, memory);
            if (hits.size() == 1) {
                a.placed = true;
                a.runtimeBase = hits.front();
                a.how = "found";
            } else if (hits.empty()) {
                a.how = "not placed: its bytes are not in memory (not loaded yet, or packed)";
            } else {
                a.how = "not placed: its bytes are in " + std::to_string(hits.size()) +
                        " places - pass its address";
            }
        }
        if (a.placed)
            m_hunkMap.Place(i, a.runtimeBase);
        sections.push_back(std::move(a));
    }
    Logger::Info("Debugger: attached {} ({} symbols) to {} of {} sections", elfPath,
                 m_debugSymbols ? m_debugSymbols->FunctionCount() : 0,
                 std::count_if(sections.begin(), sections.end(),
                               [](const AttachedSection& a) { return a.placed; }),
                 sections.size());
    return true;
}

std::string CompiledProgram::PlaceGuestSection(int kind, int ordinal, uint32_t base)
{
    const auto& sections = m_hunkMap.Sections();
    auto kindOf = [](const MappedSection& s) {
        if (s.bss)
            return 2;
        return s.name.rfind(".text", 0) == 0 ? 0 : 1;
    };
    std::vector<size_t> matching;
    for (size_t i = 0; i < sections.size(); ++i)
        if (kindOf(sections[i]) == kind)
            matching.push_back(i);
    if (matching.empty() || ordinal < 0)
        return {};
    const size_t index = matching[static_cast<size_t>(ordinal) % matching.size()];
    m_hunkMap.Place(index, base);
    // The views cache what they computed from the old addresses.
    ++m_debugEpoch;
    return sections[index].name;
}

bool CompiledProgram::LoadHunkDebugInfo(std::span<const uint8_t> exe,
                                        const std::vector<uint32_t>& placed, std::string& summary)
{
    core::HunkDebugInfo info;
    if (!core::ReadHunkDebugInfo(exe, info, summary))
        return false;
    auto symbols = std::make_unique<core::DebugSymbols>();
    auto lines = std::make_unique<core::DebugLines>();
    std::vector<MappedSection> sections;
    if (!core::BuildHunkDebugReaders(info, *symbols, *lines, sections)) {
        summary = info.otherDebugBlocks
                      ? fmt::format("no labels and no LINE or stabs debug info ({} debug "
                                    "block(s) in another format)",
                                    info.otherDebugBlocks)
                      : "no labels and no LINE or stabs debug info";
        return false;
    }
    summary = fmt::format("hunk debug info{}: {} line rows in {} file(s), {} label(s), {} hunk(s)",
                          info.stabsBlocks ? " (stabs)" : "", lines->RowCount(),
                          lines->Files().size(), symbols->AllSymbols().size(), sections.size());

    ++m_debugEpoch;
    // The symbol reader stays even when it is empty: the debugger views are only handed a
    // context that has one.
    m_debugSymbols = std::move(symbols);
    m_debugLines = lines->IsLoaded() ? std::move(lines) : nullptr;
    m_debugInline.reset();
    m_debugFrame.reset();
    m_debugVariables.reset();
    m_hunkMap.SetSections(std::move(sections));
    for (size_t i = 0; i < placed.size(); ++i)
        m_hunkMap.Place(i, placed[i]);
    if (!placed.empty())
        m_awaitingLoad = false; // laid out by hand: no seglist is coming
    return true;
}

void CompiledProgram::LoadDebugInfo(const std::string& programPath)
{
    ++m_debugEpoch;
    m_debugSymbols.reset();
    m_debugLines.reset();
    m_debugInline.reset();
    m_debugFrame.reset();
    m_debugVariables.reset();
    m_hunkMap.Clear();

    auto elfPath = core::DebugSymbols::FindSiblingElf(programPath);
    if (!elfPath) {
        // An assembler program built straight to a hunk executable has no .elf, but it may
        // carry its own labels and LINE debug blocks.
        std::ifstream in(std::filesystem::u8path(programPath), std::ios::binary);
        const std::vector<uint8_t> exe((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
        std::string summary;
        if (LoadHunkDebugInfo(exe, {}, summary))
            Logger::Info("Debugger: {} from {}", summary, programPath);
        else
            Logger::Info("Debugger: no sibling ELF, and no hunk debug info in {} ({})", programPath,
                         summary);
        return;
    }

    // Pair ELF sections with the hunks elf2hunk produced. Relocation happens later, once the
    // program is actually loaded and the seglist can be walked.
    std::string hunkErr;
    if (m_hunkMap.Build(*elfPath, programPath, hunkErr)) {
        Logger::Info("Debugger: mapped {} ELF sections to hunks", m_hunkMap.Sections().size());
    } else {
        // Not fatal: symbols and line info still work, only GDB relocation is unavailable.
        Logger::Warn("Debugger: could not map ELF sections to hunks - {}", hunkErr);
    }

    auto symbols = std::make_unique<core::DebugSymbols>();
    if (!symbols->LoadFromElf(*elfPath)) {
        Logger::Warn("Debugger: found sibling .elf but could not parse its symbol table: {}",
                     *elfPath);
        return;
    }
    Logger::Info("Debugger: loaded {} debug function symbols from sibling ELF: {}",
                 symbols->FunctionCount(), *elfPath);
    m_debugSymbols = std::move(symbols);

    auto lines = std::make_unique<core::DebugLines>();
    if (lines->LoadFromElf(*elfPath)) {
        Logger::Info("Debugger: loaded {} source line rows from {}", lines->RowCount(), *elfPath);
        m_debugLines = std::move(lines);
    }

    auto inlines = std::make_unique<core::DebugInline>();
    if (inlines->LoadFromElf(*elfPath)) {
        Logger::Info("Debugger: loaded {} inline scopes from {}", inlines->ScopeCount(), *elfPath);
        m_debugInline = std::move(inlines);
    }

    auto frames = std::make_unique<core::DebugFrame>();
    if (frames->LoadFromElf(*elfPath)) {
        Logger::Info("Debugger: loaded {} call-frame descriptions from {}", frames->FdeCount(),
                     *elfPath);
        m_debugFrame = std::move(frames);
    }

    auto vars = std::make_unique<core::DebugVariables>();
    if (vars->LoadFromElf(*elfPath)) {
        Logger::Info("Debugger: loaded {} debug info entries ({} globals) from {}",
                     vars->DieCount(), vars->GlobalCount(), *elfPath);
        m_debugVariables = std::move(vars);
    }
}

bool CompiledProgram::RunViaBootableAdf(const std::string& programPath, std::string& outError)
{
    std::ifstream stream(programPath, std::ios::binary | std::ios::ate);
    if (!stream) {
        outError = "unable to open compiled executable";
        return false;
    }
    const std::streamsize size = stream.tellg();
    if (size < 4) {
        outError = "compiled executable is too small";
        return false;
    }
    stream.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), size)) {
        outError = "unable to read compiled executable";
        return false;
    }
    if (bytes[0] != 0x00 || bytes[1] != 0x00 || bytes[2] != 0x03 || bytes[3] != 0xF3) {
        outError = "compiled executable does not begin with HUNK_HEADER";
        return false;
    }
    if (!m_ops.runExecutable) {
        outError = "nothing here can boot an executable";
        return false;
    }
    return m_ops.runExecutable(bytes, std::filesystem::path(programPath).filename().string(),
                               outError);
}

} // namespace adm::core

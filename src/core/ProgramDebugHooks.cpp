// The program-level MCP tools - symbols, source lines, line coverage - over the compiled program
// and the debug readers in force. Lifted from the application (ApplicationDebugServers.cpp) so
// peekaboo-headless answers them with the same code.
#include "ProgramDebugHooks.h"

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"
#include "CpuTraceHistory.h"
#include "DebugInline.h"
#include "DebugLines.h"
#include "DebugSymbols.h"
#include "EmulatorMemoryAccess.h"
#include "LineCoverage.h"
#include "Logger.h"
#include "McpToolHandler.h"
#include "ProfileExport.h"
#include "SegListResolver.h"

namespace adm::core {

namespace {

const char* LineStatusName(LineLookupStatus status)
{
    switch (status) {
        case LineLookupStatus::Exact:
            return "exact";
        case LineLookupStatus::MovedForward:
            return "moved";
        case LineLookupStatus::NoCode:
            return "none";
        case LineLookupStatus::FileUnknown:
            return "file_unknown";
        case LineLookupStatus::FileNotCovered:
            return "file_not_covered";
    }
    return "none";
}

// Coverage and source lines are meaningless without runtime addresses, and requiring the caller
// to have run `monitor sections` first would make them fail for no reason a user could see.
// Failure is fine and reported downstream as "not relocated".
void RelocateIfNeeded(CompiledProgram& program)
{
    if (!program.HunkMap().IsRelocated()) {
        std::string ignored;
        program.RelocateHunkMap(ignored);
    }
}

} // namespace

SourceDebugContext BuildSourceDebugContext(const ActiveDebugInfo& info,
                                           const CompiledProgram& program,
                                           AmigaEmulator* runningEmulator)
{
    SourceDebugContext ctx;
    // Without a symbol table there is nothing to hand the views (line info alone is not pushed).
    if (!info.symbols)
        return ctx;
    ctx.symbols = info.symbols;
    ctx.lines = info.lines;
    ctx.inlines = info.inlines;
    ctx.frames = info.frames;
    ctx.variables = info.variables;
    // Only offer the hunk map once it has been relocated; before that its link->runtime answers
    // would be the ELF's own addresses, not this run's.
    ctx.hunkMap = program.HunkMap().IsRelocated() ? &program.HunkMap() : nullptr;
    // Recover the running program's load base by walking the AmigaDOS seglist. Needs a machine;
    // without one the views get the readers and no segments.
    if (runningEmulator) {
        const auto regions = runningEmulator->GetMemoryRegions();
        auto readLong = [&regions](uint32_t addr, bool& ok) -> uint32_t {
            for (const auto& r : regions) {
                if (r.hostPtr && addr >= r.amigaAddr &&
                    static_cast<uint64_t>(addr) + 4 <= r.amigaAddr + r.size) {
                    const uint8_t* p = r.hostPtr + (addr - r.amigaAddr);
                    return (static_cast<uint32_t>(p[0]) << 24) |
                           (static_cast<uint32_t>(p[1]) << 16) |
                           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
                }
            }
            ok = false;
            return 0;
        };
        auto readByte = [&regions](uint32_t addr, bool& ok) -> uint8_t {
            for (const auto& r : regions) {
                if (r.hostPtr && addr >= r.amigaAddr && addr < r.amigaAddr + r.size)
                    return r.hostPtr[addr - r.amigaAddr];
            }
            ok = false;
            return 0;
        };
        ctx.segments = SegListResolver::ResolveActiveProcess(readLong, readByte);
    }
    return ctx;
}

void WireProgramDebugHostHooks(McpHost& host, ProgramDebugSources src)
{
    CompiledProgram* program = src.program;
    auto debugInfo = src.debugInfo;
    auto emulator = src.emulator;
    CpuTraceHistory* history = src.history;
    auto placedContext = src.placedContext;

    host.attachSymbols = [program, debugInfo, emulator](
                             const std::string& elf,
                             const std::map<std::string, uint32_t>& given) -> nlohmann::json {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        std::vector<MemorySpan> memory;
        if (emu && emu->IsGameLoaded())
            for (const auto& r : emu->GetMemoryRegions())
                if (r.hostPtr && r.writable)
                    memory.push_back({r.amigaAddr, r.hostPtr, r.size});
        std::vector<CompiledProgram::AttachedSection> sections;
        std::string error;
        if (!program->AttachSymbols(elf, given, memory, sections, error))
            return {{"error", error}};
        nlohmann::json list = nlohmann::json::array();
        int placed = 0;
        for (const auto& s : sections) {
            nlohmann::json j{{"name", s.name},
                             {"linkAddr", fmt::format("${:08X}", s.linkAddr)},
                             {"size", s.size},
                             {"how", s.how}};
            if (s.placed) {
                j["runtimeBase"] = fmt::format("${:08X}", s.runtimeBase);
                ++placed;
            }
            list.push_back(std::move(j));
        }
        const auto info = debugInfo();
        nlohmann::json r{{"ok", placed > 0},
                         {"elf", elf},
                         {"functions", info.symbols ? info.symbols->FunctionCount() : 0},
                         {"lineTable", info.lines != nullptr},
                         {"callFrames", info.frames != nullptr},
                         {"placed", placed},
                         {"sections", list}};
        if (placed == 0)
            r["hint"] = "no section was placed: pass text (and data/bss) addresses, or run the "
                        "program first so its bytes are in memory";
        return r;
    };

    host.resolveSymbol = [debugInfo](uint32_t linkAddr, std::string& name, uint32_t& base,
                                     uint32_t& size) {
        const DebugSymbols* syms = debugInfo().symbols;
        if (!syms)
            return false;
        const auto* fn = syms->ResolvePc(linkAddr);
        if (!fn)
            return false;
        name = fn->name;
        base = fn->address;
        size = fn->size;
        return true;
    };

    // Where a source line's code actually is. Reported with both link-time and relocated
    // addresses: the first is what the DWARF says, the second is where the running program has
    // it, and a caller auditing a breakpoint needs the second.
    host.resolveSourceLine = [program, debugInfo](const std::string& file, uint32_t line,
                                                  bool stmtOnly) -> nlohmann::json {
        const ActiveDebugInfo info = debugInfo();
        const DebugLines* lines = info.lines;
        if (!lines || !lines->IsLoaded())
            return nlohmann::json{{"error", "no debug line table is loaded"}};

        RelocateIfNeeded(*program);
        const LineLookup lookup = lines->ResolveLineToAddresses(file, line, stmtOnly);

        nlohmann::json sites = nlohmann::json::array();
        for (const LineSite& site : lookup.sites) {
            nlohmann::json entry{{"lo", fmt::format("{:08X}", site.lo)},
                                 {"hi", fmt::format("{:08X}", site.hi)},
                                 {"line", site.line},
                                 {"isStmt", site.isStmt}};
            if (auto runtimeLo = program->HunkMap().ToRuntime(site.lo))
                entry["runtimeLo"] = fmt::format("{:08X}", *runtimeLo);
            if (auto runtimeHi = program->HunkMap().ToRuntime(site.hi - 1))
                entry["runtimeHi"] = fmt::format("{:08X}", *runtimeHi + 1);
            // Name the function, and the inline chain when the line was inlined -- that chain
            // is exactly the context GDB's "contains no code" message leaves out.
            if (info.symbols) {
                if (const auto* fn = info.symbols->ResolvePc(site.lo))
                    entry["function"] = fn->name;
            }
            if (info.inlines) {
                const auto chain = info.inlines->ResolveInlineStack(site.lo);
                if (chain.size() > 1)
                    entry["inlineStack"] = chain;
            }
            sites.push_back(std::move(entry));
        }

        nlohmann::json out{{"status", LineStatusName(lookup.status)},
                           {"requestedLine", lookup.requestedLine},
                           {"resolvedLine", lookup.resolvedLine},
                           {"sites", std::move(sites)},
                           {"relocated", program->HunkMap().IsRelocated()}};
        if (!lookup.nearbyLines.empty())
            out["nearbyLines"] = lookup.nearbyLines;
        return out;
    };

    host.attachHunkDebug = [program](const std::vector<uint8_t>& exe,
                                     const std::vector<uint32_t>& bases) -> nlohmann::json {
        std::string summary;
        if (!program->LoadHunkDebugInfo(exe, bases, summary))
            return {{"loaded", false}, {"why", summary}};
        Logger::Info("Debugger: load_binary attached {}", summary);
        return {{"loaded", true}, {"summary", summary}};
    };

    host.exportLineSources = [program, debugInfo, placedContext](profile_export::Sources& s) {
        RelocateIfNeeded(*program);
        s.lines = debugInfo().lines;
        if (program->HunkMap().IsRelocated()) {
            s.toRuntime = [program](uint32_t a) { return program->HunkMap().ToRuntime(a); };
        } else if (placedContext) {
            // A document's program: where the running process's code hunk is, as the source
            // views place it.
            const SourceDebugContext ctx = placedContext();
            if (ctx.lines == s.lines && !ctx.segments.empty())
                s.toRuntime = [ctx](uint32_t a) { return ctx.ToRuntime(a); };
        }
    };

    host.lineCoverage = [program, debugInfo, history](const std::string& file, uint32_t line,
                                                      uint64_t frame) -> nlohmann::json {
        RelocateIfNeeded(*program);
        const auto info = debugInfo();
        LineCoverage::Inputs in;
        in.lines = info.lines;
        in.inlines = info.inlines;
        in.hunkMap = &program->HunkMap();
        in.history = history;

        const LineCoverageResult r = LineCoverage::Query(in, file, line, frame);

        nlohmann::json sites = nlohmann::json::array();
        for (const CoveredSite& site : r.sites) {
            nlohmann::json entry{{"lo", fmt::format("{:08X}", site.lo)},
                                 {"hi", fmt::format("{:08X}", site.hi)},
                                 {"isStmt", site.isStmt},
                                 {"hits", site.hits}};
            if (site.runtimeLo)
                entry["runtimeLo"] = fmt::format("{:08X}", site.runtimeLo);
            if (site.runtimeHi)
                entry["runtimeHi"] = fmt::format("{:08X}", site.runtimeHi);
            if (!site.inlineStack.empty())
                entry["inlineStack"] = site.inlineStack;
            if (site.haveSample) {
                entry["firstSeq"] = site.firstSeq;
                entry["lastSeq"] = site.lastSeq;
                entry["firstFrame"] = site.firstFrame;
                entry["firstLRef"] = site.firstLRef;
                nlohmann::json regs;
                for (int i = 0; i < 8; ++i) {
                    regs[fmt::format("d{}", i)] = fmt::format("{:08X}", site.d[i]);
                    regs[fmt::format("a{}", i)] = fmt::format("{:08X}", site.a[i]);
                }
                regs["sr"] = fmt::format("{:04X}", site.sr);
                entry["registersAtFirstHit"] = std::move(regs);
            }
            sites.push_back(std::move(entry));
        }

        nlohmann::json out{{"available", r.available},         {"status", LineStatusName(r.status)},
                           {"requestedLine", r.requestedLine}, {"resolvedLine", r.resolvedLine},
                           {"relocated", r.relocated},         {"totalHits", r.totalHits},
                           {"executedSites", r.executedSites}, {"siteCount", r.sites.size()},
                           {"sites", std::move(sites)}};
        if (!r.hint.empty())
            out["hint"] = r.hint;
        return out;
    };

    host.debugSymbolsInfo = [debugInfo]() {
        DebugSymbolsInfo info;
        if (const DebugSymbols* syms = debugInfo().symbols) {
            info.loaded = true;
            info.path = syms->SourcePath();
            info.functionCount = syms->FunctionCount();
        }
        return info;
    };
}

} // namespace adm::core

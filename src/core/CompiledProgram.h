#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "ElfHunkMap.h"
#include "SymbolAttach.h"

#include <map>
#include <vector>

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class DebugFrame;
class DebugInline;
class DebugVariables;
class DebugLines;
class DebugSymbols;
class PeekabooHttpServer;
struct DiskDocumentDebugInfo;

/**
 * @brief The debug info to use for the running program.
 *
 * The compiled host build's when one is loaded, otherwise the active document's sibling .elf.
 * The four travel together, so they are chosen together.
 */
struct ActiveDebugInfo
{
    const DebugSymbols* symbols = nullptr;
    const DebugLines* lines = nullptr;
    const DebugInline* inlines = nullptr;
    const DebugFrame* frames = nullptr;
    const DebugVariables* variables = nullptr;
};

/**
 * @brief The compile-and-run target: its debug info, its hunk map, and whether it has loaded.
 *
 * A local host build launched through /api/run, which is not a disk and so has no DiskDocument
 * to hang its debug metadata off - keeping it here means the fast path does not manufacture an
 * ADF just to make sibling ELF data available.
 *
 * Owns three things that used to be spread across Application: the four parsed DWARF readers,
 * the ELF-section-to-hunk map GDB needs to place a breakpoint, and the "has the program's
 * seglist appeared yet?" state /api/status answers from.
 *
 * Deliberately does not own the launch itself. Choosing between the host-directory fast path
 * and the bootable-ADF fallback, reporting the failure and arming stop-on-entry are decisions
 * about the whole application, so Application::OnPeekabooRunRequested keeps them and calls in
 * here for the parts that are about the program.
 *
 * Extracted from Application.
 */
class CompiledProgram
{
public:
    CompiledProgram();
    ~CompiledProgram();

    CompiledProgram(const CompiledProgram&) = delete;
    CompiledProgram& operator=(const CompiledProgram&) = delete;

    /// What this reaches the machine through. Any may be null: no machine, nothing to boot.
    struct Ops
    {
        std::function<AmigaEmulator*()> emulator;
        std::function<bool()> isRunning;
        std::function<bool()> isPaused;
        /// Boot an executable wrapped in a bootable ADF (RunViaBootableAdf).
        std::function<bool(const std::vector<uint8_t>& exe, const std::string& name,
                           std::string& error)>
            runExecutable;
    };

    /// `httpServer` (the /api/status answer) may be null: peekaboo-headless has none.
    void Init(Ops ops, PeekabooHttpServer* httpServer);

    /**
     * @brief Boot a compiled executable by wrapping it in a bootable ADF.
     *
     * The compatibility path, used when the host-directory launch is unavailable or failed.
     */
    bool RunViaBootableAdf(const std::string& programPath, std::string& outError);

    /// Parse the sibling .elf for @p programPath, replacing whatever was loaded before.
    void LoadDebugInfo(const std::string& programPath);

    /**
     * @brief The debug info a hunk executable carries itself - HUNK_SYMBOL labels and
     *        HUNK_DEBUG "LINE" blocks (vasm -linedebug, vlink, SAS/C) - for a program with no
     *        sibling .elf.
     *
     * `placed` puts each hunk where load_binary laid it out; empty, the seglist places them
     * once the program runs. False, with the reason in `summary`, when the file has neither
     * labels nor line blocks; nothing loaded before is touched then. On success `summary` says
     * what was loaded.
     */
    bool LoadHunkDebugInfo(std::span<const uint8_t> exe, const std::vector<uint32_t>& placed,
                           std::string& summary);

    /// Drop the parsed debug info. For when a manually booted disk replaces the target.
    void ClearDebugInfo();

    /**
     * @brief Start waiting for the launched program's seglist to appear.
     *
     * Until it does, PublishRunState() answers programLoaded:false - which is what stops the
     * VS Code integration attaching gdb (and so halting the machine) mid-boot.
     */
    void BeginWaitForLoad(uint64_t generation);

    /// Publishes "has the program finished loading?" for GET /api/status. Called once a frame.
    void PublishRunState();

    // Walk the running process's seglist and apply the bases to the hunk map.
    bool RelocateHunkMap(std::string& outError);

    /// The hunk map holds this program's runtime bases: relocated, and not waiting for a newer
    /// launch to load (a relaunch keeps the old bases until the new seglist is found).
    bool IsLocated() const { return m_hunkMap.IsRelocated() && !m_awaitingLoad; }

    /**
     * @brief The debug info to use, preferring the compiled target's over the document's.
     *
     * @param docFallback The active document's readers, or a default-constructed value when
     *                    there is no document. Supplied by the caller because which document is
     *                    active is not this class's business.
     */
    ActiveDebugInfo Resolve(const ActiveDebugInfo& docFallback) const;

    /**
     * @brief Advances every time the readers Resolve() hands out are freed or replaced.
     *
     * Anything that keeps those pointers across frames (the debugger views do) must re-fetch
     * when this moves: the old readers are gone. Comparing the pointers alone is not enough -
     * loading the same ELF again allocates the same sizes, and the new readers can land at
     * the old addresses.
     */
    uint64_t DebugInfoEpoch() const { return m_debugEpoch; }

    /// The hunk map, handed out by reference: it is a self-contained component with its own API
    /// and several callers drive it directly.
    ElfHunkMap& HunkMap() { return m_hunkMap; }
    const ElfHunkMap& HunkMap() const { return m_hunkMap; }

    /**
     * @brief Put a section where the running program says it is (ENGINE9000's base registers).
     *
     * `kind` is 0 text (a `.text*` section), 1 data (any other with bytes), 2 bss; `ordinal`
     * counts that kind's sections in the ELF's order, wrapping, so a program run again starts
     * over. Returns the section's name, or empty when the ELF has none of that kind.
     */
    std::string PlaceGuestSection(int kind, int ordinal, uint32_t base);

    /// What attach_symbols did with one section of the ELF.
    struct AttachedSection
    {
        std::string name;
        uint32_t linkAddr = 0;
        uint32_t size = 0;
        bool placed = false;
        uint32_t runtimeBase = 0;
        std::string how; // "given", "found", or why it was not placed
    };
    /**
     * @brief Symbols, lines and call frames from `elfPath` for a program that was not loaded by
     *        LoadSeg - a disk whose own loader flattens and relocates its programs has no seglist
     *        to say where they went (todo.md, the Sneezeman player and scroller).
     *
     * Each allocated section goes where `given` says - by section name (".text") or by kind
     * ("text" the first executable one, "data" the first other one with contents, "bss" the
     * first SHT_NOBITS one) - or, when not given, where its bytes are found in `memory`, the
     * relocation sites ignored. A section found in more than one place, or nowhere, is left out
     * and says so. Replaces whatever compile-and-run left; the next /api/run replaces this.
     */
    bool AttachSymbols(const std::string& elfPath, const std::map<std::string, uint32_t>& given,
                       const std::vector<MemorySpan>& memory,
                       std::vector<AttachedSection>& sections, std::string& outError);

    /// The PC breakpoints the current run dropped (see
    /// Application::DropBreakpointsFromPreviousBuild), reported in /api/status for this run.
    void SetDroppedBreakpoints(std::vector<uint32_t> addrs)
    {
        m_droppedBreakpoints = std::move(addrs);
    }

private:
    AmigaEmulator* Emu() const { return m_ops.emulator ? m_ops.emulator() : nullptr; }

    Ops m_ops;
    PeekabooHttpServer* m_httpServer = nullptr;

    // Debug metadata for a local compile-and-run target.
    std::unique_ptr<DebugSymbols> m_debugSymbols;
    std::unique_ptr<DebugLines> m_debugLines;
    std::unique_ptr<DebugInline> m_debugInline;
    std::unique_ptr<DebugFrame> m_debugFrame;
    std::unique_ptr<DebugVariables> m_debugVariables;
    // See DebugInfoEpoch(). Bumped before the readers above are freed or replaced.
    uint64_t m_debugEpoch = 0;

    // ELF section <-> AmigaDOS hunk map for the compile-and-run target, so GDB can be
    // told where each independently allocated hunk actually landed.
    ElfHunkMap m_hunkMap;

    // Set when a compile-and-run request arrives, cleared once the program's seglist is found.
    // While set, the seglist is re-walked periodically so /api/status can answer honestly.
    bool m_awaitingLoad = false;
    bool m_loaded = false;
    // Last seglist-walk failure, so the reason is logged once rather than ten times a second.
    std::string m_lastError;
    // Which /api/run this readiness refers to; see PeekabooRunState::generation.
    uint64_t m_generation = 0;
    int m_frameCounter = 0;
    std::vector<uint32_t> m_droppedBreakpoints;
};

} // namespace adm::core

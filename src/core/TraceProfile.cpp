// The CPU profile behind get_profile: per-PC and per-function cycles, the Scrubber's function
// bands and the live call stack. The Disassembly, Scrubber and debugger windows draw from these
// pieces; peekaboo-headless answers get_profile with TraceProfile.
#include "TraceProfile.h"

#include <algorithm>

#include "ArMemoryAccess.h"
#include "Constants.h"
#include "DebugFrame.h"
#include "DebugInline.h"
#include "DebugSymbols.h"
#include "Disassembler.h"
#include "ElfHunkMap.h"
#include "SourceDebugContext.h"

namespace adm::core {

TraceSpan TraceSpanAt(const AmigaEmulator::CpuTraceEntry* entries, int count, int i)
{
    constexpr uint32_t kCCKPerLine = constants::beam::CCKPerLine;
    const uint32_t startLRef =
        static_cast<uint32_t>(entries[i].vpos) * kCCKPerLine + entries[i].hpos;
    uint32_t endLRef = startLRef + 2;
    if (i + 1 < count) {
        const uint32_t next =
            static_cast<uint32_t>(entries[i + 1].vpos) * kCCKPerLine + entries[i + 1].hpos;
        if (next > startLRef)
            endLRef = next;
    }
    return {startLRef, endLRef, entries[i].pc, entries[i].a[7], i};
}

std::vector<TraceSpan> BuildTraceSpans(const AmigaEmulator::CpuTraceEntry* entries, int count)
{
    std::vector<TraceSpan> spans;
    if (!entries || count <= 0)
        return spans;
    spans.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        spans.push_back(TraceSpanAt(entries, count, i));
    return spans;
}

ProgramPcToLink CodeHunkToLink(const std::vector<AmigaSegment>& segments)
{
    if (segments.empty())
        return [](uint32_t) -> std::optional<uint32_t> { return std::nullopt; };
    const uint32_t base = segments.front().base;
    const uint32_t end = base + segments.front().size;
    return [base, end](uint32_t pc) -> std::optional<uint32_t> {
        if (pc >= base && pc < end)
            return pc - base;
        return std::nullopt;
    };
}

ProgramPcToLink ContextToLink(const SourceDebugContext& ctx)
{
    // A copy: pointers to the readers and the hunk map, and the few segments. Whoever holds it
    // is handed a new one when the program changes (DebuggerView::SetSourceDebugContext).
    return [ctx](uint32_t pc) { return ctx.ToLink(pc); };
}

bool ContextPlacesProgram(const SourceDebugContext& ctx)
{
    return (ctx.hunkMap && ctx.hunkMap->IsRelocated()) || !ctx.segments.empty();
}

FunctionBands BuildFunctionBands(const std::vector<TraceSpan>& spans, const DebugSymbols& syms,
                                 const DebugInline* inlines, const ProgramPcToLink& toLink)
{
    FunctionBands out;
    const bool haveInline = inlines && inlines->IsLoaded();

    // --- FLAT: consecutive same-function instructions merged into one depth-0 band. ---
    {
        bool haveCur = false;
        for (const TraceSpan& s : spans) {
            const auto link = toLink(s.pc);
            const FunctionSymbol* fn = link ? syms.ResolvePc(*link) : nullptr;
            if (!fn) {
                haveCur = false;
                continue;
            }
            if (haveCur && out.flat.back().name == fn->name)
                out.flat.back().endLRef = std::max(out.flat.back().endLRef, s.endLRef);
            else {
                out.flat.push_back({s.startLRef, s.endLRef, 0, fn->address, fn->name});
                haveCur = true;
            }
        }
    }

    // --- FLAME (full Bartman match): real call stack + inline expansion. ---
    //
    // Real-call frames come from the stack pointer + DWARF function identity, NOT BSR/JSR
    // opcodes: A7 gives exact depth (a call pushes a return address; an interrupt pushes a
    // whole exception frame; RTE/RTS restore A7), and DWARF tells us which function each PC is
    // in. Robust where BSR/JSR reconstruction staircased - interrupts nest correctly because
    // their SP drop then restore is just a deeper frame that pops on return. On top we append
    // the inlined functions at the current PC (DebugInline), giving _start -> main -> ... ->
    // voxel_c2p_kick -> voxel_c2p_pass2 -> system_wait_blt. This same structure feeds the Call
    // Stack window (a vertical slice at the playhead).
    struct RealFrame
    {
        std::string name;
        uint32_t entrySp;
    };
    std::vector<RealFrame> callStack;
    std::vector<int> open; // per-depth currently-open frame index (or -1)

    auto emit = [&](int depth, const std::string& name, const TraceSpan& s) {
        if (static_cast<int>(open.size()) <= depth)
            open.resize(static_cast<size_t>(depth) + 1, -1);
        if (open[static_cast<size_t>(depth)] >= 0 &&
            out.flame[static_cast<size_t>(open[static_cast<size_t>(depth)])].name == name) {
            out.flame[static_cast<size_t>(open[static_cast<size_t>(depth)])].endLRef = s.endLRef;
        } else {
            open[static_cast<size_t>(depth)] = static_cast<int>(out.flame.size());
            out.flame.push_back({s.startLRef, s.endLRef, depth, 0u, name});
            out.maxDepth = std::max(out.maxDepth, depth);
        }
    };

    for (const TraceSpan& s : spans) {
        const auto link = toLink(s.pc);

        std::vector<std::string> inl;
        std::string funcName;
        if (link && haveInline)
            inl = inlines->ResolveInlineStack(*link);
        if (!inl.empty())
            funcName = inl[0];
        else if (link) {
            if (const FunctionSymbol* fn = syms.ResolvePc(*link))
                funcName = fn->name;
        }

        if (funcName.empty()) {
            callStack.clear();
            std::fill(open.begin(), open.end(), -1);
            continue;
        }

        // Update the real-call stack: pop returned frames (entry SP at/below current SP and not
        // the function we're now in), then push if this is a new activation.
        const uint32_t sp = s.sp;
        while (!callStack.empty() && callStack.back().entrySp <= sp &&
               callStack.back().name != funcName)
            callStack.pop_back();
        if (callStack.empty() || callStack.back().name != funcName)
            callStack.push_back({funcName, sp});

        int depth = 0;
        for (const RealFrame& rf : callStack)
            emit(depth++, rf.name, s);
        for (size_t k = 1; k < inl.size(); ++k) // inl[0] == enclosing func already emitted
            emit(depth++, inl[k], s);

        for (size_t d = static_cast<size_t>(depth); d < open.size(); ++d)
            open[d] = -1;
    }
    return out;
}

std::vector<CallFrame> CallStackAt(const std::vector<CallFrame>& flame, uint32_t lRef)
{
    std::vector<CallFrame> stack;
    for (const auto& f : flame)
        if (lRef >= f.startLRef && lRef < f.endLRef)
            stack.push_back(f);
    std::sort(stack.begin(), stack.end(),
              [](const CallFrame& a, const CallFrame& b) { return a.depth < b.depth; });
    return stack;
}

std::vector<InstructionStats> SelectInstructionRows(std::vector<InstructionStats> rows, int maxRows,
                                                    uint32_t pcLo, uint32_t pcHi, size_t* totalRows,
                                                    uint64_t* droppedCycles)
{
    if (pcLo != 0 || pcHi != 0) {
        std::erase_if(rows, [&](const InstructionStats& s) {
            return s.pc < pcLo || (pcHi != 0 && s.pc >= pcHi);
        });
    }
    if (totalRows)
        *totalRows = rows.size();
    if (droppedCycles)
        *droppedCycles = 0;
    if (maxRows > 0 && static_cast<int>(rows.size()) > maxRows) {
        if (droppedCycles)
            for (size_t i = static_cast<size_t>(maxRows); i < rows.size(); ++i)
                *droppedCycles += rows[i].totalCycles;
        rows.resize(static_cast<size_t>(maxRows));
    }
    return rows;
}

std::vector<FunctionStats> SelectFunctionRows(std::vector<FunctionStats> rows, int maxRows,
                                              size_t* totalRows, uint64_t* droppedCycles)
{
    if (totalRows)
        *totalRows = rows.size();
    if (droppedCycles)
        *droppedCycles = 0;
    if (maxRows > 0 && static_cast<int>(rows.size()) > maxRows) {
        if (droppedCycles)
            for (size_t i = static_cast<size_t>(maxRows); i < rows.size(); ++i)
                *droppedCycles += rows[i].totalCycles;
        rows.resize(static_cast<size_t>(maxRows));
    }
    return rows;
}

bool UnwindLiveCallStack(AmigaEmulator& emu, const SourceDebugContext& ctx, UnwindResult& out,
                         std::string& region)
{
    AmigaEmulator::CpuState cpu{};
    if (!emu.GetCpuState(cpu))
        return false;

    ArMemoryAccess mem;
    {
        std::vector<ArMemoryAccess::Region> regions;
        for (const auto& r : emu.GetMemoryRegions()) {
            if (r.hostPtr)
                regions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
        }
        mem.SetRegions(std::move(regions));
    }

    UnwindInputs in;
    for (int i = 0; i < 8; ++i) {
        in.regs.reg[static_cast<size_t>(kDwarfRegD0) + static_cast<size_t>(i)] = cpu.d[i];
        in.regs.reg[static_cast<size_t>(kDwarfRegA0) + static_cast<size_t>(i)] = cpu.a[i];
    }
    in.regs.pc = cpu.pc;
    in.readLong = [&mem](uint32_t addr, uint32_t& value) {
        bool ok = false;
        value = mem.ReadLong(addr, &ok);
        return ok;
    };
    const SourceDebugContext* pctx = &ctx;
    in.toLink = [pctx](uint32_t addr) { return pctx->ToLink(addr); };
    in.frames = ctx.frames;
    in.symbols = ctx.symbols;
    in.lines = ctx.lines;
    in.inlines = ctx.inlines;

    out = StackUnwinder::Unwind(in);
    // Name the region the walk stopped in, so "no CFI beyond $00FC1A2E" can say
    // "(Kickstart ROM)" rather than leaving the user to look the address up.
    region.clear();
    if (const auto* r = mem.FindRegion(out.stopPc))
        region = r->name;
    return true;
}

ProfileSnapshot TraceProfile::Snapshot(const ProfileQuery& query, AmigaEmulator& emu, bool halted,
                                       const SourceDebugContext& ctx,
                                       std::optional<uint32_t> playheadLRef)
{
    const AmigaEmulator::CpuTraceEntry* entries = emu.GetCpuTracePtr();
    const int count = entries ? emu.GetCpuTraceCount() : 0;
    m_cpu.Update(entries, count);
    const ProgramPcToLink toLink = ContextToLink(ctx);
    if (ctx.symbols)
        m_functions.UpdatePlaced(m_cpu.GetSorted(), toLink, *ctx.symbols);
    else
        m_functions.Clear();

    ProfileSnapshot snap;
    snap.available = !m_cpu.GetSorted().empty();
    snap.haveSymbols = ctx.symbols != nullptr;
    for (const auto& s : m_cpu.GetSorted())
        snap.totalCycles += s.totalCycles;
    snap.resolvedCycles = m_functions.GetResolvedCycles();
    snap.unresolvedCycles = m_functions.GetUnresolvedCycles();

    std::vector<TraceSpan> spans;
    FunctionBands bands;
    auto ensureBands = [&]() {
        spans = BuildTraceSpans(entries, count);
        if (ctx.symbols)
            bands = BuildFunctionBands(spans, *ctx.symbols, ctx.inlines, toLink);
    };
    auto cap = [&](std::vector<CallFrame>& v) {
        if (query.limit > 0 && static_cast<int>(v.size()) > query.limit)
            v.resize(static_cast<size_t>(query.limit));
    };

    switch (query.view) {
        case ProfileView::Instructions: {
            snap.instructions =
                SelectInstructionRows(m_cpu.GetSorted(), query.limit, query.pcLo, query.pcHi,
                                      &snap.totalRows, &snap.droppedCycles);
            snap.droppedRows = snap.totalRows - snap.instructions.size();
            const Disassembler dis([&emu](uint32_t pc, char* mnemo, int mnemoSz, char* hex,
                                          int hexSz, uint32_t& nextPc) {
                return emu.Disassemble(pc, mnemo, mnemoSz, hex, hexSz, nextPc);
            });
            for (auto& s : snap.instructions) {
                Disassembler::Line line;
                s.mnemonic = dis.DisassembleOne(s.pc, line)
                                 ? Disassembler::WithoutLiveAnnotations(line.mnemonic)
                                 : "???";
            }
            break;
        }
        case ProfileView::Functions:
            snap.functions = SelectFunctionRows(m_functions.GetSorted(), query.limit,
                                                &snap.totalRows, &snap.droppedCycles);
            snap.droppedRows = snap.totalRows - snap.functions.size();
            break;
        case ProfileView::Flat:
            ensureBands();
            snap.frames = std::move(bands.flat);
            cap(snap.frames);
            break;
        case ProfileView::Flame:
            ensureBands();
            snap.frames = std::move(bands.flame);
            cap(snap.frames);
            break;
        case ProfileView::CallStack: {
            // Both sources: the live DWARF unwind (whenever the machine is halted, trace or no
            // trace) and the trace's reconstruction at the playhead.
            UnwindResult live;
            std::string region;
            if (halted && UnwindLiveCallStack(emu, ctx, live, region)) {
                snap.liveAvailable = true;
                snap.liveStop = DescribeUnwindStop(live, region);
                snap.liveStack = std::move(live.frames);
                if (query.limit > 0 && static_cast<int>(snap.liveStack.size()) > query.limit)
                    snap.liveStack.resize(static_cast<size_t>(query.limit));
            }
            ensureBands();
            snap.playheadLRef = playheadLRef.value_or(spans.empty() ? 0u : spans.back().startLRef);
            snap.callStack = CallStackAt(bands.flame, snap.playheadLRef);
            break;
        }
    }
    if (query.view != ProfileView::CallStack)
        snap.playheadLRef = playheadLRef.value_or(0);
    return snap;
}

} // namespace adm::core

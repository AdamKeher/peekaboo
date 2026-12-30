#include "McpProfileTools.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "Constants.h"
#include "DebugSymbols.h"
#include "DmaSlotCount.h"
#include "EmulatorStateOps.h"
#include "FrameProfile.h"
#include "HunkParser.h"
#include "McpServer.h"
#include "McpToolHandler.h"
#include "ProfileExport.h"
#include "ProgramSymbols.h"
#include "SizeProfile.h"

namespace adm::core {

using json = nlohmann::json;

namespace {

json Err(const std::string& message) { return json{{"error", message}}; }

std::filesystem::path PathArg(const std::string& s) { return std::filesystem::u8path(s); }

std::string PathText(const std::filesystem::path& p)
{
    return reinterpret_cast<const char*>(p.u8string().c_str());
}

bool WriteText(const std::filesystem::path& path, const std::string& text, std::string& error)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot write " + PathText(path);
        return false;
    }
    out << text;
    out.close(); // writes the last of it: a full disk shows up here
    if (out.fail()) {
        error = "writing " + PathText(path) + " failed";
        return false;
    }
    return true;
}

ProfileResolveFn ResolverFor(const McpHost& host, bool& haveSymbols)
{
    haveSymbols = false;
    if (!host.programSymbols)
        return {};
    auto symbols = host.programSymbols();
    haveSymbols = std::any_of(symbols.begin(), symbols.end(),
                              [](const ProgramSymbol& s) { return s.address.has_value(); });
    return haveSymbols ? MakeSymbolResolver(symbols) : ProfileResolveFn{};
}

// The chip-bus slots of the last whole frame by owner, or null when the record does not cover it.
json DmaTally(const adm::AmigaEmulator& emu)
{
    if (!emu.IsDmaRecordWholeFrame())
        return nullptr;
    adm::AmigaEmulator::DmaSlotRecord* recs = nullptr;
    int hc = 0, vc = 0;
    if (!emu.GetDmaRecord(&recs, hc, vc) || !recs || hc <= 0 || vc <= 0)
        return nullptr;
    const auto typeAt = [recs, hc](int v, int h) {
        return static_cast<int>(recs[static_cast<size_t>(v) * hc + h].type);
    };
    int lines = 0;
    for (int v = vc - 1; v >= 0 && lines == 0; --v)
        for (int h = 0; h < hc; ++h)
            if (typeAt(v, h) != dmarec::None) {
                lines = v + 1;
                break;
            }
    const DmaSlotTally t = CountDmaSlots(typeAt, hc, {0, 0}, {lines, 0},
                                         static_cast<int>(constants::beam::CCKPerAgnusLine));
    return json{{"cpu", t.cpu},           {"copper", t.copper},   {"blitter", t.blitter},
                {"bitplane", t.bitplane}, {"sprite", t.sprite},   {"disk", t.disk},
                {"audio", t.audio},       {"refresh", t.refresh}, {"free", t.idle}};
}

} // namespace

std::vector<ProfileInstr> ProfileTraceOf(const adm::AmigaEmulator& emu)
{
    const auto* e = emu.GetCpuTracePtr();
    const int n = e ? emu.GetCpuTraceCount() : 0;
    std::vector<ProfileInstr> out;
    out.reserve(static_cast<size_t>(std::max(n, 0)));
    for (int i = 0; i < n; ++i) {
        const auto& t = e[i];
        ProfileInstr p;
        p.pc = t.pc;
        p.cycle = t.absolute_cycle;
        p.sp = t.a[7];
        p.op = t.raw_len >= 2 ? static_cast<uint16_t>((t.raw[0] << 8) | t.raw[1]) : 0;
        p.len = t.raw_len ? t.raw_len : 2;
        out.push_back(p);
    }
    return out;
}

// --- profile_stream ------------------------------------------------------------------------

struct McpProfileTools::Stream
{
    adm::AmigaEmulator* emu = nullptr;
    std::filesystem::path path;
    std::ofstream out;
    FrameProfiler profiler;
    size_t top = 5;
    bool dma = false;
    bool symbols = false;
    bool prevTrace = false;
    bool prevHarvest = false;
    int prevDma = 0;
    uint64_t firstFrame = 0;
    uint64_t lastFrame = 0;
    bool writeFailed = false;

    void OnFrame(uint64_t frame)
    {
        if (!out)
            return;
        const auto& rec =
            profiler.AddFrame(frame, ProfileTraceOf(*emu), emu->GetCpuTraceOverflow());
        json line = FrameProfiler::FrameJson(rec, top);
        line["kind"] = "frame";
        if (dma)
            line["dma"] = DmaTally(*emu);
        out << DumpToolJson(line) << '\n'; // function names come from the program's file
        out.flush(); // a reader following the file sees whole lines as they come
        if (!out)
            writeFailed = true;
        if (!firstFrame)
            firstFrame = frame;
        lastFrame = frame;
    }
};

McpProfileTools::McpProfileTools(const McpHost& host) : m_host(host) {}

// The emulator may already be gone when this goes (application shutdown), so the observer is
// not touched here; it holds its own reference to the stream.
McpProfileTools::~McpProfileTools() = default;

bool McpProfileTools::Streaming() const { return m_stream != nullptr; }

json McpProfileTools::ProfileStreamTool(const json& args)
{
    const std::string action = args.value("action", std::string("status"));
    if (action == "status") {
        if (!m_stream)
            return json{{"ok", true}, {"streaming", false}};
        return json{{"ok", true},
                    {"streaming", true},
                    {"path", PathText(m_stream->path)},
                    {"frames", m_stream->profiler.Frames()},
                    {"lastFrame", m_stream->lastFrame}};
    }
    if (action == "stop") {
        if (!m_stream)
            return Err("no profile stream is running");
        auto s = m_stream;
        m_stream.reset();
        adm::AmigaEmulator* emu = m_host.emulator ? m_host.emulator() : nullptr;
        if (emu == s->emu) {
            emu->SetFrameObserver(nullptr);
            emu->SetCpuTraceEnabled(s->prevTrace);
            emu->SetHarvestEveryFrame(s->prevHarvest);
            if (s->dma)
                emu->SetDebugDma(s->prevDma);
        }
        json summary = s->profiler.SummaryJson(std::max<size_t>(s->top, 10));
        json last{{"kind", "summary"}};
        last.update(summary);
        s->out << DumpToolJson(last) << '\n';
        s->out.close();
        if (s->out.fail())
            s->writeFailed = true;
        json r{{"ok", true},
               {"path", PathText(s->path)},
               {"frames", s->profiler.Frames()},
               {"firstFrame", s->firstFrame},
               {"lastFrame", s->lastFrame},
               {"summary", summary}};
        if (s->writeFailed)
            r["warning"] = "a write to the file failed; it is incomplete";
        return r;
    }
    if (action != "start")
        return Err("action must be start, stop or status");
    if (m_stream)
        return Err("a profile stream is already running, to " + PathText(m_stream->path) +
                   "; stop it first");
    adm::AmigaEmulator* emu = m_host.emulator ? m_host.emulator() : nullptr;
    if (!emu)
        return Err("emulator not available");
    if (emu->HasFrameObserver())
        return Err("something else is watching frames");
    const std::string path = args.value("path", std::string{});
    if (path.empty())
        return Err("path required: the .jsonl file to write");

    auto s = std::make_shared<Stream>();
    s->emu = emu;
    s->path = PathArg(path);
    s->out.open(s->path, std::ios::binary | std::ios::trunc);
    if (!s->out)
        return Err("cannot write " + path);
    s->top = static_cast<size_t>(std::clamp(args.value("top", 5), 1, 100));
    s->dma = args.value("dma", false);
    if (s->dma && !emu->HasDmaDebug())
        return Err("this core does not record DMA slots");
    s->profiler = FrameProfiler(ResolverFor(m_host, s->symbols));
    s->prevTrace = emu->IsCpuTraceEnabled();
    s->prevHarvest = emu->IsHarvestEveryFrame();
    emu->SetCpuTraceEnabled(true);
    emu->SetHarvestEveryFrame(true);
    if (s->dma) {
        s->prevDma = emu->GetDebugDma();
        if (s->prevDma == 0)
            emu->SetDebugDma(1);
    }
    json header{{"kind", "start"},
                {"version", 1},
                {"core", emu->GetCoreVersion()},
                {"frame", emu->GetTotalFrameCount()},
                {"symbols", s->symbols},
                {"unit", "colour clocks"},
                {"microsecondsPerCycle", profile_export::kCckMicroseconds}};
    s->out << header.dump() << '\n';
    s->out.flush();
    emu->SetFrameObserver([s](uint64_t frame) { s->OnFrame(frame); });
    m_stream = s;
    return json{{"ok", true},
                {"path", path},
                {"symbols", s->symbols},
                {"note", "One line per whole frame from the next one: its CPU time by function "
                         "and by call stack" +
                             std::string(s->dma ? ", and its chip-bus slots by owner" : "") +
                             ". profile_stream {action: \"stop\"} closes it with a summary."}};
}

// --- profile_state -------------------------------------------------------------------------

json McpProfileTools::ProfileStateTool(const json& args)
{
    if (!m_host.states)
        return Err("state snapshots unavailable");
    adm::AmigaEmulator* emu = m_host.emulator ? m_host.emulator() : nullptr;
    if (!emu)
        return Err("emulator not available");
    if (!emu->IsGameLoaded())
        return Err("no machine is running to profile the state on");
    if (m_stream)
        return Err("a profile stream is running; stop it first (it would record this run)");
    const std::string name = args.value("name", std::string{});
    if (name.empty())
        return Err("name required: a snapshot (list_states)");
    const int frames = std::clamp(args.value("frames", 50), 1, 1000);
    const size_t limit = static_cast<size_t>(std::clamp(args.value("limit", 20), 1, 500));
    const std::string out = args.value("out", std::string{});
    const std::string format = args.value("format", std::string("speedscope"));
    if (format != "speedscope" && format != "json")
        return Err("format must be speedscope or json");
    const std::string document =
        m_host.activeDocumentPath ? m_host.activeDocumentPath() : std::string{};

    // The machine as it stands, to put back afterwards.
    bool frameStart = false;
    const std::vector<uint8_t> back = emu->SaveStateForRestore(&frameStart);
    if (back.empty())
        return Err("could not save the running machine to put it back afterwards");
    const auto loaded = LoadEmulatorState(*emu, *m_host.states, name, document);
    if (!loaded.ok)
        return Err(loaded.error);

    bool haveSymbols = false;
    FrameProfiler profiler(ResolverFor(m_host, haveSymbols));
    const bool prevTrace = emu->IsCpuTraceEnabled();
    const bool prevHarvest = emu->IsHarvestEveryFrame();
    emu->SetCpuTraceEnabled(true);
    emu->SetHarvestEveryFrame(true);
    emu->SetFrameCallbacksMuted(true);
    std::string stoppedBy;
    for (int i = 0; i < frames; ++i) {
        emu->StepOneFrame(false);
        if (emu->IsDebugBreakPending() || emu->IsPartialFrame()) {
            stoppedBy = fmt::format("a breakpoint stopped frame {} of the run", i + 1);
            break;
        }
        profiler.AddFrame(static_cast<uint64_t>(i) + 1, ProfileTraceOf(*emu),
                          emu->GetCpuTraceOverflow());
    }
    emu->SetFrameCallbacksMuted(false);
    emu->SetCpuTraceEnabled(prevTrace);
    emu->SetHarvestEveryFrame(prevHarvest);
    const bool restored = emu->LoadState(back);
    if (m_host.refreshBreakpoints)
        m_host.refreshBreakpoints();
    if (m_host.onStateChanged)
        m_host.onStateChanged();

    json r{{"ok", true},
           {"name", name},
           {"framesRun", profiler.Frames()},
           {"symbols", haveSymbols},
           {"restored", restored},
           {"profile", profiler.SummaryJson(limit)}};
    if (!stoppedBy.empty())
        r["stoppedBy"] = stoppedBy;
    std::vector<std::string> notes;
    if (!haveSymbols)
        notes.push_back("no program symbols: time is charged to memory regions; attach the "
                        "program's symbols (attach_symbols) for functions");
    if (!restored)
        notes.push_back("the machine could not be put back as it was");
    else if (!frameStart)
        notes.push_back("the machine was put back as saved mid-field: the scanlines before that "
                        "point run again");
    if (!notes.empty())
        r["notes"] = notes;
    if (!out.empty()) {
        std::string error;
        const std::string text = format == "json" ? DumpToolJson(profiler.SummaryJson(limit), 1)
                                                  : profiler.Speedscope("state " + name);
        if (!WriteText(PathArg(out), text, error))
            r["warning"] = error;
        else
            r["out"] = out;
    }
    return r;
}

// --- size_profile --------------------------------------------------------------------------

json McpProfileTools::SizeProfileTool(const json& args)
{
    const std::string path = args.value("path", std::string{});
    if (path.empty())
        return Err("path required: a hunk executable or an ELF file");
    const size_t limit = static_cast<size_t>(std::clamp(args.value("limit", 40), 1, 5000));
    auto read = [](const std::filesystem::path& p, std::vector<uint8_t>& bytes) {
        std::ifstream in(p, std::ios::binary);
        if (!in)
            return false;
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    };
    std::filesystem::path file = PathArg(path);
    std::vector<uint8_t> bytes;
    if (!read(file, bytes))
        return Err("cannot read " + path);
    std::string note;
    // A stripped hunk executable says little; the ELF it was linked from says everything.
    if (HunkParser::IsAmigaExecutable(bytes) && HunkParser::Parse(bytes).totalSymbols == 0)
        if (auto elf = DebugSymbols::FindSiblingElf(path)) {
            std::vector<uint8_t> elfBytes;
            if (read(PathArg(*elf), elfBytes)) {
                bytes = std::move(elfBytes);
                file = PathArg(*elf);
                note = "the executable has no symbols; read from the ELF beside it";
            }
        }
    std::string error;
    const auto profile = BuildSizeProfile(bytes, error);
    if (!profile)
        return Err(error);
    json r = SizeProfileToJson(*profile, limit);
    r["ok"] = true;
    r["path"] = PathText(file);
    if (!note.empty())
        r["note"] = note;
    const std::string out = args.value("out", std::string{});
    if (!out.empty()) {
        if (!WriteText(PathArg(out), SizeProfileSpeedscope(*profile, PathText(file.filename())),
                       error))
            r["warning"] = error;
        else
            r["out"] = out;
    }
    return r;
}

// --- dispatch ------------------------------------------------------------------------------

std::optional<json> McpProfileTools::Dispatch(const std::string& name, const json& args)
{
    if (name == "size_profile")
        return SizeProfileTool(args);
    if (name == "profile_state")
        return ProfileStateTool(args);
    if (name == "profile_stream")
        return ProfileStreamTool(args);
    return std::nullopt;
}

const std::vector<std::string>& McpProfileTools::Names()
{
    static const std::vector<std::string> names = {"size_profile", "profile_state",
                                                   "profile_stream"};
    return names;
}

void McpProfileTools::AppendManifest(json& tools)
{
    auto tool = [&](const char* name, const std::string& desc, json properties,
                    json required = json::array()) {
        json schema = {{"type", "object"}, {"properties", properties}};
        if (!required.empty())
            schema["required"] = required;
        tools.push_back({{"name", name}, {"description", desc}, {"inputSchema", schema}});
    };
    auto str = [](const char* d) { return json{{"type", "string"}, {"description", d}}; };
    auto num = [](const char* d) { return json{{"type", "integer"}, {"description", d}}; };

    tool("size_profile",
         "Where a program's bytes go, read from its file: sections (ELF) or hunks by kind, the "
         "largest symbols (sized ones as recorded, the rest up to the next symbol), each "
         "section's bytes no symbol covers, and with an ELF line table the size by source "
         "file. A stripped hunk executable is read through the .elf beside it. `out` also "
         "writes a speedscope profile weighted in bytes (section > file > symbol).",
         {{"path", str("a hunk executable or an ELF file")},
          {"limit", num("symbols and files to list (default 40)")},
          {"out", str("speedscope .json to write")}},
         json::array({"path"}));
    tool("profile_state",
         "Profile a saved state on the side: restore snapshot `name`, run `frames` frames with "
         "the CPU trace on, and put the machine back as it was (its frame counter moves on by "
         "the frames run). Answers CPU time by function, hot PCs and call stacks by self time, "
         "named with the program's symbols when they are loaded, else by memory region. `out` "
         "writes the profile: a speedscope sampled profile (default) or the summary JSON. A "
         "breakpoint ends the run early.",
         {{"name", str("snapshot name (list_states)")},
          {"frames", num("frames to run, 1-1000 (default 50)")},
          {"limit", num("rows of each table (default 20)")},
          {"out", str("file to write")},
          {"format", json{{"type", "string"}, {"enum", {"speedscope", "json"}}}}},
         json::array({"name"}));
    tool("profile_stream",
         "Stream a CPU profile to a JSON-lines file while the machine runs: a start line, then "
         "one line per whole frame (instructions, colour clocks, the top functions and call "
         "stacks by self time, with dma: the chip-bus slots by owner), and on stop a summary "
         "line. Turns the CPU trace on and takes it every frame, catch-up and turbo frames "
         "included; stop puts both back.",
         {{"action", json{{"type", "string"}, {"enum", {"start", "stop", "status"}}}},
          {"path", str("start: the .jsonl file to write")},
          {"top", num("start: functions and stacks per frame line (default 5)")},
          {"dma", json{{"type", "boolean"}, {"description", "start: add chip-bus slot counts"}}}},
         json::array({"action"}));
}

} // namespace adm::core

// VCD waveform export (core/VcdWriter, core/WaveformCapture): the writer, the trigger logic over
// a synthetic DMA record, and a real A500 boot whose beam wires must wrap where the frame does.
//
// Every test reads its own output back with a small VCD reader: the header and its ids, times
// that only go forward, and value changes only (no wire written twice with the same value).

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core/AmigaEmulator.h"
#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/McpToolHandler.h"
#include "core/McpWaveformTools.h"
#include "core/VcdWriter.h"
#include "core/WaveformCapture.h"

namespace {

using adm::AmigaEmulator;
using namespace adm::core;

// --- a small VCD reader ------------------------------------------------------------------------

struct VcdVar
{
    std::string path; // scope.scope.name
    std::string id;
    int width = 1;
};

struct VcdChange
{
    uint64_t time = 0;
    std::string id;
    std::string value; // "0", "1", "x", "z" or the binary digits / "x" / "z" of a vector
};

struct VcdFile
{
    std::string error;
    std::string timescale;
    std::string comment;
    std::map<std::string, VcdVar> byPath;
    std::map<std::string, VcdVar> byId;
    std::vector<uint64_t> times;
    std::vector<VcdChange> changes;
    bool dumpvars = false;

    const VcdVar* Var(const std::string& path) const
    {
        auto it = byPath.find(path);
        return it == byPath.end() ? nullptr : &it->second;
    }

    // Every change of one wire, in time order.
    std::vector<VcdChange> Of(const std::string& path) const
    {
        std::vector<VcdChange> out;
        const auto* v = Var(path);
        if (!v)
            return out;
        for (const auto& c : changes)
            if (c.id == v->id)
                out.push_back(c);
        return out;
    }

    // The wire's value at `time` (the last change at or before it), "" before the first.
    std::string At(const std::string& path, uint64_t time) const
    {
        std::string value;
        for (const auto& c : Of(path)) {
            if (c.time > time)
                break;
            value = c.value;
        }
        return value;
    }

    static long long Num(const std::string& v)
    {
        if (v.empty() || v == "x" || v == "z")
            return -1;
        long long n = 0;
        for (char ch : v)
            n = n * 2 + (ch == '1');
        return n;
    }
};

VcdFile ReadVcd(const std::filesystem::path& path)
{
    VcdFile f;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        f.error = "cannot read";
        return f;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::istringstream words(ss.str());
    std::vector<std::string> scopes;
    std::string w;
    bool definitions = true;
    uint64_t now = 0;
    bool haveTime = false;
    auto skipTo = [&](std::string* text) {
        std::string x;
        while (words >> x && x != "$end")
            if (text)
                *text += (text->empty() ? "" : " ") + x;
    };
    std::map<std::string, std::string> last; // id -> value, for the "changes only" check
    while (words >> w) {
        if (definitions) {
            if (w == "$timescale") {
                skipTo(&f.timescale);
            } else if (w == "$comment") {
                skipTo(&f.comment);
            } else if (w == "$date" || w == "$version") {
                skipTo(nullptr);
            } else if (w == "$scope") {
                std::string kind, name;
                words >> kind >> name;
                scopes.push_back(name);
                skipTo(nullptr);
            } else if (w == "$upscope") {
                if (scopes.empty())
                    f.error = "$upscope without $scope";
                else
                    scopes.pop_back();
                skipTo(nullptr);
            } else if (w == "$var") {
                VcdVar v;
                std::string kind, name;
                words >> kind >> v.width >> v.id >> name;
                skipTo(nullptr);
                for (const auto& s : scopes)
                    v.path += s + ".";
                v.path += name;
                if (f.byId.count(v.id))
                    f.error = "duplicate id " + v.id;
                f.byId[v.id] = v;
                f.byPath[v.path] = v;
            } else if (w == "$enddefinitions") {
                skipTo(nullptr);
                if (!scopes.empty())
                    f.error = "scopes left open";
                definitions = false;
            } else {
                f.error = "unexpected " + w + " in the header";
                return f;
            }
            continue;
        }
        if (w[0] == '#') {
            const uint64_t t = std::stoull(w.substr(1));
            if (haveTime && t <= now) {
                f.error = "time " + w + " is not after " + std::to_string(now);
                return f;
            }
            now = t;
            haveTime = true;
            f.times.push_back(t);
            continue;
        }
        if (w == "$dumpvars") {
            f.dumpvars = true;
            continue;
        }
        if (w == "$end")
            continue;
        if (w == "$comment") {
            skipTo(nullptr);
            continue;
        }
        if (!haveTime) {
            f.error = "a value before the first time";
            return f;
        }
        VcdChange c;
        c.time = now;
        if (w[0] == 'b' || w[0] == 'B') {
            c.value = w.substr(1);
            words >> c.id;
        } else {
            c.value = w.substr(0, 1);
            c.id = w.substr(1);
        }
        auto it = f.byId.find(c.id);
        if (it == f.byId.end()) {
            f.error = "unknown id " + c.id;
            return f;
        }
        if (c.value != "x" && c.value != "z" &&
            static_cast<int>(c.value.size()) > it->second.width) {
            f.error = "value wider than " + it->second.path;
            return f;
        }
        // Value changes only: the same wire never gets the value it already had (the dump of
        // every value at the start aside).
        if (f.times.size() > 1) {
            auto prev = last.find(c.id);
            if (prev != last.end() && prev->second == c.value) {
                f.error = "unchanged value written for " + it->second.path;
                return f;
            }
        }
        last[c.id] = c.value;
        f.changes.push_back(c);
    }
    return f;
}

std::filesystem::path TempVcd(const std::string& name)
{
    const auto dir = std::filesystem::temp_directory_path() / "peekaboo-waveform-test";
    std::filesystem::create_directories(dir);
    return dir / name;
}

// --- a synthetic DMA record ----------------------------------------------------------------------

constexpr int kHc = 288;
constexpr int kVc = 1000;
constexpr int kLines = 312;
constexpr int kLineCC = 227;
constexpr uint64_t kFrameCC = static_cast<uint64_t>(kLines) * kLineCC; // 70,824

// A frame as PuAE leaves its record: cleared slots, refresh on every line, an hsync mark one past
// each line's last clock and the vsync mark at slot 0 of the row after the last line.
struct SyntheticFrame
{
    std::vector<AmigaEmulator::DmaSlotRecord> rec;
    std::vector<AmigaEmulator::CpuTraceEntry> trace;
    std::vector<AmigaEmulator::RegWriteEvent> writes;

    SyntheticFrame() : rec(static_cast<size_t>(kHc) * kVc)
    {
        for (auto& r : rec) {
            r = AmigaEmulator::DmaSlotRecord{};
            r.reg = 0xFFFF;
            r.hpos = -1;
            r.cf_reg = 0xFFFF;
            r.addr = 0xFFFFFFFFu;
        }
        for (int v = 0; v < kLines; ++v) {
            Slot(v, kLineCC).end = true;
            for (int i = 0; i < 4; ++i) {
                auto& r = Slot(v, 3 + 2 * i);
                r.type = 1;
                r.reg = 0x1FE;
                r.addr = static_cast<uint32_t>(v * 4 + i);
                r.extra = static_cast<uint16_t>(i);
            }
        }
        Slot(kLines, 0).end = true;
    }

    AmigaEmulator::DmaSlotRecord& Slot(int v, int h)
    {
        return rec[static_cast<size_t>(v) * kHc + static_cast<size_t>(h)];
    }

    void CpuRead(int v, int h, uint32_t addr, uint16_t value, bool fetch)
    {
        auto& r = Slot(v, h);
        r.type = 2;
        r.reg = 0x1002;
        r.addr = addr;
        r.dat = value;
        r.size = 2;
        r.extra = fetch ? 0 : 1;
        r.ipl = 3;
        r.intlev = 2;
    }

    WaveformFrame Frame(uint64_t number, bool whole = true)
    {
        WaveformFrame f;
        f.frame = number;
        f.whole = whole;
        f.records = rec.data();
        f.hposCount = kHc;
        f.vposCount = kVc;
        f.haveCycles = true;
        f.startCycle = static_cast<uint32_t>(1000 + number * kFrameCC);
        f.endCycle = static_cast<uint32_t>(1000 + (number + 1) * kFrameCC);
        f.trace = trace.empty() ? nullptr : trace.data();
        f.traceCount = static_cast<int>(trace.size());
        f.writes = writes.empty() ? nullptr : writes.data();
        f.writeCount = static_cast<int>(writes.size());
        return f;
    }
};

WaveformOptions Options(const std::filesystem::path& path)
{
    WaveformOptions o;
    o.path = path.string();
    o.cycleExact = true;
    o.producer = "WaveformCaptureTest";
    return o;
}

uint64_t Ps(uint64_t cck) { return CckToPicoseconds(cck, 3546895); }

// --- the writer --------------------------------------------------------------------------------

TEST(VcdWriter, WritesAHeaderAndOnlyTheValuesThatChange)
{
    const auto path = TempVcd("writer.vcd");
    VcdWriter w;
    w.PushScope("bus");
    const int bit = w.AddWire("bit", 1);
    const int word = w.AddWire("word", 16);
    w.PopScope();
    const int top = w.AddWire("top", 4);
    VcdWriter::Header h;
    h.version = "test";
    h.comment = "two lines\nof comment";
    h.timescale = "1ps";
    h.topScope = "amiga";
    std::string error;
    ASSERT_TRUE(w.Begin(path, h, error)) << error;

    w.Set(bit, 0);
    w.Set(word, 0x1234);
    w.SetX(top);
    w.Emit(0);
    w.Set(bit, 0); // unchanged: nothing written, no time either
    w.Set(word, 0x1234);
    w.Emit(10);
    w.Set(bit, 1);
    w.SetZ(word);
    w.Emit(20);
    w.Set(top, 0x1F); // cut to 4 bits
    w.Emit(15);       // earlier than the last: written at 20
    w.Emit(30, /*stamp=*/true);
    ASSERT_TRUE(w.Close(error)) << error;
    EXPECT_EQ(w.TimesClamped(), 1u);

    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    // The clamped Emit wrote its change under the time already open, not as "#15" or "#20" again.
    EXPECT_EQ(text.str().find("#15"), std::string::npos);
    EXPECT_EQ(text.str().find("#10"), std::string::npos);

    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_EQ(f.timescale, "1ps");
    EXPECT_TRUE(f.dumpvars);
    ASSERT_NE(f.Var("amiga.bus.bit"), nullptr);
    ASSERT_NE(f.Var("amiga.bus.word"), nullptr);
    ASSERT_NE(f.Var("amiga.top"), nullptr);
    EXPECT_EQ(f.Var("amiga.bus.word")->width, 16);
    EXPECT_EQ(f.times, (std::vector<uint64_t>{0, 20, 30}));
    EXPECT_EQ(f.At("amiga.bus.bit", 0), "0");
    EXPECT_EQ(f.At("amiga.bus.word", 0), "1001000110100");
    EXPECT_EQ(f.At("amiga.top", 0), "x");
    EXPECT_EQ(f.At("amiga.bus.bit", 20), "1");
    EXPECT_EQ(f.At("amiga.bus.word", 20), "z");
    EXPECT_EQ(f.At("amiga.top", 20), "1111");
}

TEST(VcdWriter, IdentifiersArePrintableAndUnique)
{
    std::set<std::string> seen;
    for (int i = 0; i < 20000; ++i) {
        const std::string id = VcdWriter::IdentifierFor(i);
        for (char c : id)
            ASSERT_TRUE(c >= '!' && c <= '~') << i;
        ASSERT_TRUE(seen.insert(id).second) << i;
    }
    EXPECT_EQ(VcdWriter::IdentifierFor(0), "!");
    EXPECT_EQ(VcdWriter::IdentifierFor(93), "~");
}

TEST(WaveformTime, ColourClocksArePicosecondsWithoutDrift)
{
    EXPECT_EQ(CckToPicoseconds(0, 3546895), 0u);
    EXPECT_EQ(CckToPicoseconds(1, 3546895), 281937u); // 281,936.7 ps
    EXPECT_EQ(CckToPicoseconds(3546895, 3546895), 1000000000000ull);
    EXPECT_EQ(CckToPicoseconds(3579545, 3579545), 1000000000000ull);
    // A minute of PAL colour clocks lands on the second exactly: nothing accumulates.
    EXPECT_EQ(CckToPicoseconds(60ull * 3546895, 3546895), 60000000000000ull);
    for (uint64_t n = 1; n < 2000; ++n) {
        const uint64_t step = CckToPicoseconds(n, 3546895) - CckToPicoseconds(n - 1, 3546895);
        ASSERT_TRUE(step == 281936 || step == 281937) << n;
    }
}

// --- geometry and triggers ---------------------------------------------------------------------

TEST(WaveformGeometry, ReadsTheLinesAndClocksFromTheRecordsOwnMarks)
{
    SyntheticFrame s;
    s.Slot(100, kLineCC).end = false;    // line 100 lost its hsync mark ...
    s.Slot(100, kLineCC + 1).end = true; // ... and is a clock longer
    const auto g = DeriveWaveGeometry(s.rec.data(), kHc, kVc);
    EXPECT_EQ(g.lines, kLines);
    EXPECT_EQ(g.lineCC[0], kLineCC);
    EXPECT_EQ(g.lineCC[100], kLineCC + 1);
    EXPECT_EQ(g.total, kFrameCC + 1);
    EXPECT_EQ(g.Offset(101, 0), 101u * kLineCC + 1);
}

TEST(WaveformGeometry, WithoutMarksALineIs227ClocksOr228WhenLong)
{
    SyntheticFrame s;
    for (int v = 0; v <= kLines; ++v)
        for (int h = 0; h < kHc; ++h)
            s.Slot(v, h).end = false;
    s.Slot(7, 5).evt |= 0x00080000; // LOL: a long NTSC line
    const auto g = DeriveWaveGeometry(s.rec.data(), kHc, kVc);
    EXPECT_EQ(g.lines, kLines); // the last line with anything in it
    EXPECT_EQ(g.lineCC[6], 227);
    EXPECT_EQ(g.lineCC[7], 228);
}

TEST(WaveformTrigger, NowBeamAndPcOverOneFrame)
{
    SyntheticFrame s;
    AmigaEmulator::CpuTraceEntry e{};
    e.vpos = 40;
    e.hpos = 12;
    e.pc = 0x00FC00D2;
    s.trace.push_back(e);
    e.vpos = 41;
    e.hpos = 7;
    e.pc = 0x00C01234;
    s.trace.push_back(e);
    e.vpos = 90;
    e.hpos = 9;
    s.trace.push_back(e); // the same PC again: the first one counts
    const auto f = s.Frame(5);
    const auto g = DeriveWaveGeometry(f.records, kHc, kVc);

    WaveformOptions o;
    o.trigger = WaveTrigger::Now;
    auto t = FindWaveTrigger(o, f, g);
    ASSERT_TRUE(t);
    EXPECT_EQ(*t, (BeamPoint{0, 0}));

    o.fromFrame = 6; // not before frame 6
    EXPECT_FALSE(FindWaveTrigger(o, f, g));
    o.fromFrame = 0;

    o.trigger = WaveTrigger::Beam;
    o.line = 100;
    o.hpos = 300; // past the line: its last clock
    t = FindWaveTrigger(o, f, g);
    ASSERT_TRUE(t);
    EXPECT_EQ(*t, (BeamPoint{100, kLineCC - 1}));
    o.line = 312; // the long field's extra line: not in this frame
    EXPECT_FALSE(FindWaveTrigger(o, f, g));

    o.trigger = WaveTrigger::Pc;
    o.pc = 0x00C01234;
    t = FindWaveTrigger(o, f, g);
    ASSERT_TRUE(t);
    EXPECT_EQ(*t, (BeamPoint{41, 7}));
    o.pc = 0x00C01236;
    EXPECT_FALSE(FindWaveTrigger(o, f, g));

    // A frame the record does not cover whole is never a trigger.
    o.trigger = WaveTrigger::Now;
    EXPECT_FALSE(FindWaveTrigger(o, s.Frame(5, /*whole=*/false), g));
}

TEST(WaveformOptionsCheck, NeedsABoundAPathAndASaneSize)
{
    WaveformOptions o;
    std::string error;
    EXPECT_FALSE(ValidateWaveformOptions(o, error)); // no path
    o.path = "x.vcd";
    EXPECT_TRUE(ValidateWaveformOptions(o, error)) << error;
    o.frames = 0;
    EXPECT_FALSE(ValidateWaveformOptions(o, error)); // no bound
    o.clocks = 1000;
    EXPECT_TRUE(ValidateWaveformOptions(o, error)) << error;
    o.frames = kMaxWaveformFrames + 1;
    EXPECT_FALSE(ValidateWaveformOptions(o, error));
}

// --- captures over the synthetic record --------------------------------------------------------

TEST(WaveformCapture, NowTwoFramesWrapsTheBeamAtTheLineAndTheFrame)
{
    const auto path = TempVcd("now.vcd");
    SyntheticFrame s;
    s.CpuRead(10, 20, 0x00C014, 0x4E75, /*fetch=*/true);
    auto& cop = s.Slot(20, 30);
    cop.type = 3;
    cop.reg = 0x08C;
    cop.addr = 0x000420;
    cop.dat = 0x2C01;
    auto& aud = s.Slot(30, 13);
    aud.type = 4;
    aud.reg = 0x0BA;
    aud.extra = 1;
    aud.addr = 0x012000;
    aud.dat = 0x7F80;
    AmigaEmulator::RegWriteEvent w{};
    w.vpos = 50;
    w.hpos = 60;
    w.reg = 0x180;
    w.value = 0x0F00;
    w.pc = 0x0420;
    w.fromCopper = true;
    s.writes.push_back(w);

    WaveformOptions o = Options(path);
    o.frames = 2;
    WaveformCapture c;
    std::string error;
    ASSERT_TRUE(c.Start(o, error)) << error;
    c.OnFrame(s.Frame(1, /*whole=*/false)); // recording was switched on mid-frame: not yet
    EXPECT_EQ(c.Status().state, WaveState::Armed);
    c.OnFrame(s.Frame(2));
    EXPECT_EQ(c.Status().state, WaveState::Recording);
    c.OnFrame(s.Frame(3));
    const auto st = c.Status();
    EXPECT_EQ(st.state, WaveState::Done);
    EXPECT_EQ(st.triggerFrame, 2u);
    EXPECT_EQ(st.framesWritten, 2u);
    EXPECT_EQ(st.clocks, 2 * kFrameCC);
    EXPECT_EQ(st.gaps, 0u);
    EXPECT_EQ(st.lengthMismatches, 0u);

    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_EQ(f.timescale, "1ps");
    EXPECT_NE(f.comment.find("3546895"), std::string::npos);
    ASSERT_FALSE(f.times.empty());
    EXPECT_EQ(f.times.front(), 0u);
    EXPECT_EQ(f.times.back(), Ps(2 * kFrameCC)); // the end stamp

    // hpos runs 0..226 and wraps; vpos 0..311 and wraps at the frame.
    long long maxH = 0, maxV = 0;
    int hWraps = 0, vWraps = 0;
    long long prevH = -1, prevV = -1;
    for (const auto& c2 : f.Of("amiga.beam.hpos")) {
        const long long h = VcdFile::Num(c2.value);
        maxH = std::max(maxH, h);
        if (prevH >= 0 && h < prevH)
            ++hWraps;
        prevH = h;
    }
    for (const auto& c2 : f.Of("amiga.beam.vpos")) {
        const long long v = VcdFile::Num(c2.value);
        maxV = std::max(maxV, v);
        if (prevV >= 0 && v < prevV) {
            ++vWraps;
            EXPECT_EQ(c2.time, Ps(kFrameCC)); // frame 3 starts one frame after the trigger
        }
        prevV = v;
    }
    EXPECT_EQ(maxH, kLineCC - 1);
    EXPECT_EQ(maxV, kLines - 1);
    EXPECT_EQ(hWraps, 2 * kLines - 1);
    EXPECT_EQ(vWraps, 1);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.frame", 0)), 2);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.frame", Ps(kFrameCC))), 3);

    // The CPU's instruction fetch at 10,20 and nothing the clock after.
    const uint64_t cpuAt = Ps(10 * kLineCC + 20);
    EXPECT_EQ(f.At("amiga.bus.cpu", cpuAt), "1");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.bus.owner", cpuAt)), 2);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.bus.addr", cpuAt)), 0x00C014);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.bus.data", cpuAt)), 0x4E75);
    EXPECT_EQ(f.At("amiga.cpu.rd", cpuAt), "1");
    EXPECT_EQ(f.At("amiga.cpu.ifetch", cpuAt), "1");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.cpu.size", cpuAt)), 2);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.cpu.ipl", cpuAt)), 3);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.cpu.imask", cpuAt)), 2);
    EXPECT_EQ(f.At("amiga.bus.cpu", Ps(10 * kLineCC + 21)), "0");
    EXPECT_EQ(f.At("amiga.bus.addr", Ps(10 * kLineCC + 21)), "z");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.cpu.ipl", Ps(10 * kLineCC + 21))), 3); // held

    // Refresh owns slots 3, 5, 7, 9 of every line.
    EXPECT_EQ(f.At("amiga.bus.refresh", Ps(3)), "1");
    EXPECT_EQ(f.At("amiga.bus.refresh", Ps(4)), "0");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.bus.channel", Ps(kLineCC + 7))), 2);

    // The Copper's fetch, the audio DMA on channel 1, the register write.
    EXPECT_EQ(f.At("amiga.bus.copper", Ps(20 * kLineCC + 30)), "1");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.copper.addr", Ps(20 * kLineCC + 30))), 0x420);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.copper.word", Ps(25 * kLineCC))), 0x2C01); // held
    EXPECT_EQ(f.At("amiga.audio.aud1", Ps(30 * kLineCC + 13)), "1");
    EXPECT_EQ(f.At("amiga.audio.aud0", Ps(30 * kLineCC + 13)), "0");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.audio.aud1_dat", Ps(31 * kLineCC))), 0x7F80);
    EXPECT_EQ(f.At("amiga.regs.write", Ps(50 * kLineCC + 60)), "1");
    EXPECT_EQ(f.At("amiga.regs.write", Ps(50 * kLineCC + 61)), "0");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.regs.reg", Ps(50 * kLineCC + 60))), 0x180);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.regs.data", Ps(50 * kLineCC + 60))), 0x0F00);
    EXPECT_EQ(f.At("amiga.regs.by_copper", Ps(50 * kLineCC + 60)), "1");
    EXPECT_EQ(f.At("amiga.beam.gap", Ps(1000)), "0");
}

TEST(WaveformCapture, APcTriggerStartsAtItsInstructionAndRunsAFrameOn)
{
    const auto path = TempVcd("pc.vcd");
    SyntheticFrame quiet;
    SyntheticFrame hit;
    AmigaEmulator::CpuTraceEntry e{};
    e.vpos = 10;
    e.hpos = 5;
    e.pc = 0x00001234;
    hit.trace.push_back(e);

    WaveformOptions o = Options(path);
    o.trigger = WaveTrigger::Pc;
    o.pc = 0x1234;
    o.frames = 1;
    WaveformCapture c;
    std::string error;
    ASSERT_TRUE(c.Start(o, error)) << error;
    c.OnFrame(quiet.Frame(1));
    c.OnFrame(quiet.Frame(2));
    EXPECT_EQ(c.Status().state, WaveState::Armed);
    EXPECT_EQ(c.Status().framesWatched, 2u);
    c.OnFrame(hit.Frame(3));
    EXPECT_EQ(c.Status().state, WaveState::Recording);
    c.OnFrame(quiet.Frame(4));
    const auto st = c.Status();
    EXPECT_EQ(st.state, WaveState::Done);
    EXPECT_EQ(st.triggerFrame, 3u);
    EXPECT_EQ(st.triggerLine, 10);
    EXPECT_EQ(st.triggerHpos, 5);
    EXPECT_EQ(st.clocks, kFrameCC); // to the same beam position a frame on
    EXPECT_EQ(st.framesWritten, 2u);

    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.vpos", 0)), 10);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.hpos", 0)), 5);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.cpu.pc", 0)), 0x1234);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.frame", 0)), 3);
    EXPECT_EQ(f.times.back(), Ps(kFrameCC));
    // The last clock written is frame 4's 10,4.
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.vpos", Ps(kFrameCC - 1))), 10);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.hpos", Ps(kFrameCC - 1))), 4);
}

TEST(WaveformCapture, ABeamTriggerWithAClockBoundStopsInsideTheFrame)
{
    const auto path = TempVcd("beam.vcd");
    SyntheticFrame s;
    WaveformOptions o = Options(path);
    o.trigger = WaveTrigger::Beam;
    o.line = 100;
    o.hpos = 0;
    o.frames = 0;
    o.clocks = 500;
    WaveformCapture c;
    std::string error;
    ASSERT_TRUE(c.Start(o, error)) << error;
    c.OnFrame(s.Frame(1));
    const auto st = c.Status();
    EXPECT_EQ(st.state, WaveState::Done);
    EXPECT_EQ(st.clocks, 500u);
    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.vpos", 0)), 100);
    EXPECT_EQ(f.times.back(), Ps(500));
    // 500 clocks from 100,0: the last one written is line 102's clock 45.
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.vpos", Ps(499))), 102);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.hpos", Ps(499))), 499 - 2 * kLineCC);
}

TEST(WaveformCapture, AFrameNotRecordedWholeIsAnExplicitGap)
{
    const auto path = TempVcd("gap.vcd");
    SyntheticFrame s;
    s.CpuRead(0, 1, 0x100, 0x1111, false);
    WaveformOptions o = Options(path);
    o.frames = 3;
    WaveformCapture c;
    std::string error;
    ASSERT_TRUE(c.Start(o, error)) << error;
    c.OnFrame(s.Frame(10));
    c.OnFrame(s.Frame(11, /*whole=*/false)); // recording dropped for part of it
    c.OnFrame(s.Frame(12));
    const auto st = c.Status();
    EXPECT_EQ(st.state, WaveState::Done);
    EXPECT_EQ(st.gaps, 1u);
    EXPECT_EQ(st.gapFrames, 1u);
    EXPECT_EQ(st.framesWritten, 2u);
    EXPECT_EQ(st.clocks, 3 * kFrameCC);

    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_EQ(f.At("amiga.beam.gap", Ps(kFrameCC) - 1), "0");
    EXPECT_EQ(f.At("amiga.beam.gap", Ps(kFrameCC)), "1");
    EXPECT_EQ(f.At("amiga.bus.owner", Ps(kFrameCC + 500)), "x");
    EXPECT_EQ(f.At("amiga.beam.vpos", Ps(kFrameCC + 500)), "x");
    EXPECT_EQ(f.At("amiga.beam.gap", Ps(2 * kFrameCC)), "0");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.frame", Ps(2 * kFrameCC))), 12);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.vpos", Ps(2 * kFrameCC))), 0);
    EXPECT_EQ(VcdFile::Num(f.At("amiga.bus.data", Ps(2 * kFrameCC + 1))), 0x1111);
}

TEST(WaveformCapture, FramesThatNeverReachedTheHookAreAGapOfTheirLength)
{
    const auto path = TempVcd("missed.vcd");
    SyntheticFrame s;
    WaveformOptions o = Options(path);
    o.frames = 4;
    WaveformCapture c;
    std::string error;
    ASSERT_TRUE(c.Start(o, error)) << error;
    c.OnFrame(s.Frame(1));
    c.OnFrame(s.Frame(3)); // frame 2 was never handed over
    c.OnFrame(s.Frame(4));
    c.OnFrame(s.Frame(5));
    const auto st = c.Status();
    EXPECT_EQ(st.state, WaveState::Done);
    EXPECT_EQ(st.gaps, 1u);
    EXPECT_EQ(st.gapFrames, 1u);
    EXPECT_EQ(st.framesWritten, 3u);
    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_EQ(f.At("amiga.beam.gap", Ps(kFrameCC)), "1");
    // Frame 3 sits where the clock counts put it: two frames after frame 1.
    EXPECT_EQ(f.At("amiga.beam.gap", Ps(2 * kFrameCC)), "0");
    EXPECT_EQ(VcdFile::Num(f.At("amiga.beam.frame", Ps(2 * kFrameCC))), 3);
    EXPECT_EQ(f.times.back(), Ps(4 * kFrameCC));
}

TEST(WaveformCapture, StoppingBeforeTheTriggerLeavesAHeaderOnly)
{
    const auto path = TempVcd("never.vcd");
    WaveformOptions o = Options(path);
    o.trigger = WaveTrigger::Pc;
    o.pc = 0xDEAD;
    WaveformCapture c;
    std::string error;
    ASSERT_TRUE(c.Start(o, error)) << error;
    SyntheticFrame s;
    c.OnFrame(s.Frame(1));
    const auto st = c.Stop();
    EXPECT_EQ(st.state, WaveState::Done);
    EXPECT_FALSE(st.triggered);
    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    EXPECT_TRUE(f.times.empty());
    EXPECT_NE(f.Var("amiga.bus.owner"), nullptr);
}

// --- a real A500 -----------------------------------------------------------------------------

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

TEST(WaveformCaptureRealCore, AnA500BootsBeamWiresWrapAtTheLineAndTheFrame)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath) ||
        !std::filesystem::is_regular_file(systemDirectory / "kick34005.A500"))
        GTEST_SKIP() << "needs the bundled core and kick34005.A500 in emulation/";
    // Heap allocated: AmigaEmulator is several megabytes. Muted: StartEmpty() opens a real host
    // playback device.
    auto emu = std::make_unique<AmigaEmulator>();
    emu->SetMuted(true);
    emu->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emu->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu->LoadCore(corePath.string()));
    ASSERT_TRUE(emu->StartEmpty());
    for (int i = 0; i < 50; ++i)
        emu->StepOneFrame(false);

    const auto path = TempVcd("a500.vcd");
    WaveformOptions o;
    o.path = path.string();
    o.frames = 3;
    std::string error;
    ASSERT_TRUE(emu->StartWaveform(o, error)) << error;
    EXPECT_TRUE(emu->IsWaveformActive());
    EXPECT_NE(emu->GetDebugDma(), 0);
    EXPECT_TRUE(emu->IsCpuTraceEnabled());
    for (int i = 0; i < 10 && emu->IsWaveformActive(); ++i)
        emu->StepOneFrame(false);
    const auto st = emu->GetWaveformStatus();
    ASSERT_EQ(st.state, WaveState::Done) << st.error;
    EXPECT_EQ(st.framesWritten, 3u);
    EXPECT_EQ(st.gaps, 0u);
    EXPECT_EQ(st.lengthMismatches, 0u) << "the record's lines disagree with the clock count";
    // It put back what it turned on.
    EXPECT_EQ(emu->GetDebugDma(), 0);
    EXPECT_FALSE(emu->IsCpuTraceEnabled());

    const VcdFile f = ReadVcd(path);
    ASSERT_TRUE(f.error.empty()) << f.error;
    long long maxH = 0, maxV = 0;
    int vWraps = 0;
    long long prevH = -1, prevV = -1;
    std::set<long long> lineEnds; // the hpos each line ended on
    for (const auto& c : f.Of("amiga.beam.hpos")) {
        const long long h = VcdFile::Num(c.value);
        if (prevH >= 0 && h < prevH)
            lineEnds.insert(prevH);
        maxH = std::max(maxH, h);
        prevH = h;
    }
    std::vector<long long> frameEnds;
    for (const auto& c : f.Of("amiga.beam.vpos")) {
        const long long v = VcdFile::Num(c.value);
        if (prevV >= 0 && v < prevV) {
            ++vWraps;
            frameEnds.push_back(prevV);
        }
        maxV = std::max(maxV, v);
        prevV = v;
    }
    // A PAL line is 227 colour clocks (0-226); a PAL frame 312 lines, or 313 in a long field.
    EXPECT_EQ(maxH, 226);
    EXPECT_EQ(lineEnds, (std::set<long long>{226}));
    EXPECT_EQ(vWraps, 2);
    for (long long end : frameEnds)
        EXPECT_TRUE(end == 311 || end == 312) << end;
    EXPECT_TRUE(maxV == 311 || maxV == 312) << maxV;
    // The end stamp: three frames of colour clocks.
    EXPECT_GE(st.clocks, 3u * 312 * 227);
    EXPECT_LE(st.clocks, 3u * 313 * 227);
    EXPECT_EQ(f.times.back(), Ps(st.clocks));

    // Refresh on every line; Kickstart's CPU in chip RAM on a cycle-exact A500.
    EXPECT_FALSE(f.Of("amiga.bus.refresh").empty());
    if (emu->IsCpuWaitCycleExact()) {
        bool cpu = false;
        for (const auto& c : f.Of("amiga.bus.cpu"))
            cpu = cpu || c.value == "1";
        EXPECT_TRUE(cpu) << "no CPU chip-bus access in three frames";
    }

    // record_waveform over MCP: a beam trigger bounded by colour clocks.
    McpHost host;
    host.emulator = [&emu]() { return emu.get(); };
    EXPECT_FALSE(DispatchMcpWaveformTool("get_dma_slots", nlohmann::json::object(), host));
    auto r = DispatchMcpWaveformTool("record_waveform", {{"action", "status"}}, host);
    ASSERT_TRUE(r);
    EXPECT_EQ((*r)["state"], "done");
    EXPECT_EQ((*r)["framesWritten"], 3);
    const auto beamPath = TempVcd("a500-beam.vcd");
    r = DispatchMcpWaveformTool("record_waveform",
                                {{"action", "start"},
                                 {"path", beamPath.string()},
                                 {"trigger", "beam"},
                                 {"line", 100},
                                 {"hpos", 20},
                                 {"clocks", 500}},
                                host);
    ASSERT_TRUE(r);
    ASSERT_FALSE(r->contains("error")) << r->dump();
    EXPECT_EQ((*r)["state"], "armed");
    for (int i = 0; i < 5 && emu->IsWaveformActive(); ++i)
        emu->StepOneFrame(false);
    r = DispatchMcpWaveformTool("record_waveform", {{"action", "status"}}, host);
    ASSERT_TRUE(r);
    EXPECT_EQ((*r)["state"], "done") << r->dump();
    EXPECT_EQ((*r)["colourClocks"], 500);
    EXPECT_EQ((*r)["triggerLine"], 100);
    EXPECT_EQ((*r)["triggerHpos"], 20);
    const VcdFile g = ReadVcd(beamPath);
    ASSERT_TRUE(g.error.empty()) << g.error;
    ASSERT_FALSE(g.Of("amiga.beam.vpos").empty());
    EXPECT_EQ(VcdFile::Num(g.Of("amiga.beam.vpos").front().value), 100);
    EXPECT_EQ(VcdFile::Num(g.Of("amiga.beam.hpos").front().value), 20);
    EXPECT_EQ(g.times.back(), Ps(500));
    r = DispatchMcpWaveformTool("record_waveform", {{"action", "stop"}}, host);
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->contains("error")); // nothing running
    emu->UnloadCore();
}

// --- The console's WAVE ----------------------------------------------------------------------

TEST(WaveformConsole, StartParsesTheTriggerTheBoundsAndTheFile)
{
    ArMemoryAccess mem;
    ArHost host;
    std::optional<WaveformOptions> got;
    WaveformStatus status;
    host.waveformStart = [&](const WaveformOptions& o, std::string&) {
        got = o;
        status.state = WaveState::Armed;
        status.path = o.path;
        status.trigger = DescribeWaveformOptions(o);
        return true;
    };
    host.waveformStop = [&]() {
        status.state = WaveState::Done;
        return status;
    };
    host.waveformStatus = [&]() { return status; };
    ArCommandInterpreter interp(&mem, std::move(host));
    std::vector<std::string> out;
    interp.emitLine = [&out](const ArLine& l) { out.push_back(l.text); };
    auto run = [&](const std::string& line) {
        out.clear();
        got.reset();
        interp.ExecuteLine(line);
        std::string all;
        for (const auto& l : out)
            all += l + "\n";
        return all;
    };

    EXPECT_NE(run("WAVE").find("Waveform idle"), std::string::npos);

    // Beam positions are hex like BL's, counts decimal like frame numbers.
    run("WAVE START BEAM !100 !40 FRAMES 2 \"C:/a b/out.vcd\"");
    ASSERT_TRUE(got);
    EXPECT_EQ(got->trigger, WaveTrigger::Beam);
    EXPECT_EQ(got->line, 100);
    EXPECT_EQ(got->hpos, 40);
    EXPECT_EQ(got->frames, 2u);
    EXPECT_EQ(got->clocks, 0u);
    EXPECT_EQ(got->path, "C:/a b/out.vcd");

    // A beam line with no hpos: the next token is the file.
    run("WAVE START BEAM 2C x.vcd");
    ASSERT_TRUE(got);
    EXPECT_EQ(got->line, 0x2C);
    EXPECT_EQ(got->hpos, 0);
    EXPECT_EQ(got->path, "x.vcd");

    run("wave start pc fc00d2 from 50 x.vcd");
    ASSERT_TRUE(got);
    EXPECT_EQ(got->trigger, WaveTrigger::Pc);
    EXPECT_EQ(got->pc, 0xFC00D2u);
    EXPECT_EQ(got->fromFrame, 50u);
    EXPECT_EQ(got->frames, 1u); // the default

    // CLOCKS alone is the only bound; with FRAMES both are.
    run("WAVE START CLOCKS 5000 x.vcd");
    ASSERT_TRUE(got);
    EXPECT_EQ(got->trigger, WaveTrigger::Now);
    EXPECT_EQ(got->frames, 0u);
    EXPECT_EQ(got->clocks, 5000u);
    run("WAVE START FRAMES 3 CLOCKS 5000 x.vcd");
    ASSERT_TRUE(got);
    EXPECT_EQ(got->frames, 3u);
    EXPECT_EQ(got->clocks, 5000u);

    EXPECT_NE(run("WAVE STATUS").find("armed"), std::string::npos);
    EXPECT_NE(run("WAVE STOP").find("done"), std::string::npos);
    EXPECT_NE(run("WAVE STOP").find("Error"), std::string::npos); // nothing running

    // No file, a bad address, a word it does not know: an error, nothing started.
    EXPECT_NE(run("WAVE START NOW").find("Error"), std::string::npos);
    EXPECT_FALSE(got);
    EXPECT_NE(run("WAVE START PC zz x.vcd").find("Error"), std::string::npos);
    EXPECT_FALSE(got);
    EXPECT_NE(run("WAVE START SOON x.vcd").find("Usage"), std::string::npos);
    EXPECT_FALSE(got);
}

} // namespace

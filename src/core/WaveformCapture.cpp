#include "WaveformCapture.h"

#include <algorithm>
#include <ctime>

#include <fmt/format.h>

namespace adm::core {

namespace {

// PuAE's DMA_EVENT_* / DMA_EVENT2_* bits (sources/src/include/debug.h), read, not copied logic -
// the same way CopperRaster reads them.
constexpr uint32_t kEvtBlitIrq = 1;
constexpr uint32_t kEvtBlitFinalD = 2;
constexpr uint32_t kEvtBlitIdle = 4; // DMA_EVENT_BLITSTARTFINISH: blitter.c marks idle cycles
constexpr uint32_t kEvtBplFetchUpdate = 8;
constexpr uint32_t kEvtCopperWake = 16;
constexpr uint32_t kEvtCpuIrq = 32;
constexpr uint32_t kEvtCopperWanted = 128;
constexpr uint32_t kEvtNooneGets = 256;
constexpr uint32_t kEvtCpuBlitterStolen = 1024;
constexpr uint32_t kEvtCopperSkip = 2048;
constexpr uint32_t kEvtDdfStrt = 4096;
constexpr uint32_t kEvtDdfStop = 8192;
constexpr uint32_t kEvtDdfStop2 = 16384;
constexpr uint32_t kEvtSpecial = 32768;
constexpr uint32_t kEvtVb = 0x00010000;
constexpr uint32_t kEvtVs = 0x00020000;
constexpr uint32_t kEvtLof = 0x00040000;
constexpr uint32_t kEvtLol = 0x00080000;
constexpr uint32_t kEvtHbs = 0x00100000;
constexpr uint32_t kEvtHbe = 0x00200000;
constexpr uint32_t kEvtHdiws = 0x00400000;
constexpr uint32_t kEvtHdiwe = 0x00800000;
constexpr uint32_t kEvtVdiw = 0x01000000;
constexpr uint32_t kEvtHss = 0x02000000;
constexpr uint32_t kEvtHse = 0x04000000;
constexpr uint32_t kEvtCiaaIrq = 0x08000000;
constexpr uint32_t kEvtCiabIrq = 0x10000000;
constexpr uint32_t kEvtCpuStop = 0x20000000;
constexpr uint32_t kEvtCpuStopIpl = 0x40000000;
constexpr uint32_t kEvtCpuIns = 0x80000000;
constexpr uint32_t kEvt2Ipl = 1;
constexpr uint32_t kEvt2IplSample = 2;
constexpr uint32_t kEvt2CopperUse = 4;

// Line-level states PuAE records once a line, at REFRESH_FIRST_HPOS (3) or 2 after it.
constexpr uint32_t kRowLevels = kEvtVb | kEvtVs | kEvtVdiw | kEvtLof | kEvtLol;
constexpr int kRowLevelHpos = 3;

constexpr int kDefaultLineCC = 227;
constexpr int64_t kX = -1;
constexpr int64_t kZ = -2;
constexpr int64_t kUnset = -3;

bool InCustomChips(uint32_t addr) { return (addr & 0xFFF000u) == 0xDFF000u; }

std::string Now()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

} // namespace

WaveGeometry DeriveWaveGeometry(const AmigaEmulator::DmaSlotRecord* records, int hposCount,
                                int vposCount)
{
    WaveGeometry g;
    if (!records || hposCount <= 0 || vposCount <= 0)
        return g;
    auto row = [&](int v) { return &records[static_cast<size_t>(v) * hposCount]; };
    auto rowEmpty = [&](int v) {
        const auto* r = row(v);
        for (int h = 0; h < hposCount; ++h)
            if (r[h].type != 0 || r[h].reg != 0xFFFF || r[h].evt != 0)
                return false;
        return true;
    };

    // record_dma_vsync marks slot 0 of the row after the frame's last line.
    for (int v = 1; v < vposCount; ++v) {
        if (row(v)[0].end && rowEmpty(v)) {
            g.lines = v;
            break;
        }
    }
    if (g.lines == 0) {
        for (int v = vposCount - 1; v >= 0; --v)
            if (!rowEmpty(v)) {
                g.lines = v + 1;
                break;
            }
    }
    if (g.lines == 0)
        return g;

    g.lineCC.resize(static_cast<size_t>(g.lines));
    g.lineStart.resize(static_cast<size_t>(g.lines));
    uint64_t at = 0;
    for (int v = 0; v < g.lines; ++v) {
        const auto* r = row(v);
        int cc = 0;
        // record_dma_hsync marks the slot one past the line's last clock.
        for (int h = 1; h < hposCount; ++h)
            if (r[h].end) {
                cc = h;
                break;
            }
        if (cc == 0) {
            cc = std::min(kDefaultLineCC, hposCount);
            for (int h = 0; h < std::min(hposCount, 16); ++h)
                if (r[h].evt & kEvtLol) {
                    cc = std::min(kDefaultLineCC + 1, hposCount);
                    break;
                }
        }
        g.lineCC[static_cast<size_t>(v)] = cc;
        g.lineStart[static_cast<size_t>(v)] = at;
        at += static_cast<uint64_t>(cc);
    }
    g.total = at;
    return g;
}

std::optional<BeamPoint> FindWaveTrigger(const WaveformOptions& o, const WaveformFrame& f,
                                         const WaveGeometry& g)
{
    if (!f.whole || !f.records || g.lines <= 0 || f.frame < o.fromFrame)
        return std::nullopt;
    auto clamp = [&g](int line, int hpos) {
        line = std::clamp(line, 0, g.lines - 1);
        hpos = std::clamp(hpos, 0, g.lineCC[static_cast<size_t>(line)] - 1);
        return BeamPoint{line, hpos};
    };
    switch (o.trigger) {
        case WaveTrigger::Now:
            return BeamPoint{0, 0};
        case WaveTrigger::Beam:
            if (o.line < 0 || o.line >= g.lines)
                return std::nullopt; // a line this frame does not have (a short field)
            return clamp(o.line, o.hpos);
        case WaveTrigger::Pc:
            for (int i = 0; f.trace && i < f.traceCount; ++i)
                if (f.trace[i].pc == o.pc)
                    return clamp(f.trace[i].vpos, f.trace[i].hpos);
            return std::nullopt;
    }
    return std::nullopt;
}

uint64_t CckToPicoseconds(uint64_t cck, uint64_t hz)
{
    if (hz == 0)
        return 0;
    constexpr uint64_t kPsPerSecond = 1000000000000ull;
    const uint64_t q = kPsPerSecond / hz;
    const uint64_t r = kPsPerSecond % hz;
    return cck * q + (cck * r + hz / 2) / hz;
}

std::string DescribeWaveformOptions(const WaveformOptions& o)
{
    std::string s;
    switch (o.trigger) {
        case WaveTrigger::Now:
            s = "now";
            break;
        case WaveTrigger::Pc:
            s = fmt::format("pc ${:08X}", o.pc);
            break;
        case WaveTrigger::Beam:
            s = fmt::format("beam {},{}", o.line, o.hpos);
            break;
    }
    if (o.fromFrame)
        s += fmt::format(" from frame {}", o.fromFrame);
    if (o.frames)
        s += fmt::format(", {} frame{}", o.frames, o.frames == 1 ? "" : "s");
    if (o.clocks)
        s += fmt::format("{} {} colour clocks", o.frames ? " or" : ",", o.clocks);
    return s;
}

bool ValidateWaveformOptions(const WaveformOptions& o, std::string& error)
{
    if (o.path.empty()) {
        error = "a .vcd file to write is needed";
        return false;
    }
    if (o.frames == 0 && o.clocks == 0) {
        error = "a capture needs a bound: frames, colour clocks or both";
        return false;
    }
    if (o.frames > kMaxWaveformFrames) {
        error = fmt::format("at most {} frames a capture (a busy frame is several MB of VCD)",
                            kMaxWaveformFrames);
        return false;
    }
    if (o.clocks > kMaxWaveformFrames * 72000) {
        error = fmt::format("at most {} colour clocks a capture", kMaxWaveformFrames * 72000);
        return false;
    }
    if (o.trigger == WaveTrigger::Beam && (o.line < 0 || o.hpos < 0 || o.line > 1000)) {
        error = "the beam position is a line (0-999) and a colour clock (0-227)";
        return false;
    }
    return true;
}

std::vector<std::string> DescribeWaveformStatus(const WaveformStatus& s)
{
    std::vector<std::string> lines;
    if (s.state == WaveState::Idle) {
        lines.push_back("idle: no capture yet");
        return lines;
    }
    lines.push_back(fmt::format("{}: {} -> {}", WaveStateName(s.state), s.trigger, s.path));
    if (s.triggered) {
        lines.push_back(fmt::format(
            "triggered in frame {} at {},{}; {} frame{} written, {} colour clocks, {} gap{}, "
            "{:.1f} MB",
            s.triggerFrame, s.triggerLine, s.triggerHpos, s.framesWritten,
            s.framesWritten == 1 ? "" : "s", s.clocks, s.gaps, s.gaps == 1 ? "" : "s",
            static_cast<double>(s.bytes) / (1024.0 * 1024.0)));
    } else if (s.state == WaveState::Armed) {
        lines.push_back(fmt::format("waiting for the trigger: {} frame{} watched", s.framesWatched,
                                    s.framesWatched == 1 ? "" : "s"));
    } else {
        lines.push_back("never triggered");
    }
    if (!s.error.empty())
        lines.push_back("error: " + s.error);
    for (const auto& n : s.notes)
        lines.push_back("note: " + n);
    return lines;
}

// --- WaveformCapture ---------------------------------------------------------------------------

void WaveformCapture::Declare()
{
    VcdWriter& v = m_vcd;
    m_w = Wires{};
    v.PushScope("beam");
    m_w.frame = v.AddWire("frame", 32);
    m_w.vpos = v.AddWire("vpos", 11);
    m_w.hpos = v.AddWire("hpos", 9);
    m_w.gap = v.AddWire("gap", 1);
    m_w.lof = v.AddWire("lof", 1);
    m_w.lol = v.AddWire("lol", 1);
    v.PopScope();

    v.PushScope("display");
    m_w.vb = v.AddWire("vb", 1);
    m_w.vs = v.AddWire("vs", 1);
    m_w.vdiw = v.AddWire("vdiw", 1);
    m_w.hdiw = v.AddWire("hdiw", 1);
    m_w.hblank = v.AddWire("hblank", 1);
    m_w.hsync = v.AddWire("hsync", 1);
    m_w.ddfstrt = v.AddWire("ddfstrt", 1);
    m_w.ddfstop = v.AddWire("ddfstop", 1);
    m_w.ddfstop2 = v.AddWire("ddfstop2", 1);
    m_w.bplFetch = v.AddWire("bpl_fetch_update", 1);
    v.PopScope();

    v.PushScope("bus");
    m_w.owner = v.AddWire("owner", 4);
    m_w.refresh = v.AddWire("refresh", 1);
    m_w.cpu = v.AddWire("cpu", 1);
    m_w.copper = v.AddWire("copper", 1);
    m_w.audio = v.AddWire("audio", 1);
    m_w.blitter = v.AddWire("blitter", 1);
    m_w.bitplane = v.AddWire("bitplane", 1);
    m_w.sprite = v.AddWire("sprite", 1);
    m_w.disk = v.AddWire("disk", 1);
    m_w.conflict = v.AddWire("conflict", 1);
    m_w.nooneGets = v.AddWire("noone_gets", 1);
    m_w.addr = v.AddWire("addr", 24);
    m_w.data = v.AddWire("data", 64);
    m_w.reg = v.AddWire("reg", 9);
    m_w.channel = v.AddWire("channel", 4);
    v.PopScope();

    v.PushScope("cpu");
    m_w.pc = v.AddWire("pc", 32);
    m_w.ins = v.AddWire("ins", 1);
    m_w.opcode = v.AddWire("opcode", 16);
    m_w.rd = v.AddWire("rd", 1);
    m_w.wr = v.AddWire("wr", 1);
    m_w.ifetch = v.AddWire("ifetch", 1);
    m_w.size = v.AddWire("size", 4);
    m_w.ipl = v.AddWire("ipl", 3);
    m_w.imask = v.AddWire("imask", 3);
    m_w.iplSample = v.AddWire("ipl_sample", 1);
    m_w.iplSampled = v.AddWire("ipl_sampled", 3);
    m_w.irq = v.AddWire("irq", 1);
    m_w.stop = v.AddWire("stop", 1);
    m_w.stopIpl = v.AddWire("stop_ipl", 1);
    m_w.stolen = v.AddWire("blitter_stolen", 1);
    v.PopScope();

    v.PushScope("copper");
    m_w.copAddr = v.AddWire("addr", 24);
    m_w.copWord = v.AddWire("word", 16);
    m_w.copKind = v.AddWire("kind", 2);
    m_w.copWaiting = v.AddWire("waiting", 1);
    m_w.copWake = v.AddWire("wake", 1);
    m_w.copSkip = v.AddWire("skip", 1);
    m_w.copWanted = v.AddWire("wanted", 1);
    m_w.copUse = v.AddWire("use", 1);
    m_w.copSpecial = v.AddWire("special", 1);
    v.PopScope();

    v.PushScope("blitter");
    m_w.bltCh = v.AddWire("channel", 2);
    m_w.bltFill = v.AddWire("fill", 1);
    m_w.bltLine = v.AddWire("line", 1);
    m_w.bltIrq = v.AddWire("irq", 1);
    m_w.bltFinalD = v.AddWire("final_d", 1);
    m_w.bltIdle = v.AddWire("idle", 1);
    v.PopScope();

    v.PushScope("audio");
    for (int ch = 0; ch < 4; ++ch)
        m_w.aud[ch] = v.AddWire(fmt::format("aud{}", ch), 1);
    for (int ch = 0; ch < 4; ++ch)
        m_w.audDat[ch] = v.AddWire(fmt::format("aud{}_dat", ch), 16);
    for (int ch = 0; ch < 4; ++ch)
        m_w.audPt[ch] = v.AddWire(fmt::format("aud{}_pt", ch), 24);
    v.PopScope();

    v.PushScope("regs");
    m_w.regWr = v.AddWire("write", 1);
    m_w.regWrReg = v.AddWire("reg", 9);
    m_w.regWrData = v.AddWire("data", 16);
    m_w.regWrCopper = v.AddWire("by_copper", 1);
    m_w.regWrPc = v.AddWire("pc", 32);
    v.PopScope();

    v.PushScope("cia");
    m_w.ciaWait = v.AddWire("wait", 1);
    m_w.ciaAccess = v.AddWire("access", 1);
    m_w.ciaSel = v.AddWire("sel", 2);
    m_w.ciaReg = v.AddWire("reg", 4);
    m_w.ciaRw = v.AddWire("write", 1);
    m_w.ciaData = v.AddWire("data", 16);
    m_w.ciaIrqA = v.AddWire("irq_a", 1);
    m_w.ciaIrqB = v.AddWire("irq_b", 1);
    v.PopScope();

    m_shadow.assign(m_vcd.VarCount(), kUnset);
}

void WaveformCapture::Put(int var, uint64_t value)
{
    if (var < 0)
        return;
    auto& s = m_shadow[static_cast<size_t>(var)];
    const auto v = static_cast<int64_t>(value & 0x7FFFFFFFFFFFFFFFull);
    if (s == v)
        return;
    s = v;
    m_vcd.Set(var, value);
}

void WaveformCapture::PutX(int var)
{
    if (var < 0)
        return;
    auto& s = m_shadow[static_cast<size_t>(var)];
    if (s == kX)
        return;
    s = kX;
    m_vcd.SetX(var);
}

void WaveformCapture::PutZ(int var)
{
    if (var < 0)
        return;
    auto& s = m_shadow[static_cast<size_t>(var)];
    if (s == kZ)
        return;
    s = kZ;
    m_vcd.SetZ(var);
}

void WaveformCapture::ApplyRowLevels(const AmigaEmulator::DmaSlotRecord* row, int hposCount)
{
    uint32_t levels = 0;
    for (int h = 0; h < hposCount; ++h)
        levels |= row[h].evt & kRowLevels;
    Put(m_w.vb, (levels & kEvtVb) != 0);
    Put(m_w.vs, (levels & kEvtVs) != 0);
    Put(m_w.vdiw, (levels & kEvtVdiw) != 0);
    Put(m_w.lof, (levels & kEvtLof) != 0);
    Put(m_w.lol, (levels & kEvtLol) != 0);
}

void WaveformCapture::ApplySlot(const AmigaEmulator::DmaSlotRecord& r, uint32_t lateEvents)
{
    const uint32_t evt = r.evt | lateEvents;
    const bool access = r.reg != 0xFFFF;
    int owner = access ? r.type : 0;
    if (owner < 0 || owner > dmarec::Conflict)
        owner = 0;

    // --- bus
    Put(m_w.owner, static_cast<uint64_t>(owner));
    Put(m_w.refresh, owner == dmarec::Refresh);
    Put(m_w.cpu, owner == dmarec::Cpu);
    Put(m_w.copper, owner == dmarec::Copper);
    Put(m_w.audio, owner == dmarec::Audio);
    Put(m_w.blitter, owner == dmarec::Blitter);
    Put(m_w.bitplane, owner == dmarec::Bitplane);
    Put(m_w.sprite, owner == dmarec::Sprite);
    Put(m_w.disk, owner == dmarec::Disk);
    Put(m_w.conflict, r.cf_reg != 0xFFFF);
    Put(m_w.nooneGets, (evt & kEvtNooneGets) != 0);
    const int sub = r.extra & 7;
    if (owner) {
        if (r.addr != 0xFFFFFFFFu)
            Put(m_w.addr, r.addr & 0xFFFFFFu);
        else
            PutZ(m_w.addr);
        if (owner == dmarec::Refresh)
            PutZ(m_w.data);
        else
            Put(m_w.data, r.size == 8 ? r.dat : (r.dat & 0xFFFFFFFFull));
        if (owner == dmarec::Cpu) {
            if (r.addr != 0xFFFFFFFFu && InCustomChips(r.addr))
                Put(m_w.reg, r.addr & 0x1FEu);
            else
                PutZ(m_w.reg);
            PutZ(m_w.channel);
        } else {
            Put(m_w.reg, r.reg & 0x1FFu);
            Put(m_w.channel, static_cast<uint64_t>(owner == dmarec::Bitplane ? sub + 1 : sub));
        }
    } else {
        PutZ(m_w.addr);
        PutZ(m_w.data);
        PutZ(m_w.reg);
        PutZ(m_w.channel);
    }

    // --- CPU: the access; the IPL lines and SR mask as PuAE stamped them on the slot
    if (owner == dmarec::Cpu) {
        const bool rd = (r.reg & 0x0100) == 0;
        Put(m_w.rd, rd);
        Put(m_w.wr, !rd);
        Put(m_w.size, r.reg & 0xFFu);
        Put(m_w.ifetch, rd && sub == 0);
    } else {
        Put(m_w.rd, 0);
        Put(m_w.wr, 0);
        Put(m_w.size, 0);
        Put(m_w.ifetch, 0);
    }
    // Every record write, event and IPL change stamps regs.ipl_pin; an empty slot holds none.
    if (access || evt != 0 || (r.evt2 & ~kEvt2IplSample) != 0)
        Put(m_w.ipl, static_cast<uint64_t>(std::max<int>(r.ipl, 0) & 7));
    if (access || (r.evt2 & (kEvt2Ipl | kEvt2IplSample)) != 0)
        Put(m_w.imask, static_cast<uint64_t>(std::max<int>(r.intlev, 0) & 7));
    const bool sampled = (r.evt2 & kEvt2IplSample) != 0;
    Put(m_w.iplSample, sampled);
    if (sampled)
        Put(m_w.iplSampled, static_cast<uint64_t>(std::max<int>(r.ipl2, 0) & 7));
    const bool ins = (evt & kEvtCpuIns) != 0;
    Put(m_w.ins, ins);
    if (ins && r.evtdataset && r.evtdata <= 0xFFFF)
        Put(m_w.opcode, r.evtdata);
    Put(m_w.irq, (evt & kEvtCpuIrq) != 0);
    Put(m_w.stop, (evt & kEvtCpuStop) != 0);
    Put(m_w.stopIpl, (evt & kEvtCpuStopIpl) != 0);
    Put(m_w.stolen, (evt & kEvtCpuBlitterStolen) != 0);

    // --- Copper: `extra` is 0 a fetch, 1 the second word of a WAIT/SKIP, 2 a special cycle
    if (owner == dmarec::Copper) {
        if (r.addr != 0xFFFFFFFFu)
            Put(m_w.copAddr, r.addr & 0xFFFFFFu);
        Put(m_w.copWord, r.dat & 0xFFFF);
        Put(m_w.copKind, static_cast<uint64_t>(sub & 3));
        if (sub == 1 && (r.dat & 1) == 0)
            Put(m_w.copWaiting, 1); // a WAIT's second word: it waits from here
        else if (sub == 0)
            Put(m_w.copWaiting, 0); // fetching: not waiting
    } else {
        PutZ(m_w.copKind);
    }
    if (evt & kEvtCopperWake)
        Put(m_w.copWaiting, 0);
    Put(m_w.copWake, (evt & kEvtCopperWake) != 0);
    Put(m_w.copSkip, (evt & kEvtCopperSkip) != 0);
    Put(m_w.copWanted, (evt & kEvtCopperWanted) != 0);
    Put(m_w.copUse, (r.evt2 & kEvt2CopperUse) != 0);
    Put(m_w.copSpecial, (evt & kEvtSpecial) != 0);

    // --- Blitter: `extra` is the channel (A-D), +0x10 fill, +0x20 line
    if (owner == dmarec::Blitter) {
        Put(m_w.bltCh, static_cast<uint64_t>(sub & 3));
        Put(m_w.bltFill, (r.extra & 0x10) != 0);
        Put(m_w.bltLine, (r.extra & 0x20) != 0);
    } else {
        PutZ(m_w.bltCh);
    }
    Put(m_w.bltIrq, (evt & kEvtBlitIrq) != 0);
    Put(m_w.bltFinalD, (evt & kEvtBlitFinalD) != 0);
    Put(m_w.bltIdle, (evt & kEvtBlitIdle) != 0);

    // --- Audio DMA per channel
    for (int ch = 0; ch < 4; ++ch) {
        const bool on = owner == dmarec::Audio && sub == ch;
        Put(m_w.aud[ch], on);
        if (on) {
            Put(m_w.audDat[ch], r.dat & 0xFFFF);
            if (r.addr != 0xFFFFFFFFu)
                Put(m_w.audPt[ch], r.addr & 0xFFFFFFu);
        }
    }

    // --- CIA: E-clock wait cycles, then the access itself
    Put(m_w.ciaWait, r.ciaphase > 0);
    const bool ciaAccess = r.ciaphase < 0;
    Put(m_w.ciaAccess, ciaAccess);
    if (ciaAccess) {
        Put(m_w.ciaSel, static_cast<uint64_t>(r.ciamask & 3));
        Put(m_w.ciaReg, static_cast<uint64_t>(r.ciareg & 0xF));
        Put(m_w.ciaRw, r.ciarw);
        Put(m_w.ciaData, r.ciavalue);
    }
    Put(m_w.ciaIrqA, (evt & kEvtCiaaIrq) != 0);
    Put(m_w.ciaIrqB, (evt & kEvtCiabIrq) != 0);

    // --- Display: DDF marks; the horizontal windows from their start and end events
    Put(m_w.ddfstrt, (evt & kEvtDdfStrt) != 0);
    Put(m_w.ddfstop, (evt & kEvtDdfStop) != 0);
    Put(m_w.ddfstop2, (evt & kEvtDdfStop2) != 0);
    Put(m_w.bplFetch, (evt & kEvtBplFetchUpdate) != 0);
    if (evt & kEvtHbe)
        Put(m_w.hblank, 0);
    if (evt & kEvtHbs)
        Put(m_w.hblank, 1);
    if (evt & kEvtHse)
        Put(m_w.hsync, 0);
    if (evt & kEvtHss)
        Put(m_w.hsync, 1);
    if (evt & kEvtHdiwe)
        Put(m_w.hdiw, 0);
    if (evt & kEvtHdiws)
        Put(m_w.hdiw, 1);
}

bool WaveformCapture::Start(const WaveformOptions& options, std::string& error)
{
    if (!ValidateWaveformOptions(options, error))
        return false;
    m_options = options;
    m_status = WaveformStatus{};
    m_status.path = options.path;
    m_status.trigger = DescribeWaveformOptions(options);
    m_hz = options.ntsc ? static_cast<uint64_t>(kCckHzNtsc) : static_cast<uint64_t>(kCckHzPal);
    m_frameBase = 0;
    m_lastFrame = 0;
    m_lastStartCycle = 0;
    m_lastHadCycles = false;
    m_lastFrameLen = 0;
    m_written = 0;
    m_inGap = false;
    Declare();

    VcdWriter::Header header;
    header.date = Now();
    header.version = options.producer.empty() ? "Peekaboo" : options.producer;
    header.timescale = "1ps";
    header.topScope = "amiga";
    header.comment = fmt::format(
        "Amiga chip bus from PuAE's DMA record, one colour clock a step.\n"
        "Trigger: {}. Time 0 is the trigger's colour clock.\n"
        "Colour clock {} Hz ({}): clock N is at round(N * 1e12 / {}) ps.\n"
        "bus.owner: 0 free, 1 refresh, 2 CPU, 3 Copper, 4 audio, 5 blitter, 6 bitplane, "
        "7 sprite, 8 disk.\n"
        "bus.channel: audio 0-3, sprite 0-7, bitplane 1-8, blitter 0-3 (A-D), Copper 0 fetch / "
        "1 WAIT-SKIP second word / 2 special, disk and refresh the slot.\n"
        "beam.gap 1: frames that could not be recorded; the data wires are x there.\n"
        "{}",
        DescribeWaveformOptions(options), m_hz, options.ntsc ? "NTSC" : "PAL", m_hz,
        options.cycleExact ? "The CPU is cycle-exact: its chip-bus accesses are recorded."
                           : "The CPU is not cycle-exact: its bus accesses are not in the record.");
    if (!m_vcd.Begin(std::filesystem::u8path(options.path), header, error)) {
        m_status.state = WaveState::Failed;
        m_status.error = error;
        return false;
    }
    m_status.state = WaveState::Armed;
    Put(m_w.gap, 0);
    if (!options.cycleExact)
        m_status.notes.push_back("the CPU is not cycle-exact: its bus accesses are not in the "
                                 "DMA record, so cpu.rd/wr and the CPU's bus slots stay empty");
    return true;
}

void WaveformCapture::OpenGap(uint64_t at)
{
    if (m_inGap)
        return;
    for (int i = 0; i < static_cast<int>(m_shadow.size()); ++i)
        if (i != m_w.frame && i != m_w.gap)
            PutX(i);
    Put(m_w.gap, 1);
    m_vcd.Emit(Ps(at));
    m_inGap = true;
    ++m_status.gaps;
}

void WaveformCapture::Finish(uint64_t endClock)
{
    endClock = std::max(endClock, m_written);
    m_vcd.Emit(Ps(endClock), /*stamp=*/true);
    m_vcd.Comment(fmt::format("end: {} colour clocks from the trigger, frames {}-{}", endClock,
                              m_status.triggerFrame, m_status.lastFrame));
    m_status.clocks = endClock;
    m_status.bytes = m_vcd.BytesWritten();
    std::string error;
    if (!m_vcd.Close(error)) {
        m_status.state = WaveState::Failed;
        m_status.error = error;
        return;
    }
    m_status.state = WaveState::Done;
}

bool WaveformCapture::WriteFrame(const WaveformFrame& f, const WaveGeometry& g, BeamPoint from,
                                 std::optional<BeamPoint> until)
{
    const int hc = f.hposCount;
    int traceAt = 0;
    int writeAt = 0;
    Put(m_w.frame, f.frame & 0xFFFFFFFFull);
    bool wroteAny = false;
    for (int v = 0; v < g.lines; ++v) {
        const auto* row = &f.records[static_cast<size_t>(v) * hc];
        const int cc = g.lineCC[static_cast<size_t>(v)];
        const int levelAt = std::min(kRowLevelHpos, cc - 1);
        Put(m_w.vpos, static_cast<uint64_t>(v));
        for (int h = 0; h < cc; ++h) {
            const BeamPoint here{v, h};
            if (until && !(here < *until)) {
                if (wroteAny)
                    ++m_status.framesWritten;
                return false;
            }
            const int64_t t = m_frameBase + static_cast<int64_t>(g.Offset(v, h));
            const bool emit = !(here < from);
            if (emit && m_options.clocks && t >= static_cast<int64_t>(m_options.clocks)) {
                if (wroteAny)
                    ++m_status.framesWritten;
                Finish(m_options.clocks);
                return false;
            }

            // Events PuAE put past the line's end belong to its first clocks (CopperRaster
            // Pass I does the same): Denise finishes a line after Agnus has moved on.
            uint32_t late = 0;
            if (h + cc < hc)
                late = row[h + cc].evt;
            if (h == levelAt)
                ApplyRowLevels(row, hc);
            Put(m_w.hpos, static_cast<uint64_t>(h));
            ApplySlot(row[h], late);

            // The CPU trace and the register log, both in beam order.
            while (f.trace && traceAt < f.traceCount &&
                   !(here < BeamPoint{f.trace[traceAt].vpos, f.trace[traceAt].hpos})) {
                Put(m_w.pc, f.trace[traceAt].pc);
                ++traceAt;
            }
            bool wrote = false;
            while (f.writes && writeAt < f.writeCount &&
                   !(here < BeamPoint{f.writes[writeAt].vpos, f.writes[writeAt].hpos})) {
                const auto& w = f.writes[writeAt];
                Put(m_w.regWrReg, w.reg & 0x1FEu);
                Put(m_w.regWrData, w.value);
                Put(m_w.regWrCopper, w.fromCopper);
                Put(m_w.regWrPc, w.pc);
                wrote = true;
                ++writeAt;
            }
            Put(m_w.regWr, wrote);

            if (!emit)
                continue;
            if (m_inGap) {
                Put(m_w.gap, 0);
                m_inGap = false;
            }
            const uint64_t at = static_cast<uint64_t>(std::max<int64_t>(t, 0));
            m_vcd.Emit(Ps(at));
            m_written = at + 1;
            wroteAny = true;
        }
    }
    if (wroteAny)
        ++m_status.framesWritten;
    return true;
}

void WaveformCapture::OnFrame(const WaveformFrame& f)
{
    if (!Active())
        return;
    m_status.lastFrame = f.frame;
    const WaveGeometry g = (f.whole && f.records)
                               ? DeriveWaveGeometry(f.records, f.hposCount, f.vposCount)
                               : WaveGeometry{};
    const bool usable = f.whole && f.records && g.lines > 0;
    const uint64_t anchorLen = f.haveCycles ? static_cast<uint32_t>(f.endCycle - f.startCycle) : 0;
    auto remember = [&]() {
        m_lastFrame = f.frame;
        m_lastStartCycle = f.startCycle;
        m_lastHadCycles = f.haveCycles;
        if (usable)
            m_lastFrameLen = g.total;
        else if (anchorLen > 0 && anchorLen < 100000)
            m_lastFrameLen = anchorLen;
    };

    if (m_status.state == WaveState::Armed) {
        ++m_status.framesWatched;
        if (m_options.trigger == WaveTrigger::Pc && f.traceOverflow)
            ++m_status.traceOverflows;
        const auto trig = usable ? FindWaveTrigger(m_options, f, g) : std::nullopt;
        if (!trig) {
            remember();
            return;
        }
        m_trigger = *trig;
        m_status.triggered = true;
        m_status.triggerFrame = f.frame;
        m_status.triggerLine = trig->line;
        m_status.triggerHpos = trig->hpos;
        m_status.state = WaveState::Recording;
        m_frameBase = -static_cast<int64_t>(g.Offset(trig->line, trig->hpos));
        m_written = 0;
        if (anchorLen && anchorLen != g.total)
            ++m_status.lengthMismatches;
        // The frame bound ends in a later frame; a clock bound may end it in this one.
        WriteFrame(f, g, *trig, std::nullopt);
        remember();
        if (m_status.state == WaveState::Recording && EndsWith(f.frame))
            Finish(m_written);
        return;
    }

    // Recording: place this frame after the last one seen.
    const uint64_t between = f.frame > m_lastFrame ? f.frame - m_lastFrame : 1;
    uint64_t advance = between * m_lastFrameLen;
    if (f.haveCycles && m_lastHadCycles) {
        const uint64_t delta = static_cast<uint32_t>(f.startCycle - m_lastStartCycle);
        if (delta > 0 && delta < (between + 1) * std::max<uint64_t>(m_lastFrameLen, 80000))
            advance = delta;
    }
    m_frameBase += static_cast<int64_t>(advance);
    // A frame never starts before the last one ended (a disagreement between the anchors and
    // the record would otherwise run time backwards).
    if (m_frameBase < static_cast<int64_t>(m_written)) {
        ++m_status.lengthMismatches;
        m_frameBase = static_cast<int64_t>(m_written);
    }
    if (usable && anchorLen && anchorLen != g.total)
        ++m_status.lengthMismatches;

    const bool missed = f.frame != m_lastFrame + 1;
    if (missed || !usable) {
        m_status.gapFrames += (missed ? between - 1 : 0) + (usable ? 0 : 1);
        OpenGap(m_written);
    }

    const uint64_t endFrame = m_status.triggerFrame + m_options.frames;
    if (m_options.frames && f.frame > endFrame) {
        // Ran past the end inside a hole.
        remember();
        Finish(static_cast<uint64_t>(m_frameBase));
        return;
    }
    if (m_options.clocks && m_frameBase >= static_cast<int64_t>(m_options.clocks)) {
        remember();
        Finish(m_options.clocks);
        return;
    }
    if (!usable) {
        remember();
        if (EndsWith(f.frame))
            Finish(static_cast<uint64_t>(m_frameBase) + m_lastFrameLen);
        return;
    }

    std::optional<BeamPoint> until;
    if (m_options.frames && f.frame == endFrame)
        until = m_trigger;
    const bool more = WriteFrame(f, g, BeamPoint{0, 0}, until);
    remember();
    if (m_status.state != WaveState::Recording)
        return; // the clock bound finished it
    if (!more || EndsWith(f.frame))
        Finish(m_written);
}

bool WaveformCapture::EndsWith(uint64_t frame) const
{
    if (!m_options.frames)
        return false;
    const uint64_t endFrame = m_status.triggerFrame + m_options.frames;
    // A trigger at a frame's first clock ends where the last frame does, not a clock into the
    // frame after it.
    return frame >= endFrame || (m_trigger == BeamPoint{0, 0} && frame + 1 >= endFrame);
}

WaveformStatus WaveformCapture::Stop()
{
    if (m_status.state == WaveState::Armed) {
        std::string error;
        m_status.bytes = m_vcd.BytesWritten();
        m_vcd.Close(error);
        m_status.state = WaveState::Done;
        m_status.notes.push_back("stopped before the trigger: the file has the header only");
    } else if (m_status.state == WaveState::Recording) {
        Finish(m_written);
    }
    return Status();
}

WaveformStatus WaveformCapture::Status() const
{
    WaveformStatus s = m_status;
    if (s.state == WaveState::Armed || s.state == WaveState::Recording) {
        s.bytes = m_vcd.BytesWritten();
        s.clocks = m_written;
    }
    if (m_options.trigger == WaveTrigger::Pc && s.traceOverflows)
        s.notes.push_back(fmt::format("the CPU trace overflowed in {} armed frame{}: the PC may "
                                      "have run in a part of a frame it did not see",
                                      s.traceOverflows, s.traceOverflows == 1 ? "" : "s"));
    if (s.lengthMismatches)
        s.notes.push_back(fmt::format("{} frame{} whose record length disagreed with the "
                                      "machine's clock count",
                                      s.lengthMismatches, s.lengthMismatches == 1 ? "" : "s"));
    return s;
}

} // namespace adm::core

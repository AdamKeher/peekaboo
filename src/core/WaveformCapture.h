#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "AmigaEmulator.h"
#include "DmaSlotCount.h"
#include "VcdWriter.h"
#include "WaveformTypes.h"

namespace adm::core {

/**
 * @brief VCD waveform export: the chip bus, colour clock by colour clock, for GTKWave.
 *
 * The source is the core's DMA debug record (PuAE `struct dma_rec`, mirrored as
 * AmigaEmulator::DmaSlotRecord): one slot per colour clock of a frame, naming the bus owner,
 * address, data and register, the CPU's IPL and interrupt mask, the CIA accesses and the
 * DMA_EVENT_* marks. Each finished frame's record is turned into value changes as it is
 * harvested, beside the frame's CPU trace (for the PC wire and a PC trigger) and its
 * custom-register write log. No core change: everything comes from exports that existed.
 *
 * Time: `$timescale 1ps`, and a colour clock N clocks after the trigger is at
 * round(N * 10^12 / f) ps, f = 3,546,895 Hz (PAL) or 3,579,545 Hz (NTSC) - so every edge is
 * within half a picosecond of the machine's own colour clock and nothing drifts over a long
 * capture. The trigger is time 0. A frame's clocks are placed from the record's own lines (the
 * hsync and vsync marks PuAE leaves in it) and the frames are joined by the emulator's frame-start
 * clock counts.
 *
 * Gaps: a frame that could not be written - recording was off for part of it (another consumer
 * dropped it, a state was restored) or it never reached the frame hook - leaves a hole: `gap` goes
 * to 1 and every data wire to x until the next whole frame.
 *
 * Limits, from the record itself: CPU bus accesses are recorded only on a cycle-exact CPU, and
 * only chip-bus ones (chip RAM and the custom chips; not ROM, not fast RAM). Stock OCS/ECS
 * without programmed blanking records no HBS/HBE/HSS/HSE, so hblank/hsync stay x there. PuAE
 * declares DMA_EVENT_INTREQ and DMA_EVENT_CPUBLITTERSTEAL but never records them; the interrupt
 * request level reaches the waveform as the IPL lines.
 */

// The record's own geometry for one frame: its lines and each line's colour clocks.
struct WaveGeometry
{
    int lines = 0;
    std::vector<int> lineCC;         // per line
    std::vector<uint64_t> lineStart; // colour clocks from the frame's first to the line's first
    uint64_t total = 0;              // colour clocks in the frame

    [[nodiscard]] uint64_t Offset(int line, int hpos) const
    {
        return lineStart[static_cast<size_t>(line)] + static_cast<uint64_t>(hpos);
    }
};

// Lines: up to the row PuAE marks at vsync (its slot 0 `end`), else up to the last row with
// anything in it. A line's clocks: up to its hsync mark (`end`), else 227 (228 on a long NTSC
// line, which PuAE marks LOL).
WaveGeometry DeriveWaveGeometry(const AmigaEmulator::DmaSlotRecord* records, int hposCount,
                                int vposCount);

// One finished frame, as the emulator hands it over.
struct WaveformFrame
{
    uint64_t frame = 0; // the emulator's frame count once this frame ended
    bool whole = false; // the DMA record covers all of it
    const AmigaEmulator::DmaSlotRecord* records = nullptr;
    int hposCount = 0;
    int vposCount = 0;
    bool haveCycles = false;
    uint32_t startCycle = 0; // the frame's first colour clock (absolute CCK)
    uint32_t endCycle = 0;   // the next frame's first
    const AmigaEmulator::CpuTraceEntry* trace = nullptr;
    int traceCount = 0;
    bool traceOverflow = false;
    const AmigaEmulator::RegWriteEvent* writes = nullptr;
    int writeCount = 0;
};

// Where in this frame the trigger fires, or nullopt. Only whole frames at or after fromFrame.
std::optional<BeamPoint> FindWaveTrigger(const WaveformOptions& options, const WaveformFrame& f,
                                         const WaveGeometry& g);

// Colour clocks to picoseconds, rounded, without drift.
uint64_t CckToPicoseconds(uint64_t cck, uint64_t hz);

class WaveformCapture
{
public:
    // Opens the file and writes the header. The capture is then armed.
    bool Start(const WaveformOptions& options, std::string& error);
    // A finished frame. Does nothing unless armed or recording.
    void OnFrame(const WaveformFrame& f);
    // Ends the capture (or abandons an armed one) and closes the file.
    WaveformStatus Stop();

    [[nodiscard]] WaveformStatus Status() const;
    [[nodiscard]] bool Active() const
    {
        return m_status.state == WaveState::Armed || m_status.state == WaveState::Recording;
    }
    [[nodiscard]] const WaveformOptions& Options() const { return m_options; }

private:
    struct Wires
    {
        // beam
        int frame = -1, vpos = -1, hpos = -1, gap = -1, vb = -1, vs = -1, vdiw = -1, lof = -1,
            lol = -1, hblank = -1, hsync = -1, hdiw = -1, ddfstrt = -1, ddfstop = -1, ddfstop2 = -1,
            bplFetch = -1;
        // bus
        int owner = -1, cpu = -1, copper = -1, blitter = -1, bitplane = -1, sprite = -1, disk = -1,
            audio = -1, refresh = -1, conflict = -1, addr = -1, data = -1, reg = -1, channel = -1;
        // cpu
        int rd = -1, wr = -1, ifetch = -1, size = -1, pc = -1, ins = -1, opcode = -1, ipl = -1,
            imask = -1, iplSample = -1, iplSampled = -1, irq = -1, stop = -1, stopIpl = -1,
            stolen = -1;
        // copper
        int copAddr = -1, copWord = -1, copKind = -1, copWaiting = -1, copWake = -1, copSkip = -1,
            copWanted = -1, copUse = -1, copSpecial = -1, nooneGets = -1;
        // blitter
        int bltCh = -1, bltFill = -1, bltLine = -1, bltIrq = -1, bltFinalD = -1, bltIdle = -1;
        // audio
        int aud[4] = {-1, -1, -1, -1};
        int audDat[4] = {-1, -1, -1, -1};
        int audPt[4] = {-1, -1, -1, -1};
        // registers
        int regWr = -1, regWrReg = -1, regWrData = -1, regWrCopper = -1, regWrPc = -1;
        // cia
        int ciaWait = -1, ciaAccess = -1, ciaSel = -1, ciaReg = -1, ciaRw = -1, ciaData = -1,
            ciaIrqA = -1, ciaIrqB = -1;
    };

    void Declare();
    void Put(int var, uint64_t value);
    void PutX(int var);
    void PutZ(int var);
    void ApplySlot(const AmigaEmulator::DmaSlotRecord& r, uint32_t lateEvents);
    void ApplyRowLevels(const AmigaEmulator::DmaSlotRecord* row, int hposCount);
    // Writes the frame from `from` (in beam order); false once the capture has reached its bound.
    bool WriteFrame(const WaveformFrame& f, const WaveGeometry& g, BeamPoint from,
                    std::optional<BeamPoint> until);
    void OpenGap(uint64_t at);
    void Finish(uint64_t endClock);
    // Whether the frame bound ends the capture with this frame.
    bool EndsWith(uint64_t frame) const;
    uint64_t Ps(uint64_t cck) const { return CckToPicoseconds(cck, m_hz); }

    WaveformOptions m_options;
    WaveformStatus m_status;
    VcdWriter m_vcd;
    Wires m_w;
    std::vector<int64_t> m_shadow; // the last value staged per wire; kX / kZ
    uint64_t m_hz = 3546895;

    // The time base, in colour clocks from the trigger (the trigger frame's start is negative).
    int64_t m_frameBase = 0;
    uint64_t m_lastFrame = 0;
    uint32_t m_lastStartCycle = 0;
    bool m_lastHadCycles = false;
    uint64_t m_lastFrameLen = 0;
    uint64_t m_written = 0; // colour clocks written: the next clock to write
    bool m_inGap = false;
    BeamPoint m_trigger;
};

} // namespace adm::core

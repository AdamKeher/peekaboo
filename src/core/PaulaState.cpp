#include "PaulaState.h"

#include "AmigaCustom.h"
#include "AmigaEmulator.h"

namespace adm::core {

namespace {
constexpr uint16_t kDmaconDmaEn = 0x0200;
constexpr uint16_t kIntAud0 = 0x0080;          // AUD0 interrupt; channel n is kIntAud0 << n
constexpr uint16_t kAdkconAttachVol0 = 0x0001; // USE0V1: channel n modulates n+1's volume
constexpr uint16_t kAdkconAttachPer0 = 0x0010; // USE0P1: ... its period

// AUDxVOL as Paula hears it: bits 0-6, saturating at 64.
uint16_t PaulaVolume(uint16_t raw)
{
    const uint16_t v = raw & 0x7F;
    return v > 64 ? 64 : v;
}
} // namespace

PaulaStateSnapshot PaulaStateFromCustom(const Custom& regs, uint8_t channelMask)
{
    PaulaStateSnapshot snap;
    snap.masterDmaOn = (regs.dmaconr & kDmaconDmaEn) != 0;
    snap.channelMask = channelMask;
    for (int ch = 0; ch < 4; ++ch) {
        auto& c = snap.channels[ch];
        const auto& a = regs.aud[ch];
        c.index = ch;
        c.lc = DecodeAmigaPtr(a.ac_ptr);
        c.len = a.ac_len;
        c.per = a.ac_per;
        c.vol = PaulaVolume(a.ac_vol);
        c.hz = PaulaPeriodToHz(c.per);
        c.note = PaulaPeriodToNote(c.per);
        c.dmaOn = snap.masterDmaOn && (regs.dmaconr & (1u << ch)) != 0;
        c.audible = (channelMask & (1u << ch)) != 0;
        // The read registers: INTREQ, INTENA and ADKCON hold the last SET/CLR word written.
        const uint16_t intBit = static_cast<uint16_t>(kIntAud0 << ch);
        c.intPending = (regs.intreqr & intBit) != 0;
        c.intEnabled = (regs.intenar & intBit) != 0;
        c.attachVolume = (regs.adkconr & (kAdkconAttachVol0 << ch)) != 0;
        c.attachPeriod = (regs.adkconr & (kAdkconAttachPer0 << ch)) != 0;
    }
    return snap;
}

PaulaStateSnapshot BuildPaulaState(AmigaEmulator& emu, bool hostMuted, uint8_t channelMask)
{
    Custom regs{};
    if (!emu.GetCustomRegisters(regs))
        return {};

    // What decides what is heard: a held silence (--silent) keeps the host muted and the core's
    // mask at 0 whatever the window says.
    const uint8_t heard = emu.IsForceSilent() ? emu.GetAudioChannelMask() : channelMask;
    PaulaStateSnapshot snap = PaulaStateFromCustom(regs, heard);
    snap.available = true;
    snap.traceAvailable = emu.HasAudioDebug();
    snap.hostMuted = hostMuted || emu.IsForceSilent();

    const auto fs = emu.GetAudioFilterState();
    snap.ledFilterOn = fs.ledFilterOn;
    snap.filterModel = fs.model;
    return snap;
}

} // namespace adm::core

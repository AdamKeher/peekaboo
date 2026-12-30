#include "PaletteUsage.h"

#include <algorithm>
#include <bitset>

namespace adm::core {

namespace {

constexpr uint16_t kDmaconDmaEnable = 1u << 9;
constexpr uint16_t kDmaconBitplanes = 1u << 8;
constexpr uint16_t kDmaconSprites = 1u << 5;

constexpr uint16_t kBplcon0Ham = 0x0800;
constexpr uint16_t kBplcon0DualPf = 0x0400;
constexpr uint16_t kBplcon0Bpu3 = 0x0010;    // AGA: the fourth BPU bit
constexpr uint16_t kBplcon2KillEhb = 0x0200; // AGA
constexpr uint16_t kSprCtlAttach = 0x0080;

// What AGA Denise holds after a reset: playfield 2 at COLOR08, sprites at COLOR16 - the ECS
// layout. The write shadow is zeroed at the same reset, so on AGA a 0 there is read as "not
// written since", which is what a program written for the older chipset leaves it as. (A program
// that really writes 0 is told apart only by the writer's PC, which the shadow doesn't export.)
constexpr uint16_t kAgaResetBplcon3 = 0x0C00;
constexpr uint16_t kAgaResetBplcon4 = 0x0011;

// BPLCON3 PF2OF: where playfield 2's colours start on AGA. OCS/ECS fix it at 8.
constexpr int kPf2Offsets[8] = {0, 2, 4, 8, 16, 32, 64, 128};

} // namespace

PaletteUsage DescribePaletteUsage(const Custom& regs, int chipsetMask)
{
    const bool aga = (chipsetMask & kChipsetMaskAga) != 0;

    PaletteUsage u;
    const uint16_t dma = regs.dmaconr;
    const bool dmaOn = (dma & kDmaconDmaEnable) != 0;
    u.bitplaneDma = dmaOn && (dma & kDmaconBitplanes) != 0;
    u.spriteDma = dmaOn && (dma & kDmaconSprites) != 0;

    const uint16_t bplcon0 = regs.bplcon0;
    uint16_t bplcon3 = regs.bplcon3;
    uint16_t bplcon4 = regs.bplcon4;
    if (aga) {
        if (bplcon3 == 0)
            bplcon3 = kAgaResetBplcon3;
        if (bplcon4 == 0)
            bplcon4 = kAgaResetBplcon4;
    }

    int planes = (bplcon0 >> 12) & 7;
    if (aga && (bplcon0 & kBplcon0Bpu3) != 0)
        planes |= 8;
    // OCS/ECS Denise has six plane inputs; BPU 7 is the "four fetched, two static" trick, whose
    // pixels are six bits wide like any six-plane screen.
    planes = std::min(planes, aga ? 8 : 6);
    u.planes = planes;

    // Every pen a pixel can select, all 256 an AGA Denise has. COLOR00 always: it is the
    // background behind the playfields and the colour of the border.
    std::bitset<256> pens;
    pens.set(0);
    // BPLAM, AGA only: XORed into every colour address the bitplanes make.
    const int xorMask = aga ? (bplcon4 >> 8) & 0xFF : 0;
    const auto setPen = [&pens, xorMask](int pen) {
        pens.set(static_cast<size_t>((pen ^ xorMask) & 0xFF));
    };
    int extraColours = 0;

    if (u.bitplaneDma && planes > 0) {
        if ((bplcon0 & kBplcon0Ham) != 0) {
            u.ham = true;
            if (aga && planes >= 7) {
                // HAM8: the top six bits pick one of 64 base pens, or modify one channel by six
                // bits - 2^18 colours.
                for (int pen = 0; pen < (1 << (planes - 2)); ++pen)
                    pens.set(static_cast<size_t>(pen));
                extraColours = 1 << 18;
            } else if (planes >= 5) {
                // HAM6: sixteen base pens, or one channel modified by four bits - 4096 colours.
                // With five planes the sixth control bit is 0, so only blue is ever modified,
                // but the base pens are the same.
                for (int pen = 0; pen < 16; ++pen)
                    pens.set(static_cast<size_t>(pen));
                extraColours = 4096;
            } else {
                // No control bits at all below five planes: every pixel is a palette pen.
                for (int pen = 0; pen < (1 << planes); ++pen)
                    pens.set(static_cast<size_t>(pen));
            }
        } else if ((bplcon0 & kBplcon0DualPf) != 0) {
            u.dualPlayfield = true;
            // Playfield 1 is the odd planes, playfield 2 the even ones. A playfield pixel of 0 is
            // transparent, so playfield 2 never shows its first pen.
            const int pf1Planes = (planes + 1) / 2;
            const int pf2Planes = planes / 2;
            const int pf2Offset = aga ? kPf2Offsets[(bplcon3 >> 10) & 7] : 8;
            for (int v = 0; v < (1 << pf1Planes); ++v)
                setPen(v);
            for (int v = 1; v < (1 << pf2Planes); ++v)
                setPen(pf2Offset + v);
        } else if (planes == 6 && !(aga && (regs.bplcon2 & kBplcon2KillEhb) != 0)) {
            // Extra Half-Brite: the sixth plane halves the brightness of pens 0-31.
            u.extraHalfBrite = true;
            for (int v = 0; v < 32; ++v)
                setPen(v);
            extraColours = 32;
        } else {
            for (int v = 0; v < (1 << planes); ++v)
                setPen(v);
        }
    }

    for (int n = 0; n < kPaletteRegisterCount; ++n) {
        if (pens.test(static_cast<size_t>(n)))
            u.bitplanes |= 1u << n;
    }

    if (u.spriteDma) {
        // Each pair of sprites has three pens of its own, or fifteen shared by every attached
        // pair. AGA moves the even and odd sprites' pens to any bank of 16 (BPLCON4 ESPRM/OSPRM);
        // an attached pair takes the odd sprites' bank.
        const int evenBank = aga ? ((bplcon4 >> 4) & 0xF) << 4 : 16;
        const int oddBank = aga ? (bplcon4 & 0xF) << 4 : 16;
        std::bitset<256> spritePens;
        for (int pair = 0; pair < 4; ++pair) {
            if ((regs.spr[pair * 2 + 1].ctl & kSprCtlAttach) != 0) {
                for (int v = 1; v < 16; ++v)
                    spritePens.set(static_cast<size_t>(oddBank + v));
            } else {
                for (int v = 1; v < 4; ++v) {
                    spritePens.set(static_cast<size_t>(evenBank + pair * 4 + v));
                    spritePens.set(static_cast<size_t>(oddBank + pair * 4 + v));
                }
            }
        }
        for (int n = 0; n < kPaletteRegisterCount; ++n) {
            if (spritePens.test(static_cast<size_t>(n)))
                u.sprites |= 1u << n;
        }
        pens |= spritePens;
    }

    u.staticColours = static_cast<int>(pens.count()) + extraColours;
    // Twelve bits a colour before AGA: no frame can hold more than 4096 of them.
    if (!aga)
        u.staticColours = std::min(u.staticColours, 4096);
    return u;
}

bool ReachablePenIsBlack(const PaletteUsage& usage, const Custom& regs)
{
    for (int n = 0; n < kPaletteRegisterCount; ++n) {
        const uint16_t value = regs.color[n] & 0x0FFF;
        if ((usage.ByBitplanes(n) || usage.BySprites(n)) && value == 0)
            return true;
        // Half-Brite shifts each four-bit channel right: 0 and 1 both become 0.
        if (usage.extraHalfBrite && usage.ByBitplanes(n) && (value & 0x0EEE) == 0)
            return true;
    }
    return false;
}

} // namespace adm::core

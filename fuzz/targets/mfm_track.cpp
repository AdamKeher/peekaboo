// One raw MFM track through the AmigaDOS sector decoder every flux and raw-track format shares
// (FDI raw, SCP, extended ADF, IPF, the live drives). Also a round trip: a track that decodes
// to a whole standard track must encode back to one that decodes to the same sectors.

#include "../../src/core/AmigaMfmDecoder.h"
#include "../FuzzTarget.h"

#include <array>
#include <cstdlib>
#include <vector>

PEEKABOO_FUZZ_TARGET(mfm_track)
{
    using adm::core::AmigaMfmDecoder;
    const auto track = AmigaMfmDecoder::DecodeTrack(data, size);
    size_t firstBad = 0;
    (void)AmigaMfmDecoder::IsWritableMfm(data, size, &firstBad);

    if (!track.isStandard)
        return 0;
    std::vector<std::array<uint8_t, AmigaMfmDecoder::kSectorSize>> sectors(
        AmigaMfmDecoder::kSectorsPerTrack);
    std::array<bool, AmigaMfmDecoder::kSectorsPerTrack> seen{};
    for (const auto& s : track.sectors) {
        if (!s.checksumOk || s.sectorNumber >= AmigaMfmDecoder::kSectorsPerTrack ||
            seen[s.sectorNumber])
            continue;
        seen[s.sectorNumber] = true;
        sectors[s.sectorNumber] = s.data;
    }
    const uint8_t trackNumber = track.sectors.front().trackNumber;
    const auto encoded = AmigaMfmDecoder::EncodeStandardTrack(trackNumber, sectors);
    const auto again = AmigaMfmDecoder::DecodeTrack(encoded.data(), encoded.size());
    if (!again.isStandard)
        std::abort();
    for (const auto& s : again.sectors)
        if (s.checksumOk && s.sectorNumber < AmigaMfmDecoder::kSectorsPerTrack &&
            s.data != sectors[s.sectorNumber])
            std::abort();
    return 0;
}

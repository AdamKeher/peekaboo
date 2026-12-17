// A frame-history timeline (the framehistory.bin of a .peek session): the stream, then every
// frame rebuilt from its keyframe and deltas, as the scrubber and rewind do.

#include "../../src/core/FrameHistory.h"
#include "../FuzzTarget.h"

#include <cstdint>
#include <vector>

PEEKABOO_FUZZ_TARGET(frame_history)
{
    adm::core::FrameHistory history;
    if (!history.Deserialize(data, size, 0))
        return 0;
    uint64_t oldest = 0, newest = 0;
    if (!history.Range(oldest, newest))
        return 0;
    (void)history.Stats();
    std::vector<uint8_t> blob;
    uint64_t frame = oldest;
    for (int n = 0; n < 64; ++n) {
        (void)history.ReconstructInto(frame, blob);
        uint64_t next = 0;
        if (!history.NextFrame(frame, next) || next <= frame)
            break;
        frame = next;
    }
    (void)history.Reconstruct(newest);
    uint64_t prev = 0, nearest = 0;
    (void)history.PreviousFrame(newest, prev);
    (void)history.NearestFrame(oldest + (newest - oldest) / 2, nearest);
    history.TrimAfter(oldest);
    return 0;
}

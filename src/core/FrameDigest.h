#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace adm::core {

// FNV-1a 64. The question a scenario asks of a frame is "is this the same as last time",
// not "is this a preimage", so the bar is a fast, stable, dependency-free mix - and it has
// to stay bit-for-bit stable, because the values it produces are written into files that
// outlive the build that wrote them.
inline constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
inline constexpr uint64_t kFnvPrime = 0x100000001b3ull;

inline uint64_t Fnv1a64(const void* data, size_t size, uint64_t hash = kFnvOffsetBasis)
{
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= p[i];
        hash *= kFnvPrime;
    }
    return hash;
}

// Fold a scalar in, little-endian, so the mix is the same on any host.
inline uint64_t Fnv1a64Value(uint64_t value, uint64_t hash = kFnvOffsetBasis)
{
    for (int i = 0; i < 8; ++i) {
        hash ^= static_cast<uint8_t>(value >> (8 * i));
        hash *= kFnvPrime;
    }
    return hash;
}

/**
 * @brief Pixel rows and columns a scenario leaves out of its video digest.
 *
 * For the part of a picture that changes from run to run while the rest is still worth
 * checking: a clock, a frame counter, a random star field. Zero-based and inclusive, in the
 * framebuffer the core delivers (not the cropped view the app shows) - the same convention as
 * ENGINE9000's --smoke-ignore-rows / --smoke-ignore-columns.
 */
struct DigestExclusions
{
    struct Span
    {
        uint32_t first = 0;
        uint32_t last = 0;
        bool operator==(const Span&) const = default;
    };
    std::vector<Span> rows;
    std::vector<Span> columns;

    bool Empty() const { return rows.empty() && columns.empty(); }
    bool ExcludesRow(unsigned y) const { return Covers(rows, y); }
    bool ExcludesColumn(unsigned x) const { return Covers(columns, x); }
    bool operator==(const DigestExclusions&) const = default;

    // "START,END[,START,END...]". Also "none" (or empty), which clears. False with `error`
    // set when the list is malformed; `out` is untouched then.
    static bool ParseSpans(const std::string& text, std::vector<Span>& out, std::string& error);
    // "0-9,250-255" - the spans of one axis, for printing. Empty when there are none.
    static std::string FormatSpans(const std::vector<Span>& spans);
    // "rows 0-9, columns 300-319", or "none".
    std::string Describe() const;

private:
    static bool Covers(const std::vector<Span>& spans, unsigned v)
    {
        for (const auto& s : spans)
            if (v >= s.first && v <= s.last)
                return true;
        return false;
    }
};

/**
 * @brief Digest one framebuffer exactly as the core delivered it.
 *
 * Row by row over `width * bytesPerPixel`, never over `pitch`: the padding at the end of a
 * row is an allocator detail and is not part of the picture, so hashing it would make the
 * digest depend on something the emulated machine does not control.
 *
 * Dimensions and pixel format are folded in first, so a resolution or format change reads
 * as a divergence rather than silently re-framing the comparison.
 *
 * Returns 0 for degenerate input, including a pitch narrower than `width * bytesPerPixel`:
 * the buffer is `height * pitch` bytes, so there is no row-sized stride that stays inside it.
 */
uint64_t HashFramebuffer(const void* data, unsigned width, unsigned height, size_t pitch,
                         unsigned bytesPerPixel, uint32_t pixelFormat);

/**
 * @brief The same, with rows and columns left out.
 *
 * With no exclusions this is exactly the digest above, so every golden blessed before
 * exclusions existed still matches. With some, the spans themselves are folded in first: a
 * golden blessed with one set of exclusions must not quietly match a run with another.
 */
uint64_t HashFramebuffer(const void* data, unsigned width, unsigned height, size_t pitch,
                         unsigned bytesPerPixel, uint32_t pixelFormat,
                         const DigestExclusions& exclusions);

/**
 * @brief Accumulates the audio one frame produced.
 *
 * The core can hand over several blocks in a frame, or none. Samples are folded in as they
 * arrive and the total is counted separately: a fault that changes how many samples a frame
 * produces - one write to $DFF02A permanently halves PuAE's rate - deserves to be reported
 * as itself rather than as an opaque digest mismatch.
 */
class AudioDigestAccumulator
{
public:
    void AddSamples(const int16_t* data, size_t frames)
    {
        if (data && frames)
            m_hash = Fnv1a64(data, frames * 2 * sizeof(int16_t), m_hash);
        m_frames += frames;
    }

    uint64_t Hash() const { return m_hash; }
    uint32_t Frames() const { return static_cast<uint32_t>(m_frames); }

    void Reset()
    {
        m_hash = kFnvOffsetBasis;
        m_frames = 0;
    }

private:
    uint64_t m_hash = kFnvOffsetBasis;
    size_t m_frames = 0;
};

} // namespace adm::core

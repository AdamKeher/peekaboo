#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "IpfTypes.h"

namespace adm::core {

/**
 * @brief Decodes an FDI ("Formatted Disk Image", Vincent Joguin's format, versions 1.x
 * and 2.x) into mountable ADF bytes, for browsing.
 *
 * Mirrors ExtAdfConverter: the decode pipeline (Application::ConvertToAdfBytes) calls it,
 * and the emulator is handed the raw FDI instead, which the core reads with its own
 * fdi2raw (FDI2RAW is defined in the core build) - so every track type the core
 * understands still reaches the machine, including the ones decoded here as blank.
 *
 * An FDI stores each track in one of several ways. Decoded here:
 *   0x00          blank track
 *   0x01          Amiga DD, the 11 sectors' data as such
 *   0x02          Amiga HD, the 22 sectors' data as such (the ADF is then HD-sized)
 *   0xF0-0xFF     raw MFM, run through AmigaMfmDecoder
 *   0x80-0xBF     low-level pulse streams (FDI 2.0 flux), through fdi2raw, then the
 *                 MFM decoder
 *   0xE0-0xEF     "sectors described" tracks, the same way
 * fdi2raw is the core's own decoder, vendored in external/fdi2raw, so the browser reads
 * these tracks the way the emulated drive does. An image whose bitstream tracks hold
 * sectors 11-21 is HD. Left blank, and reported in the track metadata:
 *   0x03-0x09     Atari ST / PC sector tracks (not AmigaDOS)
 */
class FdiConverter
{
public:
    /// The header's signature, and a version the core accepts (1.x or 2.x).
    static bool IsFdi(const std::vector<uint8_t>& data);

    /**
     * @brief Decode FDI data into an in-memory ADF buffer (80 cylinders, 2 heads).
     * @param fdiData The raw FDI file.
     * @param outTracks If non-null, receives per-track metadata for the Track Map.
     * @return ADF bytes (901120 DD, 1802240 when the image holds Amiga HD tracks), or
     *         std::nullopt when the header or the track table is malformed.
     */
    static std::optional<std::vector<uint8_t>>
    ConvertToBuffer(const std::vector<uint8_t>& fdiData,
                    std::vector<IpfTrackInfo>* outTracks = nullptr);

    /// How BuildFromAdf stores a track.
    enum class Encoding {
        SectorData,       // type 0x01 / 0x02: the sectors' data as such
        RawMfm,           // type 0xF2 / 0xF4: the cells, encoded the way trackdisk writes them
        SectorsDescribed, // type 0xE2: fdi2raw's sector opcodes (DD only)
        Flux,             // type 0x80-0xBF: one revolution of pulse lengths (DD only)
    };

    /**
     * @brief Write an ADF as an FDI 2.0 image - for tests and fixtures.
     *
     * Every track is stored as Amiga DD/HD sector data (type 0x01 / 0x02), or, with
     * `rawMfm`, as raw MFM (type 0xF2 / 0xF4) encoded the way trackdisk writes it.
     */
    static std::vector<uint8_t> BuildFromAdf(const std::vector<uint8_t>& adf, bool rawMfm = false);

    /**
     * @brief Write an ADF as an FDI 2.0 image with its tracks stored as `encoding`; with
     * `onlyTracks`, just those tracks, the rest as sector data. An HD ADF asked for as flux
     * or sectors described is written as sector data: fdi2raw's flux decoder assumes a DD
     * revolution, and its sector opcodes run out of buffer after 13 Amiga sectors.
     */
    static std::vector<uint8_t> BuildFromAdf(const std::vector<uint8_t>& adf, Encoding encoding,
                                             std::span<const uint32_t> onlyTracks = {});
};

} // namespace adm::core

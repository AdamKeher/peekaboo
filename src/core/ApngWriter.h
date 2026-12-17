#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace adm::core {

/**
 * @brief An animated PNG: lossless frames, unlike a GIF's 256 colours a frame.
 *
 * Frames are compressed as they come and kept in memory; End writes the file (the frame count
 * goes in its header). Every frame has the first one's size: a frame of another size is cropped
 * or padded with black at its top left.
 */
class ApngWriter
{
public:
    // A frame shows for delayNum/delayDen seconds (2/100 at 50 frames a second, every frame).
    bool Begin(const std::filesystem::path& path, int width, int height, uint16_t delayNum,
               uint16_t delayDen);
    bool WriteFrame(const uint8_t* rgba, int width, int height);
    bool End(std::string& error);
    [[nodiscard]] bool IsActive() const { return m_active; }
    [[nodiscard]] size_t Frames() const { return m_frames.size(); }

private:
    std::filesystem::path m_path;
    int m_width = 0;
    int m_height = 0;
    uint16_t m_delayNum = 2;
    uint16_t m_delayDen = 100;
    std::vector<std::vector<uint8_t>> m_frames; // each frame's zlib stream (its IDAT data)
    std::vector<uint8_t> m_canvas;
    bool m_active = false;
};

// A time for the fixed RTC: seconds since 1970, or YYYY-MM-DD[THH:MM[:SS]] read as UTC.
// False on anything else.
bool ParseClockTime(const std::string& text, int64_t& seconds);

} // namespace adm::core

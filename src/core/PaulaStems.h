#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace adm::core {

// 16-bit PCM WAV, written as it goes; the sizes in its header are filled in by Close.
class WavWriter
{
public:
    WavWriter() = default;
    ~WavWriter();
    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    bool Open(const std::filesystem::path& path, uint32_t rate, uint16_t channels,
              std::string& error);
    void Write(const int16_t* samples, size_t count); // interleaved
    bool Close();
    [[nodiscard]] bool IsOpen() const { return m_out.is_open(); }
    [[nodiscard]] uint64_t Frames() const { return m_channels ? m_samples / m_channels : 0; }

private:
    std::ofstream m_out;
    uint32_t m_rate = 0;
    uint16_t m_channels = 1;
    uint64_t m_samples = 0;
};

/**
 * @brief One of Paula's voices rebuilt from the samples it emitted (the core's audio trace).
 *
 * A voice's DAC holds each sample until the next one, at its volume; so the voice at any
 * instant is the last sample before it times the volume then in force. Positions are output
 * sample instants: Add places a new value at one, RunTo writes every sample before one. No
 * filtering: what the voice put out, before Paula's mixing, the LED filter and the channel mask.
 */
class PaulaVoiceRenderer
{
public:
    // A sample emitted at output position `at`: the output before it first, then the new value.
    void Add(int16_t sample, uint8_t volume, double at, std::vector<int16_t>& out);
    // Every output sample before position `at`.
    void RunTo(double at, std::vector<int16_t>& out);

private:
    uint64_t m_next = 0;
    int16_t m_value = 0;
};

/**
 * @brief The four voices, each to its own mono WAV: <prefix>_ch0.wav .. <prefix>_ch3.wav.
 *
 * Kept on the core's audio clock: PuAE's is not the colour clock, so there every frame is
 * samplesPerFrame long (rate / 50 on PAL, as its own output is, though a PAL frame lasts
 * 1/49.92 s). The WinUAE core mixes on the colour clock, so given colourClockHz a frame is its
 * own colour clocks' worth (a long frame, an interlaced one, a VPOSW write's). Either way a
 * sample sits at its fraction of the frame's colour clocks, and the stems line up with a WAV of
 * the core's mix sample for sample, however long the run.
 */
class PaulaStemRecorder
{
public:
    struct Event
    {
        int16_t sample = 0;
        uint8_t volume = 0;
        uint32_t cycle = 0;
    };

    bool Open(const std::filesystem::path& prefix, uint32_t rate, double samplesPerFrame,
              std::string& error, double colourClockHz = 0.0);
    // One frame: each voice's samples, and the colour clocks the frame began and ended on.
    void AddFrame(const std::array<std::vector<Event>, 4>& voices, uint32_t frameStart,
                  uint32_t frameEnd);
    bool Close();
    [[nodiscard]] bool IsOpen() const { return m_open; }
    [[nodiscard]] const std::vector<std::string>& Paths() const { return m_paths; }
    [[nodiscard]] uint64_t Frames() const { return m_wav[0].Frames(); }

private:
    std::array<WavWriter, 4> m_wav;
    std::array<PaulaVoiceRenderer, 4> m_voices;
    std::vector<std::string> m_paths;
    std::vector<int16_t> m_scratch;
    double m_samplesPerFrame = 882.0;
    double m_samplesPerClock = 0.0; // rate / colourClockHz; 0: PuAE's fixed frames
    double m_base = 0.0;
    bool m_open = false;
};

// The samples a frame of the core's mix, which the stems have to keep to. The core mixes on the
// colour clock: rate / the frame rate (44100 / 49.92 = 883.4 on PAL) for a frame of the usual
// length, and StemsColourClockHz's clock for each frame as it comes. With no frame rate yet, a
// PAL frame at rate / 50. (PuAE mixed rate / 50 a PAL frame whatever its real length; that
// clock went with it at the phase 5 cutover.)
inline double StemsSamplesPerFrame(uint32_t rate, double frameRate)
{
    return frameRate > 0.0 ? rate / frameRate : rate / 50.0;
}

// The colour clock the stems keep to (PaulaStemRecorder::Open's colourClockHz): the NTSC one
// above 55 frames a second, else PAL's.
inline double StemsColourClockHz(double frameRate)
{
    return frameRate > 55.0 ? 3579545.0 : 3546895.0;
}

} // namespace adm::core

#include "PaulaStems.h"

#include <algorithm>

namespace adm::core {

namespace {

void Le16(std::ofstream& out, uint16_t v)
{
    const char b[2] = {static_cast<char>(v & 0xFF), static_cast<char>(v >> 8)};
    out.write(b, 2);
}

void Le32(std::ofstream& out, uint32_t v)
{
    const char b[4] = {static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF),
                       static_cast<char>((v >> 16) & 0xFF), static_cast<char>(v >> 24)};
    out.write(b, 4);
}

void Header(std::ofstream& out, uint32_t rate, uint16_t channels, uint32_t dataBytes)
{
    out.write("RIFF", 4);
    Le32(out, 36 + dataBytes);
    out.write("WAVEfmt ", 8);
    Le32(out, 16);
    Le16(out, 1); // PCM
    Le16(out, channels);
    Le32(out, rate);
    Le32(out, rate * channels * 2);
    Le16(out, static_cast<uint16_t>(channels * 2));
    Le16(out, 16);
    out.write("data", 4);
    Le32(out, dataBytes);
}

} // namespace

WavWriter::~WavWriter() { Close(); }

bool WavWriter::Open(const std::filesystem::path& path, uint32_t rate, uint16_t channels,
                     std::string& error)
{
    Close();
    m_out.open(path, std::ios::binary | std::ios::trunc);
    if (!m_out) {
        error =
            "cannot write " + std::string(reinterpret_cast<const char*>(path.u8string().c_str()));
        return false;
    }
    m_rate = rate;
    m_channels = channels ? channels : 1;
    m_samples = 0;
    Header(m_out, m_rate, m_channels, 0);
    return true;
}

void WavWriter::Write(const int16_t* samples, size_t count)
{
    if (!m_out.is_open())
        return;
    for (size_t i = 0; i < count; ++i)
        Le16(m_out, static_cast<uint16_t>(samples[i]));
    m_samples += count;
}

bool WavWriter::Close()
{
    if (!m_out.is_open())
        return true;
    const uint64_t bytes = std::min<uint64_t>(m_samples * 2, 0xFFFFFFFFull - 36);
    m_out.seekp(0);
    Header(m_out, m_rate, m_channels, static_cast<uint32_t>(bytes));
    // close() writes what is still buffered, the header included: its failure is a short or
    // stale file (EMU-14).
    m_out.close();
    return !m_out.fail();
}

void PaulaVoiceRenderer::RunTo(double at, std::vector<int16_t>& out)
{
    while (static_cast<double>(m_next) < at) {
        out.push_back(m_value);
        ++m_next;
    }
}

void PaulaVoiceRenderer::Add(int16_t sample, uint8_t volume, double at, std::vector<int16_t>& out)
{
    RunTo(at, out);
    // An 8-bit sample at volume 0-64 spans +-8192; four times that fills 16 bits.
    const int v = static_cast<int>(sample) * std::min<int>(volume, 64) * 4;
    m_value = static_cast<int16_t>(std::clamp(v, -32768, 32767));
}

bool PaulaStemRecorder::Open(const std::filesystem::path& prefix, uint32_t rate,
                             double samplesPerFrame, std::string& error, double colourClockHz)
{
    m_paths.clear();
    for (int ch = 0; ch < 4; ++ch) {
        auto path = prefix;
        path += "_ch" + std::to_string(ch) + ".wav";
        if (!m_wav[static_cast<size_t>(ch)].Open(path, rate, 1, error)) {
            for (auto& w : m_wav)
                w.Close();
            return false;
        }
        m_voices[static_cast<size_t>(ch)] = PaulaVoiceRenderer();
        m_paths.push_back(reinterpret_cast<const char*>(path.u8string().c_str()));
    }
    m_samplesPerFrame = samplesPerFrame > 0 ? samplesPerFrame : 882.0;
    m_samplesPerClock = colourClockHz > 0 ? rate / colourClockHz : 0.0;
    m_base = 0.0;
    m_open = true;
    return true;
}

void PaulaStemRecorder::AddFrame(const std::array<std::vector<Event>, 4>& voices,
                                 uint32_t frameStart, uint32_t frameEnd)
{
    if (!m_open)
        return;
    // Differences, not the counts themselves: the core's colour clock is 32 bits and wraps
    // every 20 minutes. A sample a little outside the frame is held to its edge.
    const auto length = static_cast<int32_t>(frameEnd - frameStart);
    // On the colour clock a frame is its own clocks' worth. One of none is the native core's
    // first stop after power-on, a few lines into its first frame (whose start is the counter's
    // 0): no sound yet, and the next frame's clocks count from 0. One that can't be a frame (a
    // frame start the core didn't give) is a frame of the usual length.
    double samples = m_samplesPerFrame;
    if (m_samplesPerClock > 0 && length == 0) {
        samples = 0.0;
    } else if (m_samplesPerClock > 0 && length > 0) {
        const double own = length * m_samplesPerClock;
        if (own > m_samplesPerFrame / 2 && own < m_samplesPerFrame * 2)
            samples = own;
    }
    const double scale = length > 0 ? samples / length : 0.0;
    for (size_t ch = 0; ch < 4; ++ch) {
        m_scratch.clear();
        for (const auto& e : voices[ch]) {
            const int32_t d =
                std::clamp(static_cast<int32_t>(e.cycle - frameStart), 0, std::max(length, 0));
            m_voices[ch].Add(e.sample, e.volume, m_base + d * scale, m_scratch);
        }
        m_voices[ch].RunTo(m_base + samples, m_scratch);
        m_wav[ch].Write(m_scratch.data(), m_scratch.size());
    }
    m_base += samples;
}

bool PaulaStemRecorder::Close()
{
    bool ok = true;
    for (auto& w : m_wav)
        ok = w.Close() && ok;
    m_open = false;
    return ok;
}

} // namespace adm::core

#pragma once

#include <cstdint>
#include <string>

#include "../../core/AmigaEmulator.h"
#include "../../core/WaveformTypes.h"

namespace adm::ui {

// Waveform: the VCD waveform export (core/WaveformCapture.h) from the Debug menu - the same
// capture the console's WAVE and MCP's record_waveform start. A trigger, a bound, a file, Start;
// the capture is written as the machine runs and closes itself at the bound.
class WaveformView
{
public:
    explicit WaveformView(adm::AmigaEmulator* emu) : m_emu(emu) {}

    void Open() { m_isOpen = true; }
    void Restore()
    {
        m_isOpen = true;
        m_noFocusOnAppearing = true;
    }
    void Close() { m_isOpen = false; }
    bool IsOpen() const { return m_isOpen; }
    bool* GetOpenStatePtr() { return &m_isOpen; }

    void Draw();

private:
    void Browse();
    void Start();

    adm::AmigaEmulator* m_emu = nullptr;
    bool m_isOpen = false;
    bool m_noFocusOnAppearing = false;

    int m_trigger = 0; // core::WaveTrigger
    std::string m_pc = "$00FC00D2";
    int m_line = 100;
    int m_hpos = 0;
    int m_frames = 1; // 0: no frame bound
    int m_clocks = 0; // 0: no clock bound
    std::string m_path;
    std::string m_message; // the last Start's error
};

} // namespace adm::ui

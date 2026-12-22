#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "../../core/RipTools.h"

namespace adm::ui {

// Music & Packers: prowiz's findings in a disk image, a file or emulated memory - modules,
// packed modules (converted to ProTracker), synth music and crunched data - with what can be
// done with each. The scanning itself is the Application's (it owns the bytes and the tools);
// this window asks for scans and shows what came back.
class RipScanView
{
public:
    enum class Source {
        Image,  // the active document's whole image
        Memory, // an address range of emulated memory
        File,   // one file of a document (from the file list's context menu)
    };

    struct ScanRequest
    {
        Source source = Source::Image;
        bool music = true;
        bool data = true;
        uint32_t start = 0; // Memory: the range
        uint32_t end = 0;
    };
    // The longest memory range a scan reads: 64 MB, as the console's RIP and MCP's scan_rips
    static constexpr uint32_t kMaxMemoryBytes = 64u * 1024 * 1024;

    struct Callbacks
    {
        std::function<void(const ScanRequest&)> scan;
        std::function<void(const std::vector<uint8_t>&, const std::string& name)> play;
        std::function<void(const std::vector<uint8_t>&, const std::string& name)> save;
        // where a finding is: a byte offset into the image, or an address; and its length
        std::function<void(Source, uint32_t, uint32_t)> show;
        std::function<void(const std::vector<uint8_t>&, const std::string& name)> decrunch;
    };

    void SetCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }

    void Open() { m_isOpen = true; }
    bool* GetOpenStatePtr() { return &m_isOpen; }
    bool IsOpen() const { return m_isOpen; }
    void Draw();

    // What the window may do: a scan needs prowiz, Decrunch needs xfd-native. `problem` says why
    // prowiz cannot be used.
    void SetTools(bool prowiz, bool xfd, const std::string& problem);
    // The memory range "Chip RAM" stands for.
    void SetChipRange(uint32_t start, uint32_t end);
    // Whether there is an image to scan and memory to read.
    void SetSourcesAvailable(bool image, bool memory);

    // Application: a scan of `what` has started / finished. `base` is the address of offset 0
    // for a memory scan.
    void ScanStarted(Source source, const std::string& what);
    void ScanFinished(Source source, const std::string& what, uint32_t base,
                      std::vector<core::RipFinding> findings, const std::string& error);
    [[nodiscard]] bool Scanning() const { return m_scanning; }

private:
    void DrawFindings();
    void DrawDetails();
    const core::RipFile* PlayableFile(const core::RipFinding& finding) const;

    bool m_isOpen = false;
    Callbacks m_callbacks;

    bool m_prowiz = false;
    bool m_xfd = false;
    std::string m_toolProblem;
    bool m_imageAvailable = false;
    bool m_memoryAvailable = false;

    // the scan form
    int m_sourceIndex = 0; // 0 image, 1 chip RAM, 2 range
    bool m_music = true;
    bool m_data = true;
    uint32_t m_chipStart = 0;
    uint32_t m_chipEnd = 0x80000;
    std::string m_rangeStart = "$000000";
    std::string m_rangeEnd = "$080000";
    std::string m_formError;

    // the results
    bool m_scanning = false;
    Source m_resultSource = Source::Image;
    std::string m_resultWhat;
    uint32_t m_resultBase = 0;
    std::vector<core::RipFinding> m_findings;
    std::string m_error;
    int m_selected = -1;
};

} // namespace adm::ui

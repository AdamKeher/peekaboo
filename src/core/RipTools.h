#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace adm::core {

class Subprocess;

// Peekaboo's link to two separate programs, run as child processes and read through their JSON
// reports:
//
//   xfdnative  (github.com/AdamKeher/xfd-native)  names and decrunches crunched files and splits
//              linked executables, with xfdmaster's original 68k decrunchers
//   prowiz     (github.com/AdamKeher/prowiz)      finds music modules, packed modules and crunched
//              data inside any bytes, rips them and converts packed modules to ProTracker
//
// Nothing here knows a packer or a module format: names are whatever the tool reports, so a
// newer tool with more formats needs no change here. The contract is the tools' command lines,
// their exit codes and schema 1 of their JSON reports. A report with a different schema number
// is refused with a message, not misread; fields this code does not know are ignored.

enum class RipToolKind {
    Xfd,
    Prowiz,
};

// Where a tool was found and what it said its version is.
struct RipToolInfo
{
    RipToolKind kind = RipToolKind::Xfd;
    std::string path;    // the executable; empty when none was found
    std::string version; // "0.5.0"
    std::string source;  // "preferences", "bundled" or "PATH"
    std::string problem; // why it cannot be used; empty when it can

    [[nodiscard]] bool Usable() const { return !path.empty() && problem.empty(); }
};

struct RipToolSettings
{
    std::string xfdPath;      // the Preferences override; empty = find it
    std::string prowizPath;   // likewise
    std::string xfdSlavesDir; // external xfd slaves (LIBS:xfd); empty = the built-in ones only
    int timeoutSeconds = 30;  // per file, for xfdnative's 68k decrunchers
};

// "xfdnative" / "prowiz", with ".exe" on Windows.
std::string RipToolExecutableName(RipToolKind kind);
const char* RipToolDisplayName(RipToolKind kind); // "xfd-native" / "prowiz"
// The oldest release whose JSON this code reads.
const char* RipToolMinimumVersion(RipToolKind kind);

// How long LocateRipTool waits for a tool's --version. Generous, as a first run can wait on a
// virus scanner; but a program that is not the tool (a GUI program, one that ignores --version)
// must not hold the rip worker, and Peekaboo's exit, for as long as it runs (APP-14).
inline constexpr std::chrono::milliseconds kRipToolVersionTimeout{10000};

// Finds a tool: the Preferences path, then <exeDir>/tools/, then PATH; and asks it its version.
// Runs the tool once (--version), so call it off the UI thread when that matters. The run is
// ended when it has not answered within `timeout`, or as soon as `stop` (asked while it runs)
// says so, and the tool is then reported unusable.
RipToolInfo LocateRipTool(RipToolKind kind, const std::string& overridePath,
                          const std::filesystem::path& exeDir,
                          const std::function<bool()>& stop = {},
                          std::chrono::milliseconds timeout = kRipToolVersionTimeout);

// "xfdnative 0.5.0 (...)" -> "0.5.0"; empty when there is no version in the line.
std::string ParseRipToolVersion(const std::string& versionLine);
// a < b for dotted versions ("0.4.0" < "0.10.0")
bool RipToolVersionLess(const std::string& a, const std::string& b);

// Replaces bytes that are not valid UTF-8 with '?', so a JSON parser that insists on UTF-8 takes
// the text.
std::string SanitizeUtf8(std::string_view text);

// ---- xfdnative ------------------------------------------------------------------------------

struct PackerLayer
{
    std::string packer;
    std::string type;       // "executable", "data", "address"
    std::string protection; // "password", "key16", "key32" or empty
    std::optional<uint32_t> size;
};

// One file's entry in an xfdnative report.
struct PackerResult
{
    // "crunched" (identify), "decrunched", "not_crunched", "failed", "error"
    std::string status;
    std::string packer; // the outermost packer; empty when not crunched
    std::string type;
    std::string protection;
    std::vector<PackerLayer> layers;
    std::string linker; // the linker of an uncrunched file, or of the decrunched result
    bool hasOutput = false;
    uint32_t outputSize = 0;
    std::string outputHeader;    // "pro" / "simple" when a loader header was added
    std::vector<uint8_t> output; // the decrunched bytes (decrunch only)
    std::optional<uint32_t> loadAddress, jumpAddress;
    std::string error;

    [[nodiscard]] bool Crunched() const { return !packer.empty(); }
    [[nodiscard]] bool Failed() const { return status == "failed" || status == "error"; }
    // "PowerPacker 4.0", or "Imploder > PowerPacker" for several layers
    [[nodiscard]] std::string PackerChain() const;
};

struct UnlinkResult
{
    std::string status; // "unlinked", "not_linked", "failed", "error"
    std::string linker;
    std::vector<uint8_t> part1, part2;
    std::string error;
};

struct XfdSlave
{
    std::string name;
    std::string type;   // "executable", "data", "address"
    std::string source; // "internal", "external"
};

// What absolute-address images (memory dumps such as DefJam's) become: the image as it is, or
// wrapped in xfdDecrunch's loader header so it is a runnable executable again.
enum class XfdAddressHeader {
    None,
    Pro,
    Simple,
};

// Parses an xfdnative --json report's "files" array. False (with `error`) when the text is not
// a schema 1 report.
bool ParseXfdReport(const std::string& json, std::vector<PackerResult>& out, std::string& error);
bool ParseXfdUnlinkReport(const std::string& json, UnlinkResult& out, std::string& error);
bool ParseXfdSlaveList(const std::string& json, std::vector<XfdSlave>& out, std::string& error);

// ---- prowiz -----------------------------------------------------------------------------------

struct RipFile
{
    std::string name; // "3.mod"
    std::string role; // "rip", "converted", "companion"
    uint32_t size = 0;
    std::vector<uint8_t> data; // filled unless the scan was scan-only
};

struct RipFinding
{
    int index = -1;
    std::string format; // "NoisePacker v2 module"
    std::string kind;   // "music" or "data"
    std::string status; // "saved", "truncated", "unrippable"
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t missing = 0;
    std::string ext;
    bool headerRebuilt = false;
    bool restored = false;
    std::vector<RipFile> files;

    [[nodiscard]] const RipFile* File(const std::string& role) const;
};

struct RipScanOptions
{
    bool music = true;     // modules, packed modules, synth music
    bool data = true;      // executable and data crunchers
    bool scanOnly = false; // list what is there; read back no files
};

bool ParseProwizReport(const std::string& json, std::vector<RipFinding>& out, std::string& error);

// ---- running them ---------------------------------------------------------------------------

// Runs the tools. Every call works in its own temporary folder, passed to the child as its
// working directory with relative file names, so a temp path with characters the tools' narrow
// fopen cannot open never reaches them. Blocking; thread-safe (each call is a separate child
// process, and Cancel ends whichever is running). The work calls are virtual so a test can stand
// in for the programs (RipToolsService's second constructor).
class RipToolRunner
{
public:
    RipToolRunner(RipToolInfo xfd, RipToolInfo prowiz, RipToolSettings settings);
    virtual ~RipToolRunner();

    RipToolRunner(const RipToolRunner&) = delete;
    RipToolRunner& operator=(const RipToolRunner&) = delete;

    [[nodiscard]] const RipToolInfo& Xfd() const { return m_xfd; }
    [[nodiscard]] const RipToolInfo& Prowiz() const { return m_prowiz; }

    // Names the packer of each buffer (one run for all of them).
    virtual bool Identify(const std::vector<std::span<const uint8_t>>& inputs,
                          std::vector<PackerResult>& out, std::string& error);
    // Decrunches each buffer (one run); `output` holds the result of each that was crunched.
    virtual bool Decrunch(const std::vector<std::span<const uint8_t>>& inputs, bool allLayers,
                          XfdAddressHeader header, std::vector<PackerResult>& out,
                          std::string& error);
    virtual bool Unlink(std::span<const uint8_t> input, UnlinkResult& out, std::string& error);
    virtual bool ListSlaves(std::vector<XfdSlave>& out, std::string& error);

    virtual bool Scan(std::span<const uint8_t> input, const RipScanOptions& options,
                      std::vector<RipFinding>& out, std::string& error);

    // Ends the child that is running (from any thread); its call returns false.
    void Cancel();

private:
    bool RunTool(const RipToolInfo& tool, const std::vector<std::string>& args,
                 const std::filesystem::path& workDir, std::string& stdoutText, int& exitCode,
                 std::string& error);
    std::vector<std::string> XfdCommonArgs() const;
    bool RunXfdFiles(const std::vector<std::span<const uint8_t>>& inputs,
                     const std::vector<std::string>& modeArgs, bool readOutputs,
                     std::vector<PackerResult>& out, std::string& error);

    RipToolInfo m_xfd;
    RipToolInfo m_prowiz;
    RipToolSettings m_settings;
    std::atomic<bool> m_cancelled{false};
    std::mutex m_runningMutex;
    std::vector<Subprocess*> m_running;
};

} // namespace adm::core

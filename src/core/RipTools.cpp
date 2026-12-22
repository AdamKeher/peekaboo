#include "RipTools.h"

#include "JsonRead.h"
#include "Subprocess.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <process.h>
#define RIPTOOLS_GETPID _getpid
#else
#include <unistd.h>
#define RIPTOOLS_GETPID getpid
#endif

namespace adm::core {

namespace fs = std::filesystem;
using jsonread::ReadIf;
using jsonread::ReadOr;
using nlohmann::json;

namespace {

constexpr int kSchema = 1;
// Files per xfdnative run: keeps a Windows command line well under its 32767 characters with
// names like "in/1234".
constexpr size_t kFilesPerRun = 1000;

#ifdef _WIN32
constexpr const char* kExeSuffix = ".exe";
constexpr char kPathListSep = ';';
#else
constexpr const char* kExeSuffix = "";
constexpr char kPathListSep = ':';
#endif

bool ReadWholeFile(const fs::path& path, std::vector<uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteWholeFile(const fs::path& path, std::span<const uint8_t> data)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

std::string FirstLine(const std::string& text)
{
    const auto end = text.find_first_of("\r\n");
    return end == std::string::npos ? text : text.substr(0, end);
}

// Parses `text` as a report from `program` and checks its schema. The document on success.
bool ParseReport(const std::string& text, const char* program, json& doc, std::string& error)
{
    doc = json::parse(SanitizeUtf8(text), nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        const auto line = FirstLine(text);
        error = line.empty() ? std::string(program) + " printed no report"
                             : std::string(program) + " did not print a JSON report: " + line;
        return false;
    }
    const int schema = ReadOr(doc, "schema", 0);
    if (schema != kSchema) {
        error = std::string(program) + " report schema " + std::to_string(schema) +
                " is not the one this Peekaboo reads (" + std::to_string(kSchema) + ")";
        return false;
    }
    // A fatal error: the run as a whole did nothing (bad arguments, no slaves folder)
    if (doc.contains("error") && doc["error"].is_string()) {
        const auto& files = doc.contains("files") ? doc["files"] : json();
        const auto& findings = doc.contains("findings") ? doc["findings"] : json();
        const bool hasEntries =
            (files.is_array() && !files.empty()) || (findings.is_array() && !findings.empty());
        if (!hasEntries) {
            error = doc["error"].get<std::string>();
            return false;
        }
    }
    return true;
}

std::string StringOrEmpty(const json& j, std::string_view key)
{
    std::string s;
    ReadIf(j, key, s); // null and absent both leave it empty
    return s;
}

std::optional<uint32_t> OptionalU32(const json& j, std::string_view key)
{
    uint32_t v = 0;
    if (ReadIf(j, key, v))
        return v;
    return std::nullopt;
}

std::optional<uint32_t> ParseHexAddress(const json& j, std::string_view key)
{
    // xfdnative writes addresses as numbers; accept "$1234"/"0x1234" strings too
    if (auto n = OptionalU32(j, key))
        return n;
    std::string s;
    if (!ReadIf(j, key, s) || s.empty())
        return std::nullopt;
    size_t start = 0;
    if (s[0] == '$')
        start = 1;
    else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        start = 2;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s.c_str() + start, &end, 16);
    if (!end || *end != '\0')
        return std::nullopt;
    return static_cast<uint32_t>(v);
}

fs::path FindOnPath(const std::string& name)
{
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv)
        return {};
    std::string list = pathEnv;
    size_t pos = 0;
    while (pos <= list.size()) {
        const auto next = list.find(kPathListSep, pos);
        const auto dir =
            list.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (!dir.empty()) {
            std::error_code ec;
            const fs::path candidate = fs::u8path(dir) / name;
            if (fs::is_regular_file(candidate, ec))
                return candidate;
        }
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    return {};
}

std::string PathUtf8(const fs::path& p)
{
    const auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

// A name a tool reported for a file it wrote: a plain file name, nothing that climbs out.
bool SafeFileName(const std::string& name)
{
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of("/\\:") == std::string::npos;
}

// One temporary folder for one call, removed when it goes out of scope.
class WorkDir
{
public:
    WorkDir()
    {
        static std::atomic<unsigned> counter{0};
        std::error_code ec;
        const fs::path base = fs::temp_directory_path(ec);
        if (ec)
            return;
        for (int attempt = 0; attempt < 100; ++attempt) {
            const auto name = "peekaboo-riptools-" + std::to_string(RIPTOOLS_GETPID()) + "-" +
                              std::to_string(counter.fetch_add(1));
            const fs::path p = base / name;
            if (fs::create_directory(p, ec)) {
                m_path = p;
                return;
            }
        }
    }
    ~WorkDir()
    {
        if (!m_path.empty()) {
            std::error_code ec;
            fs::remove_all(m_path, ec);
        }
    }
    WorkDir(const WorkDir&) = delete;
    WorkDir& operator=(const WorkDir&) = delete;

    [[nodiscard]] bool Ok() const { return !m_path.empty(); }
    [[nodiscard]] const fs::path& Path() const { return m_path; }

private:
    fs::path m_path;
};

const char* kNoWorkDir = "could not create a temporary folder";

} // namespace

// ---- names, versions, lookup ----------------------------------------------------------------

std::string RipToolExecutableName(RipToolKind kind)
{
    return std::string(kind == RipToolKind::Xfd ? "xfdnative" : "prowiz") + kExeSuffix;
}

const char* RipToolDisplayName(RipToolKind kind)
{
    return kind == RipToolKind::Xfd ? "xfd-native" : "prowiz";
}

const char* RipToolMinimumVersion(RipToolKind kind)
{
    // The first releases with a schema 1 JSON report (xfd-native: also several files a run)
    return kind == RipToolKind::Xfd ? "0.5.0" : "2.2.0";
}

std::string ParseRipToolVersion(const std::string& versionLine)
{
    for (size_t i = 0; i < versionLine.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(versionLine[i])))
            continue;
        if (i > 0 && (std::isalnum(static_cast<unsigned char>(versionLine[i - 1])) ||
                      versionLine[i - 1] == '.'))
            continue;
        size_t j = i;
        int dots = 0;
        while (j < versionLine.size() &&
               (std::isdigit(static_cast<unsigned char>(versionLine[j])) ||
                (versionLine[j] == '.' && j + 1 < versionLine.size() &&
                 std::isdigit(static_cast<unsigned char>(versionLine[j + 1]))))) {
            if (versionLine[j] == '.')
                ++dots;
            ++j;
        }
        if (dots >= 1)
            return versionLine.substr(i, j - i);
        i = j;
    }
    return {};
}

bool RipToolVersionLess(const std::string& a, const std::string& b)
{
    auto parts = [](const std::string& v) {
        std::vector<unsigned long> out;
        size_t pos = 0;
        while (pos < v.size()) {
            char* end = nullptr;
            out.push_back(std::strtoul(v.c_str() + pos, &end, 10));
            pos = static_cast<size_t>(end - v.c_str());
            if (pos < v.size() && v[pos] == '.')
                ++pos;
            else
                break;
        }
        return out;
    };
    auto pa = parts(a), pb = parts(b);
    const size_t n = std::max(pa.size(), pb.size());
    pa.resize(n, 0);
    pb.resize(n, 0);
    return pa < pb;
}

std::string SanitizeUtf8(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        size_t len = 0;
        if (c < 0x80)
            len = 1;
        else if (c >= 0xC2 && c <= 0xDF)
            len = 2;
        else if (c >= 0xE0 && c <= 0xEF)
            len = 3;
        else if (c >= 0xF0 && c <= 0xF4)
            len = 4;
        bool valid = len > 0 && i + len <= text.size();
        for (size_t k = 1; valid && k < len; ++k)
            valid = (static_cast<unsigned char>(text[i + k]) & 0xC0) == 0x80;
        if (valid && len == 3) {
            const auto c1 = static_cast<unsigned char>(text[i + 1]);
            valid = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0); // overlong, surrogate
        } else if (valid && len == 4) {
            const auto c1 = static_cast<unsigned char>(text[i + 1]);
            valid = !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
        }
        if (valid) {
            out.append(text.substr(i, len));
            i += len;
        } else {
            out.push_back('?');
            ++i;
        }
    }
    return out;
}

RipToolInfo LocateRipTool(RipToolKind kind, const std::string& overridePath, const fs::path& exeDir,
                          const std::function<bool()>& stop, std::chrono::milliseconds timeout)
{
    RipToolInfo info;
    info.kind = kind;
    const std::string exeName = RipToolExecutableName(kind);
    std::error_code ec;

    std::vector<std::pair<fs::path, const char*>> candidates;
    if (!overridePath.empty()) {
        fs::path p = fs::u8path(overridePath);
        if (fs::is_directory(p, ec))
            p /= exeName;
        candidates.emplace_back(p, "preferences");
    } else {
        if (!exeDir.empty()) {
            candidates.emplace_back(exeDir / "tools" / exeName, "bundled");
            // a macOS app keeps them with its other resources
            candidates.emplace_back(exeDir.parent_path() / "Resources" / "tools" / exeName,
                                    "bundled");
        }
        if (auto onPath = FindOnPath(exeName); !onPath.empty())
            candidates.emplace_back(onPath, "PATH");
    }

    for (const auto& [path, source] : candidates) {
        if (!fs::is_regular_file(path, ec))
            continue;
        info.path = PathUtf8(fs::absolute(path, ec));
        info.source = source;
        break;
    }
    if (info.path.empty()) {
        info.problem = overridePath.empty()
                           ? std::string(RipToolDisplayName(kind)) +
                                 " was not found (tools folder beside Peekaboo, or PATH)"
                           : "no " + exeName + " at " + overridePath;
        return info;
    }

    if (stop && stop()) {
        info.problem = "the look for it was cancelled";
        return info;
    }
    // Ended when it has not answered in time or `stop` says so (APP-14): nothing else can end it,
    // and every later job, and the service's destructor, would wait on it
    Subprocess child;
    struct Watchdog
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool finished = false;
        bool timedOut = false;
        bool stopped = false;
        std::thread thread;

        void Finish()
        {
            {
                std::lock_guard lock(mutex);
                finished = true;
            }
            cv.notify_all();
            if (thread.joinable())
                thread.join();
        }
        ~Watchdog() { Finish(); }
    } watch;
    watch.thread = std::thread([&] {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock lock(watch.mutex);
        while (!watch.finished) {
            watch.timedOut = watch.timedOut || std::chrono::steady_clock::now() >= deadline;
            watch.stopped = watch.stopped || (stop && stop());
            // Again each round: a cancel that comes before Run has started the child is lost
            if (watch.timedOut || watch.stopped)
                child.Cancel();
            watch.cv.wait_for(lock, std::chrono::milliseconds(50));
        }
    });
    std::string output;
    const int rc = child.Run({info.path, "--version"}, [&](const std::string& line) {
        if (output.empty())
            output = line;
    });
    watch.Finish();
    if (watch.stopped) {
        info.problem = "the look for it was cancelled";
        return info;
    }
    if (watch.timedOut && rc != 0) { // 0: it answered just as the time ran out
        info.problem = info.path + " did not answer --version within " +
                       std::to_string((timeout.count() + 999) / 1000) + " s";
        return info;
    }
    if (rc != 0) {
        info.problem = rc < 0 ? "could not start " + info.path
                              : info.path + " --version failed (exit " + std::to_string(rc) + ")";
        return info;
    }
    info.version = ParseRipToolVersion(output);
    if (info.version.empty()) {
        info.problem = "could not read a version from " + info.path + " (\"" + output + "\")";
        return info;
    }
    const char* minimum = RipToolMinimumVersion(kind);
    if (RipToolVersionLess(info.version, minimum)) {
        info.problem = std::string(RipToolDisplayName(kind)) + " " + info.version +
                       " is older than " + minimum +
                       ", the first with the JSON report Peekaboo reads";
    }
    return info;
}

// ---- reports ---------------------------------------------------------------------------------

std::string PackerResult::PackerChain() const
{
    if (layers.size() <= 1)
        return packer;
    std::string chain;
    for (const auto& layer : layers) {
        if (!chain.empty())
            chain += " > ";
        chain += layer.packer;
    }
    return chain;
}

const RipFile* RipFinding::File(const std::string& role) const
{
    for (const auto& f : files)
        if (f.role == role)
            return &f;
    return nullptr;
}

bool ParseXfdReport(const std::string& text, std::vector<PackerResult>& out, std::string& error)
{
    json doc;
    if (!ParseReport(text, "xfdnative", doc, error))
        return false;
    if (!doc.contains("files") || !doc["files"].is_array()) {
        error = "xfdnative report has no files";
        return false;
    }
    out.clear();
    for (const auto& f : doc["files"]) {
        PackerResult r;
        if (!f.is_object()) {
            r.status = "error";
            r.error = "malformed entry";
            out.push_back(std::move(r));
            continue;
        }
        r.status = StringOrEmpty(f, "status");
        r.packer = StringOrEmpty(f, "packer");
        r.type = StringOrEmpty(f, "type");
        r.protection = StringOrEmpty(f, "protection");
        r.linker = StringOrEmpty(f, "linker");
        r.error = StringOrEmpty(f, "error");
        if (f.contains("layers") && f["layers"].is_array()) {
            for (const auto& l : f["layers"]) {
                if (!l.is_object())
                    continue;
                PackerLayer layer;
                layer.packer = StringOrEmpty(l, "packer");
                layer.type = StringOrEmpty(l, "type");
                layer.protection = StringOrEmpty(l, "protection");
                layer.size = OptionalU32(l, "size");
                r.layers.push_back(std::move(layer));
            }
        }
        if (f.contains("output") && f["output"].is_object()) {
            const auto& o = f["output"];
            r.hasOutput = true;
            r.outputSize = ReadOr(o, "size", 0u);
            r.outputHeader = StringOrEmpty(o, "header");
        }
        if (f.contains("address") && f["address"].is_object()) {
            r.loadAddress = ParseHexAddress(f["address"], "load");
            r.jumpAddress = ParseHexAddress(f["address"], "jump");
        }
        out.push_back(std::move(r));
    }
    return true;
}

bool ParseXfdUnlinkReport(const std::string& text, UnlinkResult& out, std::string& error)
{
    json doc;
    if (!ParseReport(text, "xfdnative", doc, error))
        return false;
    if (!doc.contains("files") || !doc["files"].is_array() || doc["files"].empty() ||
        !doc["files"][0].is_object()) {
        error = "xfdnative report has no files";
        return false;
    }
    const auto& f = doc["files"][0];
    out = {};
    out.status = StringOrEmpty(f, "status");
    out.linker = StringOrEmpty(f, "linker");
    out.error = StringOrEmpty(f, "error");
    return true;
}

bool ParseXfdSlaveList(const std::string& text, std::vector<XfdSlave>& out, std::string& error)
{
    json doc;
    if (!ParseReport(text, "xfdnative", doc, error))
        return false;
    if (!doc.contains("slaves") || !doc["slaves"].is_array()) {
        error = "xfdnative report has no slave list";
        return false;
    }
    out.clear();
    for (const auto& s : doc["slaves"]) {
        if (!s.is_object())
            continue;
        out.push_back(
            {StringOrEmpty(s, "name"), StringOrEmpty(s, "type"), StringOrEmpty(s, "source")});
    }
    return true;
}

bool ParseProwizReport(const std::string& text, std::vector<RipFinding>& out, std::string& error)
{
    json doc;
    if (!ParseReport(text, "prowiz", doc, error))
        return false;
    if (!doc.contains("findings") || !doc["findings"].is_array()) {
        error = "prowiz report has no findings";
        return false;
    }
    out.clear();
    for (const auto& f : doc["findings"]) {
        if (!f.is_object())
            continue;
        RipFinding r;
        r.index = ReadOr(f, "index", -1);
        r.format = StringOrEmpty(f, "format");
        r.kind = StringOrEmpty(f, "kind");
        r.status = StringOrEmpty(f, "status");
        r.offset = ReadOr(f, "offset", 0u);
        r.size = ReadOr(f, "size", 0u);
        r.missing = ReadOr(f, "missing", 0u);
        r.ext = StringOrEmpty(f, "ext");
        r.headerRebuilt = ReadOr(f, "header_rebuilt", false);
        r.restored = ReadOr(f, "restored", false);
        if (f.contains("files") && f["files"].is_array()) {
            for (const auto& file : f["files"]) {
                if (!file.is_object())
                    continue;
                RipFile rf;
                rf.name = StringOrEmpty(file, "name");
                rf.role = StringOrEmpty(file, "role");
                rf.size = ReadOr(file, "size", 0u);
                r.files.push_back(std::move(rf));
            }
        }
        out.push_back(std::move(r));
    }
    return true;
}

// ---- running ---------------------------------------------------------------------------------

RipToolRunner::RipToolRunner(RipToolInfo xfd, RipToolInfo prowiz, RipToolSettings settings)
    : m_xfd(std::move(xfd)), m_prowiz(std::move(prowiz)), m_settings(std::move(settings))
{
}

RipToolRunner::~RipToolRunner() { Cancel(); }

void RipToolRunner::Cancel()
{
    m_cancelled.store(true);
    std::lock_guard lock(m_runningMutex);
    for (auto* child : m_running)
        child->Cancel();
}

bool RipToolRunner::RunTool(const RipToolInfo& tool, const std::vector<std::string>& args,
                            const fs::path& workDir, std::string& stdoutText, int& exitCode,
                            std::string& error)
{
    if (!tool.Usable()) {
        error = tool.problem.empty() ? std::string(RipToolDisplayName(tool.kind)) + " is not set up"
                                     : tool.problem;
        return false;
    }
    std::vector<std::string> argv;
    argv.reserve(args.size() + 1);
    argv.push_back(tool.path);
    argv.insert(argv.end(), args.begin(), args.end());

    SubprocessOptions options;
    options.workingDir = PathUtf8(workDir);
    options.stderrFile = workDir / "stderr.txt";

    Subprocess child;
    {
        std::lock_guard lock(m_runningMutex);
        if (m_cancelled.load()) {
            error = "cancelled";
            return false;
        }
        m_running.push_back(&child);
    }
    stdoutText.clear();
    exitCode = child.Run(
        argv,
        [&](const std::string& line) {
            stdoutText += line;
            stdoutText += '\n';
        },
        options);
    {
        std::lock_guard lock(m_runningMutex);
        m_running.erase(std::remove(m_running.begin(), m_running.end(), &child), m_running.end());
    }
    if (m_cancelled.load()) {
        error = "cancelled";
        return false;
    }
    if (exitCode < 0) {
        error = "could not start " + tool.path;
        return false;
    }
    if (stdoutText.empty()) {
        std::vector<uint8_t> err;
        ReadWholeFile(workDir / "stderr.txt", err);
        std::string text(err.begin(), err.end());
        error = std::string(RipToolDisplayName(tool.kind)) + " printed nothing (exit " +
                std::to_string(exitCode) + ")" + (text.empty() ? "" : ": " + FirstLine(text));
        return false;
    }
    return true;
}

std::vector<std::string> RipToolRunner::XfdCommonArgs() const
{
    std::vector<std::string> args{"-j", "--timeout", std::to_string(m_settings.timeoutSeconds)};
    // Always name the slaves folder: left to itself xfdnative also reads $XFD_SLAVES or a
    // 'slaves' folder beside it. "noslaves" (empty, made by the caller) means the slaves built
    // into xfdnative and nothing else.
    args.push_back("-x");
    args.push_back(m_settings.xfdSlavesDir.empty() ? "noslaves" : m_settings.xfdSlavesDir);
    return args;
}

bool RipToolRunner::RunXfdFiles(const std::vector<std::span<const uint8_t>>& inputs,
                                const std::vector<std::string>& modeArgs, bool readOutputs,
                                std::vector<PackerResult>& out, std::string& error)
{
    out.clear();
    if (inputs.empty())
        return true;
    WorkDir work;
    if (!work.Ok()) {
        error = kNoWorkDir;
        return false;
    }
    std::error_code ec;
    fs::create_directory(work.Path() / "in", ec);
    fs::create_directory(work.Path() / "noslaves", ec);
    if (readOutputs)
        fs::create_directory(work.Path() / "out", ec);

    for (size_t first = 0; first < inputs.size(); first += kFilesPerRun) {
        const size_t last = std::min(inputs.size(), first + kFilesPerRun);
        std::vector<std::string> args = XfdCommonArgs();
        args.insert(args.end(), modeArgs.begin(), modeArgs.end());
        for (size_t i = first; i < last; ++i) {
            const auto name = std::to_string(i);
            if (!WriteWholeFile(work.Path() / "in" / name, inputs[i])) {
                error = "could not write a temporary file";
                return false;
            }
            args.push_back("in/" + name);
        }

        std::string text;
        int exitCode = 0;
        if (!RunTool(m_xfd, args, work.Path(), text, exitCode, error))
            return false;
        std::vector<PackerResult> batch;
        if (!ParseXfdReport(text, batch, error))
            return false;
        if (batch.size() != last - first) {
            error = "xfdnative reported " + std::to_string(batch.size()) + " files for " +
                    std::to_string(last - first);
            return false;
        }
        for (size_t k = 0; k < batch.size(); ++k) {
            auto& r = batch[k];
            const auto name = std::to_string(first + k);
            if (readOutputs && r.status == "decrunched") {
                if (!ReadWholeFile(work.Path() / "out" / name, r.output)) {
                    r.status = "error";
                    r.error = "the decrunched file could not be read back";
                }
            }
            fs::remove(work.Path() / "in" / name, ec);
            out.push_back(std::move(r));
        }
    }
    return true;
}

bool RipToolRunner::Identify(const std::vector<std::span<const uint8_t>>& inputs,
                             std::vector<PackerResult>& out, std::string& error)
{
    return RunXfdFiles(inputs, {"-i"}, false, out, error);
}

bool RipToolRunner::Decrunch(const std::vector<std::span<const uint8_t>>& inputs, bool allLayers,
                             XfdAddressHeader header, std::vector<PackerResult>& out,
                             std::string& error)
{
    std::vector<std::string> mode;
    if (allLayers)
        mode.push_back("-a");
    if (header == XfdAddressHeader::Pro)
        mode.push_back("-p");
    else if (header == XfdAddressHeader::Simple)
        mode.push_back("-s");
    mode.push_back("-o");
    mode.push_back("out");
    return RunXfdFiles(inputs, mode, true, out, error);
}

bool RipToolRunner::Unlink(std::span<const uint8_t> input, UnlinkResult& out, std::string& error)
{
    out = {};
    WorkDir work;
    if (!work.Ok()) {
        error = kNoWorkDir;
        return false;
    }
    std::error_code ec;
    fs::create_directory(work.Path() / "noslaves", ec);
    if (!WriteWholeFile(work.Path() / "in", input)) {
        error = "could not write a temporary file";
        return false;
    }
    std::vector<std::string> args = XfdCommonArgs();
    args.insert(args.end(), {"-u", "in", "part1", "part2"});
    std::string text;
    int exitCode = 0;
    if (!RunTool(m_xfd, args, work.Path(), text, exitCode, error))
        return false;
    if (!ParseXfdUnlinkReport(text, out, error))
        return false;
    if (out.status == "unlinked") {
        if (!ReadWholeFile(work.Path() / "part1", out.part1) ||
            !ReadWholeFile(work.Path() / "part2", out.part2)) {
            out.status = "error";
            out.error = "the two parts could not be read back";
        }
    }
    return true;
}

bool RipToolRunner::ListSlaves(std::vector<XfdSlave>& out, std::string& error)
{
    WorkDir work;
    if (!work.Ok()) {
        error = kNoWorkDir;
        return false;
    }
    std::error_code ec;
    fs::create_directory(work.Path() / "noslaves", ec);
    std::vector<std::string> args = XfdCommonArgs();
    args.push_back("-l");
    std::string text;
    int exitCode = 0;
    if (!RunTool(m_xfd, args, work.Path(), text, exitCode, error))
        return false;
    return ParseXfdSlaveList(text, out, error);
}

bool RipToolRunner::Scan(std::span<const uint8_t> input, const RipScanOptions& options,
                         std::vector<RipFinding>& out, std::string& error)
{
    out.clear();
    if (!options.music && !options.data)
        return true;
    WorkDir work;
    if (!work.Ok()) {
        error = kNoWorkDir;
        return false;
    }
    if (!WriteWholeFile(work.Path() / "in.bin", input)) {
        error = "could not write a temporary file";
        return false;
    }
    // prowiz reads an extension table, "_types_", from its working directory; this one has none,
    // so it uses its own.
    std::vector<std::string> args{"-j", "-q"};
    if (options.music && !options.data)
        args.push_back("-r");
    else if (options.data && !options.music)
        args.push_back("-d");
    if (options.scanOnly)
        args.push_back("-s");
    else {
        args.push_back("-o");
        args.push_back("out");
    }
    args.push_back("in.bin");

    std::string text;
    int exitCode = 0;
    if (!RunTool(m_prowiz, args, work.Path(), text, exitCode, error))
        return false;
    if (!ParseProwizReport(text, out, error))
        return false;
    if (!options.scanOnly) {
        for (auto& finding : out) {
            for (auto& file : finding.files) {
                if (SafeFileName(file.name))
                    ReadWholeFile(work.Path() / "out" / file.name, file.data);
            }
        }
    }
    return true;
}

} // namespace adm::core

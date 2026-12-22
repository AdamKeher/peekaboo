#include "McpRipTools.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"
#include "McpServer.h"
#include "McpToolHandler.h"
#include "RipToolsService.h"

namespace adm::core {

using json = nlohmann::json;

namespace {

constexpr int64_t kJobBudgetMs = 120000;
constexpr uint32_t kMaxMemory = 64u * 1024 * 1024;

json Err(const std::string& msg) { return json{{"error", msg}}; }
json Unavailable(const std::string& hint) { return json{{"available", false}, {"hint", hint}}; }
json Retry()
{
    return json{{McpServer::kRetryKey, true}, {McpServer::kRetryBudgetKey, kJobBudgetMs}};
}
std::string Hex(uint32_t v) { return fmt::format("${:06X}", v); }

json StrSchema(const char* d) { return {{"type", "string"}, {"description", d}}; }
json IntSchema(const char* d) { return {{"type", "integer"}, {"description", d}}; }
json BoolSchema(const char* d) { return {{"type", "boolean"}, {"description", d}}; }
json AddrSchema(const char* d)
{
    return {{"type", {"integer", "string"}},
            {"description", std::string(d) + " (a number, or \"$C00000\" / \"0xC00000\")"}};
}
json EnumSchema(const char* d, std::vector<std::string> values)
{
    return {{"type", "string"}, {"description", d}, {"enum", values}};
}

bool GetAddr(const json& args, const char* key, uint32_t& out)
{
    if (!args.contains(key))
        return false;
    const auto& v = args[key];
    if (v.is_number_unsigned() || v.is_number_integer()) {
        const auto n = v.get<int64_t>();
        if (n < 0 || n > 0xFFFFFFFFll)
            return false;
        out = static_cast<uint32_t>(n);
        return true;
    }
    if (!v.is_string())
        return false;
    std::string s = v.get<std::string>();
    int base = 10;
    if (!s.empty() && s[0] == '$') {
        s.erase(0, 1);
        base = 16;
    } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.erase(0, 2);
        base = 16;
    }
    if (s.empty())
        return false;
    char* end = nullptr;
    const unsigned long long n = std::strtoull(s.c_str(), &end, base);
    if (!end || *end != '\0' || n > 0xFFFFFFFFull)
        return false;
    out = static_cast<uint32_t>(n);
    return true;
}

std::string Base64(std::span<const uint8_t> data)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        const uint32_t n = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out += t[(n >> 18) & 63];
        out += t[(n >> 12) & 63];
        out += t[(n >> 6) & 63];
        out += t[n & 63];
    }
    if (i < data.size()) {
        uint32_t n = data[i] << 16;
        if (i + 1 < data.size())
            n |= data[i + 1] << 8;
        out += t[(n >> 18) & 63];
        out += t[(n >> 12) & 63];
        out += i + 1 < data.size() ? t[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string HexBytes(std::span<const uint8_t> data)
{
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data)
        out += fmt::format("{:02X}", b);
    return out;
}

bool ReadHostFile(const std::string& path, std::vector<uint8_t>& out)
{
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteHostFile(const std::filesystem::path& path, std::span<const uint8_t> data)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

ArMemoryAccess MemoryOf(adm::AmigaEmulator* emu)
{
    ArMemoryAccess mem;
    std::vector<ArMemoryAccess::Region> regions;
    if (emu)
        for (const auto& r : emu->GetMemoryRegions())
            regions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
    mem.SetRegions(std::move(regions));
    return mem;
}

// What a tool works on: a disk file (path), a host file (hostPath), memory (addr + len) or,
// for scan_rips, the whole disk image (image: true).
struct Source
{
    std::vector<uint8_t> bytes;
    std::string what;
    std::string diskPath; // a disk file
    bool memory = false;
    uint32_t base = 0;
    bool image = false;
};

bool ReadSource(const json& args, const McpHost& host, bool allowImage, Source& src, json& fail)
{
    std::string error;
    if (args.value("image", false)) {
        if (!allowImage) {
            fail = Err("image is for scan_rips only");
            return false;
        }
        if (!host.rip.readDiskImage || !host.rip.readDiskImage(src.bytes, error)) {
            fail = Unavailable(error.empty() ? "No disk image is open." : error);
            return false;
        }
        src.what = "the disk image";
        src.image = true;
        return true;
    }
    if (args.contains("path")) {
        if (!args["path"].is_string())
            return fail = Err("path must be a string"), false;
        src.diskPath = args["path"].get<std::string>();
        if (!host.rip.readDiskFile || !host.rip.readDiskFile(src.diskPath, src.bytes, error)) {
            fail = Err(error.empty() ? "no such file on the disk" : error);
            return false;
        }
        src.what = src.diskPath;
        return true;
    }
    if (args.contains("hostPath")) {
        if (!args["hostPath"].is_string())
            return fail = Err("hostPath must be a string"), false;
        const auto path = args["hostPath"].get<std::string>();
        if (!ReadHostFile(path, src.bytes)) {
            fail = Err("cannot read " + path);
            return false;
        }
        src.what = path;
        return true;
    }
    uint32_t addr = 0, len = 0;
    if (GetAddr(args, "addr", addr)) {
        if (!GetAddr(args, "len", len) || len == 0 || len > kMaxMemory) {
            fail = Err(fmt::format("addr needs len, 1 to {} bytes", kMaxMemory));
            return false;
        }
        auto* emu = host.emulator ? host.emulator() : nullptr;
        if (!emu || (host.isRunning && !host.isRunning())) {
            fail = Unavailable("Reading memory needs a running emulator.");
            return false;
        }
        auto mem = MemoryOf(emu);
        src.bytes.resize(len);
        if (mem.Read(addr, src.bytes.data(), len) == 0) {
            fail = Err("nothing is mapped at " + Hex(addr));
            return false;
        }
        src.memory = true;
        src.base = addr;
        src.what = Hex(addr) + "-" + Hex(addr + len);
        return true;
    }
    fail = Err(allowImage ? "pass path, hostPath, addr + len, or image: true"
                          : "pass path (a disk file), hostPath (a host file) or addr + len");
    return false;
}

json ToolJson(const RipToolInfo& t)
{
    json j{{"available", t.Usable()}};
    if (!t.path.empty())
        j["path"] = t.path;
    if (!t.version.empty())
        j["version"] = t.version;
    if (!t.source.empty())
        j["source"] = t.source;
    if (!t.problem.empty())
        j["problem"] = t.problem;
    return j;
}

json PackerJson(const PackerResult& r)
{
    json j{{"status", r.status}, {"crunched", r.Crunched()}};
    if (r.Crunched()) {
        j["packer"] = r.packer;
        j["chain"] = r.PackerChain();
        j["type"] = r.type;
        if (!r.protection.empty())
            j["protection"] = r.protection;
        json layers = json::array();
        for (const auto& l : r.layers) {
            json lj{{"packer", l.packer}, {"type", l.type}};
            if (l.size)
                lj["decrunchedSize"] = *l.size;
            layers.push_back(lj);
        }
        j["layers"] = layers;
    }
    if (!r.linker.empty())
        j["linker"] = r.linker;
    if (r.loadAddress)
        j["loadAddress"] = Hex(*r.loadAddress);
    if (r.jumpAddress)
        j["jumpAddress"] = Hex(*r.jumpAddress);
    if (!r.error.empty())
        j["error"] = r.error;
    return j;
}

// One job per distinct call (tool + arguments): started on the first dispatch, collected by
// the re-dispatch that finds it done.
struct Job
{
    std::atomic<bool> done{false};
    // A call whose HTTP request gave up leaves its job behind: a later call with the same
    // arguments starts afresh rather than collect a stale result
    std::chrono::steady_clock::time_point finishedAt;
    std::function<void(RipToolRunner&)> work;
    std::function<json()> finish; // main thread: side effects and the reply
};

std::map<std::string, std::shared_ptr<Job>>& Jobs()
{
    static std::map<std::string, std::shared_ptr<Job>> jobs;
    return jobs;
}

// The reply when `key`'s job has finished, a retry while it runs, nullopt when there is none.
std::optional<json> Collect(const std::string& key)
{
    auto& jobs = Jobs();
    auto it = jobs.find(key);
    if (it == jobs.end())
        return std::nullopt;
    if (!it->second->done.load())
        return Retry();
    auto job = it->second;
    jobs.erase(it);
    if (std::chrono::steady_clock::now() - job->finishedAt > std::chrono::seconds(5))
        return std::nullopt;
    return job->finish();
}

json Start(const std::string& key, const McpHost& host, bool prowiz, std::shared_ptr<Job> job)
{
    RipToolsService* service = host.rip.service ? host.rip.service() : nullptr;
    if (!service)
        return Unavailable("The packer tools are not available.");
    const auto status = service->GetStatus();
    const auto& tool = prowiz ? status.prowiz : status.xfd;
    if (!status.located)
        return Unavailable("Still looking for the tools - try again in a moment.");
    if (!tool.Usable())
        return Unavailable(RipToolsService::Describe(tool) +
                           ". Set its path in Preferences > General.");
    Jobs()[key] = job;
    service->Post([job](RipToolRunner& r) {
        job->work(r);
        job->finishedAt = std::chrono::steady_clock::now();
        job->done.store(true);
    });
    return Retry();
}

// ---- the tools -------------------------------------------------------------------------------

json GetRipTools(const std::string& key, const json& args, const McpHost& host)
{
    RipToolsService* service = host.rip.service ? host.rip.service() : nullptr;
    if (!service)
        return Unavailable("The packer tools are not available.");
    const auto status = service->GetStatus();
    json reply{{"located", status.located},
               {"xfdnative", ToolJson(status.xfd)},
               {"prowiz", ToolJson(status.prowiz)}};
    if (!args.value("includeSlaves", false) || !status.xfd.Usable())
        return reply;

    auto job = std::make_shared<Job>();
    auto slaves = std::make_shared<std::vector<XfdSlave>>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    job->work = [=](RipToolRunner& r) { *ok = r.ListSlaves(*slaves, *error); };
    job->finish = [=]() mutable {
        if (!*ok) {
            reply["slavesError"] = *error;
            return reply;
        }
        json list = json::array();
        for (const auto& s : *slaves)
            list.push_back({{"name", s.name}, {"type", s.type}, {"source", s.source}});
        reply["slaves"] = list;
        return reply;
    };
    return Start(key, host, false, job);
}

json IdentifyPacker(const std::string& key, const json& args, const McpHost& host)
{
    Source src;
    json fail;
    if (!ReadSource(args, host, false, src, fail))
        return fail;
    auto job = std::make_shared<Job>();
    auto bytes = std::make_shared<std::vector<uint8_t>>(std::move(src.bytes));
    auto results = std::make_shared<std::vector<PackerResult>>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    const std::string what = src.what;
    job->work = [=](RipToolRunner& r) { *ok = r.Identify({*bytes}, *results, *error); };
    job->finish = [=]() {
        if (!*ok || results->empty())
            return Err("xfd-native: " + *error);
        json j = PackerJson(results->front());
        j["source"] = what;
        j["size"] = bytes->size();
        return j;
    };
    return Start(key, host, false, job);
}

json Decrunch(const std::string& key, const json& args, const McpHost& host)
{
    Source src;
    json fail;
    if (!ReadSource(args, host, false, src, fail))
        return fail;
    const auto output = args.value("output", std::string("none"));
    if (output != "none" && output != "base64" && output != "hex")
        return Err("output must be none, base64 or hex");
    const auto headerName = args.value("header", std::string("none"));
    XfdAddressHeader header = XfdAddressHeader::None;
    if (headerName == "pro")
        header = XfdAddressHeader::Pro;
    else if (headerName == "simple")
        header = XfdAddressHeader::Simple;
    else if (headerName != "none")
        return Err("header must be none, pro or simple");
    const bool replace = args.value("replace", false);
    if (replace && src.diskPath.empty())
        return Err("replace works on a disk file (path)");
    if (replace && !host.rip.replaceDiskFile)
        return Unavailable("No disk document that can be written.");
    // replace writes when the job ends: to this disk's file as it is now, or not at all
    ArDiskFileRef fileRef;
    if (replace) {
        std::string refError;
        if (!RefDiskFile(host.rip, src.diskPath, src.bytes, fileRef, refError))
            return Err(refError);
    }
    uint32_t writeAddr = 0;
    const bool toMemory = GetAddr(args, "writeAddr", writeAddr);
    const std::string saveTo = args.value("saveTo", std::string());
    const uint32_t maxBytes = args.value("maxBytes", 4096u);
    const bool allLayers = args.value("allLayers", true);

    auto job = std::make_shared<Job>();
    auto bytes = std::make_shared<std::vector<uint8_t>>(std::move(src.bytes));
    auto results = std::make_shared<std::vector<PackerResult>>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    const std::string what = src.what;
    const std::string diskPath = src.diskPath;
    job->work = [=](RipToolRunner& r) {
        *ok = r.Decrunch({*bytes}, allLayers, header, *results, *error);
    };
    job->finish = [=, &host]() {
        if (!*ok || results->empty())
            return Err("xfd-native: " + *error);
        const auto& res = results->front();
        json j = PackerJson(res);
        j["source"] = what;
        j["size"] = bytes->size();
        if (res.status != "decrunched")
            return j;
        j["decrunchedSize"] = res.output.size();
        if (!res.outputHeader.empty())
            j["header"] = res.outputHeader;
        if (output != "none") {
            const size_t n =
                maxBytes == 0 ? res.output.size() : std::min<size_t>(res.output.size(), maxBytes);
            const std::span<const uint8_t> part(res.output.data(), n);
            j["encoding"] = output;
            j["data"] = output == "hex" ? HexBytes(part) : Base64(part);
            j["truncated"] = n < res.output.size();
        }
        if (!saveTo.empty()) {
            if (WriteHostFile(std::filesystem::u8path(saveTo), res.output))
                j["saved"] = saveTo;
            else
                j["saveError"] = "cannot write " + saveTo;
        }
        if (toMemory) {
            auto mem = MemoryOf(host.emulator ? host.emulator() : nullptr);
            std::string werr;
            if (mem.Write(writeAddr, res.output.data(), res.output.size(), werr)) {
                j["written"] = {{"addr", Hex(writeAddr)},
                                {"end", Hex(writeAddr + static_cast<uint32_t>(res.output.size()))}};
                if (host.onStateChanged)
                    host.onStateChanged();
            } else {
                j["writeError"] = werr;
            }
        }
        if (replace) {
            std::string rerr;
            if (ReplaceDiskFileIfUnchanged(host.rip, fileRef, res.output, rerr))
                j["replaced"] = diskPath;
            else
                j["replaceError"] = rerr;
        }
        return j;
    };
    return Start(key, host, false, job);
}

json Unlink(const std::string& key, const json& args, const McpHost& host)
{
    Source src;
    json fail;
    if (!ReadSource(args, host, false, src, fail))
        return fail;
    if (src.memory)
        return Err("unlink works on a file: path or hostPath");
    const std::string saveDir = args.value("saveDir", std::string());
    auto job = std::make_shared<Job>();
    auto bytes = std::make_shared<std::vector<uint8_t>>(std::move(src.bytes));
    auto result = std::make_shared<UnlinkResult>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    const std::string what = src.what;
    job->work = [=](RipToolRunner& r) { *ok = r.Unlink(*bytes, *result, *error); };
    job->finish = [=]() {
        if (!*ok)
            return Err("xfd-native: " + *error);
        json j{{"source", what}, {"status", result->status}};
        if (!result->linker.empty())
            j["linker"] = result->linker;
        if (!result->error.empty())
            j["error"] = result->error;
        if (result->status != "unlinked")
            return j;
        j["parts"] = {result->part1.size(), result->part2.size()};
        if (!saveDir.empty()) {
            const auto name = std::filesystem::u8path(what).filename();
            json saved = json::array();
            int n = 1;
            for (const auto* part : {&result->part1, &result->part2}) {
                auto p = std::filesystem::u8path(saveDir) / name;
                p += "." + std::to_string(n++);
                const auto u8 = p.generic_u8string();
                const std::string s(u8.begin(), u8.end());
                if (WriteHostFile(p, *part))
                    saved.push_back(s);
                else
                    j["saveError"] = "cannot write " + s;
            }
            j["saved"] = saved;
        }
        return j;
    };
    return Start(key, host, false, job);
}

json ScanRips(const std::string& key, const json& args, const McpHost& host)
{
    Source src;
    json fail;
    if (!ReadSource(args, host, true, src, fail))
        return fail;
    RipScanOptions options;
    options.music = args.value("music", true);
    options.data = args.value("data", true);
    if (!options.music && !options.data)
        return Err("music and data cannot both be false");
    const std::string saveDir = args.value("saveDir", std::string());

    auto job = std::make_shared<Job>();
    auto bytes = std::make_shared<std::vector<uint8_t>>(std::move(src.bytes));
    auto findings = std::make_shared<std::vector<RipFinding>>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    const std::string what = src.what;
    const bool memory = src.memory;
    const uint32_t base = src.base;
    job->work = [=](RipToolRunner& r) { *ok = r.Scan(*bytes, options, *findings, *error); };
    job->finish = [=, &host]() {
        if (!*ok)
            return Err("prowiz: " + *error);
        if (host.rip.showRips)
            host.rip.showRips(memory, what, base, *findings); // the Music & Packers window
        json list = json::array();
        for (const auto& f : *findings) {
            json fj{{"index", f.index},   {"format", f.format}, {"kind", f.kind},
                    {"status", f.status}, {"offset", f.offset}, {"size", f.size}};
            if (memory)
                fj["addr"] = Hex(base + f.offset);
            if (f.missing)
                fj["missing"] = f.missing;
            if (f.headerRebuilt)
                fj["headerRebuilt"] = true;
            json files = json::array();
            for (const auto& file : f.files) {
                json fileJ{{"name", file.name}, {"role", file.role}, {"size", file.size}};
                if (!saveDir.empty() && !file.data.empty()) {
                    const auto p =
                        std::filesystem::u8path(saveDir) / std::filesystem::u8path(file.name);
                    if (WriteHostFile(p, file.data)) {
                        const auto u8 = p.generic_u8string();
                        fileJ["saved"] = std::string(u8.begin(), u8.end());
                    }
                }
                files.push_back(fileJ);
            }
            fj["files"] = files;
            list.push_back(fj);
        }
        return json{
            {"source", what}, {"size", bytes->size()}, {"count", list.size()}, {"findings", list}};
    };
    return Start(key, host, true, job);
}

const std::vector<std::string> kToolNames = {"get_rip_tools", "identify_packer", "decrunch",
                                             "unlink", "scan_rips"};

} // namespace

const std::vector<std::string>& McpRipToolNames() { return kToolNames; }

void AppendMcpRipToolManifest(json& tools)
{
    auto tool = [&](const char* name, const std::string& desc, json properties) {
        if (!properties.is_object())
            properties = json::object();
        tools.push_back({{"name", name},
                         {"description", desc},
                         {"inputSchema", {{"type", "object"}, {"properties", properties}}}});
    };
    const json sourceProps = {{"path", StrSchema("a file on the open disk, e.g. \"c/dir\"")},
                              {"hostPath", StrSchema("a file on the host instead")},
                              {"addr", AddrSchema("emulated memory instead: where it starts")},
                              {"len", AddrSchema("with addr: how many bytes")}};

    tool("get_rip_tools",
         "Whether xfd-native (crunched files) and prowiz (music modules, packed modules, crunched "
         "data) were found, with their versions and paths, or why not. They are separate "
         "programs Peekaboo runs; Preferences > General names them.",
         {{"includeSlaves", BoolSchema("also list every packer xfd-native knows")}});

    json identify = sourceProps;
    tool("identify_packer",
         "Name the cruncher that packed a disk file, host file or stretch of memory (xfd-native: "
         "PowerPacker, Imploder, CrunchMania, Shrinkler, XPK and the rest), its kind "
         "(executable, data, or an absolute-address image), and the linker of a linked "
         "executable. list_disk_files already carries every disk file's packer.",
         identify);

    json decrunch = sourceProps;
    decrunch["allLayers"] = BoolSchema("keep decrunching while the result is crunched again "
                                       "(default true)");
    decrunch["header"] = EnumSchema("for an absolute-address image: wrap it in xfdDecrunch's "
                                    "loader so it runs as an executable (default none)",
                                    {"none", "pro", "simple"});
    decrunch["output"] =
        EnumSchema("return the decrunched bytes (default none)", {"none", "base64", "hex"});
    decrunch["maxBytes"] = IntSchema("most bytes returned with output (default 4096, 0 = all)");
    decrunch["saveTo"] = StrSchema("write the result to this host file");
    decrunch["writeAddr"] = AddrSchema("write the result into emulated memory here");
    decrunch["replace"] = BoolSchema("replace the disk file (path) with the result, keeping "
                                     "its name and protection bits");
    tool("decrunch",
         "Decrunch a disk file, host file or stretch of memory with xfd-native, which runs "
         "xfdmaster's original 68k decrunchers. Reports the packer layers and the size; the "
         "result can come back in the reply, go to a host file, into memory, or replace the "
         "disk file.",
         decrunch);

    tool("unlink",
         "Split an executable a linker joined from two programs (4EB9/4EF9, Glue, XLink, ...) "
         "into its two parts, with xfd-native.",
         {{"path", StrSchema("a file on the open disk")},
          {"hostPath", StrSchema("a host file instead")},
          {"saveDir", StrSchema("write the parts here as <name>.1 and <name>.2")}});

    json scan = sourceProps;
    scan["image"] = BoolSchema("scan the whole disk image, blocks and all");
    scan["music"] = BoolSchema("modules, packed modules and synth music (default true)");
    scan["data"] = BoolSchema("executable and data crunchers (default true)");
    scan["saveDir"] =
        StrSchema("write every find here: the rip, and a packed module's ProTracker conversion");
    tool("scan_rips",
         "Find music modules (ProTracker and 100+ packed formats, converted back to "
         "ProTracker), synth music and crunched data inside a disk file, the disk image or "
         "memory, with prowiz. Fills the Music & Packers window as well.",
         scan);
}

std::optional<json> DispatchMcpRipTool(const std::string& name, const json& args,
                                       const McpHost& host)
{
    if (std::find(kToolNames.begin(), kToolNames.end(), name) == kToolNames.end())
        return std::nullopt;
    const std::string key = name + args.dump();
    if (auto collected = Collect(key))
        return collected;
    if (name == "get_rip_tools")
        return GetRipTools(key, args, host);
    if (name == "identify_packer")
        return IdentifyPacker(key, args, host);
    if (name == "decrunch")
        return Decrunch(key, args, host);
    if (name == "unlink")
        return Unlink(key, args, host);
    return ScanRips(key, args, host);
}

} // namespace adm::core

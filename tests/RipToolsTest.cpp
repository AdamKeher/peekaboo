#include "core/RipTools.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <thread>

#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/McpRipTools.h"
#include "core/McpServer.h"
#include "core/McpToolHandler.h"
#include "core/MemorySearcher.h"
#include "core/RipHost.h"
#include "core/RipToolsService.h"

using namespace adm::core;

namespace {

// Reports as xfdnative 0.5.0 and prowiz 2.2.0 print them (recorded, then trimmed).
const char* kXfdIdentify = R"({
  "program": "xfdnative",
  "version": "0.5.0",
  "schema": 1,
  "mode": "identify",
  "files": [
    {"path": "in/0", "size": 1680, "status": "crunched", "packer": "Cranker", "type": "data", "protection": null, "layers": [{"packer": "Cranker", "type": "data", "protection": null, "size": null}], "linker": null, "output": null, "address": null, "error": null},
    {"path": "in/1", "size": 1740, "status": "not_crunched", "packer": null, "type": null, "protection": null, "layers": [], "linker": "4EF9 Linker", "output": null, "address": null, "error": null},
    {"path": "in/2", "size": 444, "status": "crunched", "packer": "L-Packer ZX0", "type": "executable", "protection": null, "layers": [{"packer": "L-Packer ZX0", "type": "executable", "protection": null, "size": null}], "linker": null, "output": null, "address": null, "error": null}
  ],
  "error": null
}
)";

const char* kXfdDecrunch = R"({
  "program": "xfdnative",
  "version": "0.5.0",
  "schema": 1,
  "mode": "decrunch",
  "files": [
    {"path": "in/0", "size": 1680, "status": "decrunched", "packer": "Imploder", "type": "executable", "protection": null, "layers": [{"packer": "Imploder", "type": "executable", "protection": null, "size": 3000}, {"packer": "PowerPacker 4.0", "type": "executable", "protection": null, "size": 5000}], "linker": null, "output": {"path": "out/0", "size": 5000, "header": null}, "address": null, "error": null},
    {"path": "in/1", "size": 900, "status": "decrunched", "packer": "DefJam 3.2", "type": "address", "protection": "key16", "layers": [{"packer": "DefJam 3.2", "type": "address", "protection": "key16", "size": 2000}], "linker": null, "output": {"path": "out/1", "size": 2032, "header": "pro"}, "address": {"load": 2048, "jump": 2052}, "error": null},
    {"path": "in/2", "size": 12, "status": "failed", "packer": "Cranker", "type": "data", "protection": null, "layers": [{"packer": "Cranker", "type": "data", "protection": null, "size": null}], "linker": null, "output": null, "address": null, "error": "Decrunch failed: Corrupted data", "a_field_from_a_later_version": 7}
  ],
  "error": null
}
)";

const char* kProwizRip = R"({
  "program": "prowiz",
  "version": "2.2.0",
  "schema": 1,
  "engine": "Pro-Wizard 1.70a",
  "input": {"path": "in.bin", "size": 17722},
  "modes": ["music", "data"],
  "formats": "all",
  "scan_only": false,
  "output_dir": "out",
  "findings": [
    {"index": 0, "format": "StarTrekker Packer module", "format_id": 21, "kind": "music", "status": "saved", "offset": 3000, "size": 9614, "ext": "StarTrekkerPack", "header_rebuilt": false, "restored": false, "files": [{"name": "0.StarTrekkerPack", "path": "out/0.StarTrekkerPack", "role": "rip", "size": 9614, "written": true}, {"name": "0.mod", "path": "out/0.mod", "role": "converted", "size": 10000, "written": true}]},
    {"index": 1, "format": "Pro|Star|whatever tracker 4 channels module", "format_id": 22, "kind": "music", "status": "truncated", "offset": 15614, "size": 2108, "missing": 40, "ext": "mod", "header_rebuilt": false, "restored": true, "files": [{"name": "1.mod", "path": "out/1.mod", "role": "rip", "size": 2108, "written": true}]}
  ],
  "summary": {"found": 2, "saved": 2, "files": 3},
  "error": null
}
)";

} // namespace

TEST(RipToolsTest, ParsesXfdIdentify)
{
    std::vector<PackerResult> r;
    std::string error;
    ASSERT_TRUE(ParseXfdReport(kXfdIdentify, r, error)) << error;
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[0].status, "crunched");
    EXPECT_EQ(r[0].packer, "Cranker");
    EXPECT_EQ(r[0].type, "data");
    EXPECT_TRUE(r[0].Crunched());
    ASSERT_EQ(r[0].layers.size(), 1u);
    EXPECT_FALSE(r[0].layers[0].size.has_value());
    EXPECT_FALSE(r[1].Crunched());
    EXPECT_EQ(r[1].linker, "4EF9 Linker");
    EXPECT_EQ(r[2].type, "executable");
}

TEST(RipToolsTest, ParsesXfdDecrunchLayersAddressAndFailure)
{
    std::vector<PackerResult> r;
    std::string error;
    ASSERT_TRUE(ParseXfdReport(kXfdDecrunch, r, error)) << error;
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[0].PackerChain(), "Imploder > PowerPacker 4.0");
    EXPECT_TRUE(r[0].hasOutput);
    EXPECT_EQ(r[0].outputSize, 5000u);
    ASSERT_EQ(r[0].layers.size(), 2u);
    EXPECT_EQ(r[0].layers[1].size.value_or(0), 5000u);

    EXPECT_EQ(r[1].protection, "key16");
    EXPECT_EQ(r[1].outputHeader, "pro");
    EXPECT_EQ(r[1].loadAddress.value_or(0), 2048u);
    EXPECT_EQ(r[1].jumpAddress.value_or(0), 2052u);

    EXPECT_TRUE(r[2].Failed());
    EXPECT_EQ(r[2].error, "Decrunch failed: Corrupted data");
}

TEST(RipToolsTest, RefusesOtherSchemasAndNonReports)
{
    std::vector<PackerResult> r;
    std::string error;
    EXPECT_FALSE(ParseXfdReport(R"({"program":"xfdnative","schema":2,"files":[]})", r, error));
    EXPECT_NE(error.find("schema 2"), std::string::npos);
    EXPECT_FALSE(ParseXfdReport("Usage: xfdnative [options] SOURCE [DEST]\n", r, error));
    EXPECT_NE(error.find("Usage"), std::string::npos);
    EXPECT_FALSE(ParseXfdReport(
        R"({"schema":1,"mode":"identify","files":[],"error":"Cannot read slave directory x"})", r,
        error));
    EXPECT_EQ(error, "Cannot read slave directory x");
}

TEST(RipToolsTest, ParsesXfdUnlinkAndSlaveList)
{
    UnlinkResult u;
    std::string error;
    ASSERT_TRUE(ParseXfdUnlinkReport(
        R"({"schema":1,"mode":"unlink","files":[{"path":"in","size":200,"status":"unlinked","linker":"4EF9 Linker","parts":[{"size":68,"path":"part1"},{"size":120,"path":"part2"}],"error":null}],"error":null})",
        u, error))
        << error;
    EXPECT_EQ(u.status, "unlinked");
    EXPECT_EQ(u.linker, "4EF9 Linker");

    std::vector<XfdSlave> slaves;
    ASSERT_TRUE(ParseXfdSlaveList(
        R"({"schema":1,"mode":"list","slaves":[{"name":"CrunchMania Data","type":"data","source":"internal"}],"count":1,"error":null})",
        slaves, error))
        << error;
    ASSERT_EQ(slaves.size(), 1u);
    EXPECT_EQ(slaves[0].name, "CrunchMania Data");
    EXPECT_EQ(slaves[0].source, "internal");
}

TEST(RipToolsTest, ParsesProwizFindings)
{
    std::vector<RipFinding> f;
    std::string error;
    ASSERT_TRUE(ParseProwizReport(kProwizRip, f, error)) << error;
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(f[0].format, "StarTrekker Packer module");
    EXPECT_EQ(f[0].offset, 3000u);
    EXPECT_EQ(f[0].size, 9614u);
    ASSERT_NE(f[0].File("converted"), nullptr);
    EXPECT_EQ(f[0].File("converted")->name, "0.mod");
    EXPECT_EQ(f[0].File("converted")->size, 10000u);
    EXPECT_EQ(f[1].status, "truncated");
    EXPECT_EQ(f[1].missing, 40u);
    EXPECT_TRUE(f[1].restored);
    EXPECT_EQ(f[1].File("converted"), nullptr);
}

TEST(RipToolsTest, ProwizFatalErrorIsAnError)
{
    std::vector<RipFinding> f;
    std::string error;
    EXPECT_FALSE(ParseProwizReport(
        R"({"program":"prowiz","schema":1,"findings":[],"summary":{"found":0},"error":"cannot read the input file"})",
        f, error));
    EXPECT_EQ(error, "cannot read the input file");
    // nothing found is not an error
    EXPECT_TRUE(ParseProwizReport(R"({"program":"prowiz","schema":1,"findings":[],"error":null})",
                                  f, error));
    EXPECT_TRUE(f.empty());
}

TEST(RipToolsTest, Versions)
{
    EXPECT_EQ(ParseRipToolVersion("xfdnative 0.5.0 (xfdmaster 68k slaves, Musashi 68k core)"),
              "0.5.0");
    EXPECT_EQ(ParseRipToolVersion("prowiz 2.2.0 (Pro-Wizard for PC 1.70a engine)"), "2.2.0");
    EXPECT_EQ(ParseRipToolVersion("m68k thing"), "");
    EXPECT_TRUE(RipToolVersionLess("0.4.0", "0.5.0"));
    EXPECT_TRUE(RipToolVersionLess("0.9.0", "0.10.0"));
    EXPECT_FALSE(RipToolVersionLess("0.5.0", "0.5"));
    EXPECT_FALSE(RipToolVersionLess("2.10.0", "2.2.0"));
}

TEST(RipToolsTest, SanitizeUtf8)
{
    EXPECT_EQ(SanitizeUtf8("plain"), "plain");
    EXPECT_EQ(SanitizeUtf8("caf\xC3\xA9"), "caf\xC3\xA9");
    EXPECT_EQ(SanitizeUtf8("caf\xE9!"), "caf?!");    // Latin-1
    EXPECT_EQ(SanitizeUtf8("\xC0\x80"), "??");       // overlong
    EXPECT_EQ(SanitizeUtf8("\xED\xA0\x80"), "???");  // surrogate
    EXPECT_EQ(SanitizeUtf8("end\xE2\x82"), "end??"); // cut short
}

// Runs the real programs when they can be found: PEEKABOO_TEST_XFDNATIVE / PEEKABOO_TEST_PROWIZ,
// else PATH. Skipped otherwise, so a machine without them still passes.
TEST(RipToolsTest, RunsTheRealTools)
{
    const char* xfdEnv = std::getenv("PEEKABOO_TEST_XFDNATIVE");
    const char* pwEnv = std::getenv("PEEKABOO_TEST_PROWIZ");
    const auto xfd = LocateRipTool(RipToolKind::Xfd, xfdEnv ? xfdEnv : "", {});
    const auto pw = LocateRipTool(RipToolKind::Prowiz, pwEnv ? pwEnv : "", {});
    if (!xfd.Usable() && !pw.Usable())
        GTEST_SKIP() << "neither tool found: " << xfd.problem << "; " << pw.problem;

    RipToolRunner runner(xfd, pw, {});
    std::string error;

    // A minimal hunk executable: HUNK_HEADER, one CODE hunk holding moveq #0,d0 / rts, HUNK_END.
    const std::vector<uint8_t> exe = {0x00, 0x00, 0x03, 0xF3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x00,
                                      0x00, 0x01, 0x70, 0x00, 0x4E, 0x75, 0x00, 0x00, 0x03, 0xF2};
    if (xfd.Usable()) {
        std::vector<PackerResult> r;
        ASSERT_TRUE(runner.Identify({exe, exe}, r, error)) << error;
        ASSERT_EQ(r.size(), 2u);
        EXPECT_EQ(r[0].status, "not_crunched");
        EXPECT_FALSE(r[1].Crunched());

        std::vector<XfdSlave> slaves;
        ASSERT_TRUE(runner.ListSlaves(slaves, error)) << error;
        EXPECT_GT(slaves.size(), 50u);
    }
    if (pw.Usable()) {
        // 1084 bytes of a 4-channel ProTracker module ("M.K.") with one empty pattern
        std::vector<uint8_t> mod(1084 + 1024, 0);
        mod[950] = 1;   // song length
        mod[951] = 127; // restart
        mod[1080] = 'M';
        mod[1081] = '.';
        mod[1082] = 'K';
        mod[1083] = '.';
        std::vector<uint8_t> blob(2000, 0x55);
        blob.insert(blob.end(), mod.begin(), mod.end());
        std::vector<RipFinding> f;
        ASSERT_TRUE(runner.Scan(blob, {}, f, error)) << error;
        // Whatever prowiz makes of so empty a module, the call works and reads back what it wrote
        for (const auto& finding : f)
            for (const auto& file : finding.files)
                EXPECT_EQ(file.data.size(), file.size) << file.name;
    }
}

// ---- the MCP tools -----------------------------------------------------------------------------

TEST(McpRipToolsTest, ManifestListsEveryToolOnce)
{
    nlohmann::json tools = nlohmann::json::array();
    adm::core::AppendMcpRipToolManifest(tools);
    ASSERT_EQ(tools.size(), adm::core::McpRipToolNames().size());
    for (const auto& t : tools) {
        EXPECT_FALSE(t.value("description", std::string()).empty()) << t.dump();
        EXPECT_EQ(t["inputSchema"].value("type", std::string()), "object") << t.dump();
    }
    adm::core::McpToolHandler handler(adm::core::McpHost{});
    const auto manifest = handler.Manifest();
    for (const auto& name : adm::core::McpRipToolNames()) {
        const auto count = std::count_if(manifest.begin(), manifest.end(), [&](const auto& t) {
            return t.value("name", std::string()) == name;
        });
        EXPECT_EQ(count, 1) << name;
    }
}

TEST(McpRipToolsTest, WithoutTheToolsEveryCallSaysWhy)
{
    adm::core::McpHost host;
    for (const auto& name : adm::core::McpRipToolNames()) {
        auto r = adm::core::DispatchMcpRipTool(name, nlohmann::json::object(), host);
        ASSERT_TRUE(r.has_value()) << name;
        const bool ok =
            r->contains("error") || (!r->value("available", true) && r->contains("hint"));
        EXPECT_TRUE(ok) << name << " -> " << r->dump();
    }
    EXPECT_FALSE(adm::core::DispatchMcpRipTool("get_registers", {}, host).has_value());
}

// identify_packer on a host file, through the service and McpServer's retry loop
TEST(McpRipToolsTest, IdentifiesAHostFileWithTheRealTool)
{
    const char* xfdEnv = std::getenv("PEEKABOO_TEST_XFDNATIVE");
    if (!LocateRipTool(RipToolKind::Xfd, xfdEnv ? xfdEnv : "", {}).Usable())
        GTEST_SKIP() << "xfd-native not found";

    adm::core::RipToolsService service;
    RipToolSettings settings;
    settings.xfdPath = xfdEnv ? xfdEnv : "";
    service.Configure(settings, {});
    adm::core::McpHost host;
    host.rip.service = [&service] { return &service; };

    const auto file = std::filesystem::temp_directory_path() / "peekaboo-mcp-rip-test.bin";
    {
        const std::vector<uint8_t> exe = {
            0x00, 0x00, 0x03, 0xF3, 0, 0, 0, 0,    0, 0, 0, 1, 0,    0, 0,    0,    0, 0, 0, 0,
            0,    0,    0,    1,    0, 0, 3, 0xE9, 0, 0, 0, 1, 0x70, 0, 0x4E, 0x75, 0, 0, 3, 0xF2};
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(exe.data()),
                  static_cast<std::streamsize>(exe.size()));
    }
    const auto u8 = file.u8string();
    const nlohmann::json args = {{"hostPath", std::string(u8.begin(), u8.end())}};

    std::optional<nlohmann::json> r;
    for (int i = 0; i < 1500; ++i) { // 30 s
        service.Poll();
        r = adm::core::DispatchMcpRipTool("identify_packer", args, host);
        ASSERT_TRUE(r.has_value());
        const bool waiting = r->contains(adm::core::McpServer::kRetryKey) ||
                             r->value("hint", std::string()).find("Still looking") == 0;
        if (!waiting)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::filesystem::remove(file);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->value("status", std::string()), "not_crunched") << r->dump();
    EXPECT_FALSE(r->value("crunched", true)) << r->dump();
    EXPECT_EQ(r->value("size", 0), 40) << r->dump();
}

// ---- the disk a command read (APP-A2, APP-02) -------------------------------------------------

namespace {

using Bytes = std::vector<uint8_t>;

// Open documents of files by path, one of them in front: what Application::MakeArRipHost's hooks
// see. Every hook works on the one in front when it is called.
struct FakeDisks
{
    std::map<uint32_t, std::map<std::string, Bytes>> docs;
    uint32_t active = 0;

    ArRipHost Host(RipToolsService* service = nullptr)
    {
        ArRipHost host;
        host.service = [service] { return service; };
        host.listDisk = [this](ArDiskListing& out, std::string& error) {
            if (!docs.count(active)) {
                error = "No disk document is open";
                return false;
            }
            out.volume = "Disk" + std::to_string(active);
            out.documentId = active;
            for (const auto& [path, bytes] : docs[active])
                out.entries.push_back({path, 0, false, static_cast<int32_t>(bytes.size())});
            return true;
        };
        host.readDiskFile = [this](const std::string& path, Bytes& out, std::string& error) {
            auto doc = docs.find(active);
            if (doc == docs.end() || !doc->second.count(path)) {
                error = "No file '" + path + "' on the disk";
                return false;
            }
            out = doc->second[path];
            return true;
        };
        host.replaceDiskFile = [this](const std::string& path, const Bytes& data,
                                      std::string& error) {
            auto doc = docs.find(active);
            if (doc == docs.end() || !doc->second.count(path)) {
                error = "No file '" + path + "' on the disk";
                return false;
            }
            doc->second[path] = data;
            return true;
        };
        return host;
    }
};

} // namespace

TEST(RipHostTest, AReplaceLandsOnlyOnTheFileThatWasRead)
{
    FakeDisks disks;
    disks.docs[1]["c/foo"] = {1, 2, 3};
    disks.docs[2]["c/foo"] = {1, 2, 3}; // a copy of the same disk: same bytes, other document
    disks.active = 1;
    const ArRipHost host = disks.Host();
    const Bytes decrunched = {1, 2, 3, 4, 5};

    ArDiskFileRef ref;
    std::string error;
    ASSERT_TRUE(RefDiskFile(host, "c/foo", disks.docs[1]["c/foo"], ref, error)) << error;
    EXPECT_EQ(ref.documentId, 1u);

    // Another disk in front by the time the job ends: nothing is written anywhere
    disks.active = 2;
    EXPECT_FALSE(ReplaceDiskFileIfUnchanged(host, ref, decrunched, error));
    EXPECT_NE(error.find("changed"), std::string::npos) << error;
    EXPECT_EQ(disks.docs[2]["c/foo"], (Bytes{1, 2, 3}));
    EXPECT_EQ(disks.docs[1]["c/foo"], (Bytes{1, 2, 3}));

    // The same disk, but the file was rewritten meanwhile: that is kept
    disks.active = 1;
    disks.docs[1]["c/foo"] = {7, 7};
    error.clear();
    EXPECT_FALSE(ReplaceDiskFileIfUnchanged(host, ref, decrunched, error));
    EXPECT_NE(error.find("changed"), std::string::npos) << error;
    EXPECT_EQ(disks.docs[1]["c/foo"], (Bytes{7, 7}));

    // As it was read: replaced
    disks.docs[1]["c/foo"] = {1, 2, 3};
    error.clear();
    EXPECT_TRUE(ReplaceDiskFileIfUnchanged(host, ref, decrunched, error)) << error;
    EXPECT_EQ(disks.docs[1]["c/foo"], decrunched);
    EXPECT_EQ(disks.docs[2]["c/foo"], (Bytes{1, 2, 3}));

    // No disk to list, no ref
    disks.active = 9;
    EXPECT_FALSE(RefDiskFile(host, "c/foo", decrunched, ref, error));
}

namespace {

RipToolInfo FoundTool(RipToolKind kind)
{
    RipToolInfo info;
    info.kind = kind;
    info.path = kind == RipToolKind::Xfd ? "fake-xfdnative" : "fake-prowiz";
    info.version = "9.9.9";
    info.source = "test";
    return info;
}

// Stands in for xfdnative: every input decrunches to itself with two bytes more
class FakeDecruncher : public RipToolRunner
{
public:
    FakeDecruncher()
        : RipToolRunner(FoundTool(RipToolKind::Xfd), FoundTool(RipToolKind::Prowiz), {})
    {
    }

    bool Decrunch(const std::vector<std::span<const uint8_t>>& inputs, bool, XfdAddressHeader,
                  std::vector<PackerResult>& out, std::string&) override
    {
        out.clear();
        for (const auto& in : inputs) {
            PackerResult r;
            r.status = "decrunched";
            r.packer = "Fake";
            r.type = "data";
            r.output.assign(in.begin(), in.end());
            r.output.push_back(0xAA);
            r.output.push_back(0xBB);
            out.push_back(std::move(r));
        }
        return true;
    }
};

std::unique_ptr<RipToolsService> FakeService()
{
    RipToolsService::Status status;
    status.located = true;
    status.xfd = FoundTool(RipToolKind::Xfd);
    status.prowiz = FoundTool(RipToolKind::Prowiz);
    status.generation = 1;
    return std::make_unique<RipToolsService>(status, std::make_unique<FakeDecruncher>());
}

// Lets the worker finish what is queued; the done callbacks then run, as a frame's Poll runs them
void FinishJobs(RipToolsService& service)
{
    for (int i = 0; i < 500 && service.Pending() > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    service.Poll();
}

} // namespace

// APP-02: XFD R reads c/foo from the disk in front, and the user picks another disk tab with a
// c/foo of its own before the job ends. That one is left alone, and the console says why.
TEST(RipConsoleTest, XfdReplaceWritesOnlyTheDiskItRead)
{
    auto service = FakeService();
    FakeDisks disks;
    disks.docs[1]["c/foo"] = {1, 2, 3};
    disks.docs[2]["c/foo"] = {1, 2, 3}; // a copy of the same disk
    disks.docs[3]["c/foo"] = {4, 5};    // another disk with a file of that name
    ArMemoryAccess mem;
    ArHost host;
    host.rip = disks.Host(service.get());
    ArCommandInterpreter interp(&mem, std::move(host));
    std::string all;
    interp.emitLine = [&all](const ArLine& l) { all += l.text + "\n"; };

    for (const uint32_t other : {2u, 3u}) {
        const Bytes before = disks.docs[other]["c/foo"];
        disks.active = 1;
        all.clear();
        interp.ExecuteLine("XFD R c/foo");
        disks.active = other;
        FinishJobs(*service);
        EXPECT_EQ(disks.docs[other]["c/foo"], before) << "disk " << other << ":\n" << all;
        EXPECT_EQ(disks.docs[1]["c/foo"], (Bytes{1, 2, 3}));
        EXPECT_NE(all.find("changed"), std::string::npos) << all;
    }

    // The same disk in front when the job ends: replaced
    disks.active = 1;
    all.clear();
    interp.ExecuteLine("XFD R c/foo");
    FinishJobs(*service);
    EXPECT_EQ(disks.docs[1]["c/foo"], (Bytes{1, 2, 3, 0xAA, 0xBB})) << all;
    EXPECT_NE(all.find("Replaced c/foo"), std::string::npos) << all;
}

// APP-02: decrunch replace:true, likewise
TEST(McpRipToolsTest, DecrunchReplaceWritesOnlyTheDiskItRead)
{
    auto service = FakeService();
    FakeDisks disks;
    disks.docs[1]["c/foo"] = {1, 2, 3};
    disks.docs[2]["c/foo"] = {1, 2, 3};
    adm::core::McpHost host;
    host.rip = disks.Host(service.get());
    const nlohmann::json args = {{"path", "c/foo"}, {"replace", true}};
    auto call = [&](uint32_t activeWhenItEnds) {
        disks.active = 1;
        auto r = adm::core::DispatchMcpRipTool("decrunch", args, host);
        EXPECT_TRUE(r && r->contains(adm::core::McpServer::kRetryKey)) << (r ? r->dump() : "");
        disks.active = activeWhenItEnds;
        FinishJobs(*service);
        r = adm::core::DispatchMcpRipTool("decrunch", args, host);
        return r.value_or(nlohmann::json::object());
    };

    auto r = call(2);
    EXPECT_FALSE(r.contains("replaced")) << r.dump();
    EXPECT_NE(r.value("replaceError", std::string()).find("changed"), std::string::npos)
        << r.dump();
    EXPECT_EQ(disks.docs[2]["c/foo"], (Bytes{1, 2, 3}));
    EXPECT_EQ(disks.docs[1]["c/foo"], (Bytes{1, 2, 3}));

    r = call(1);
    EXPECT_EQ(r.value("replaced", std::string()), "c/foo") << r.dump();
    EXPECT_EQ(disks.docs[1]["c/foo"], (Bytes{1, 2, 3, 0xAA, 0xBB}));
    EXPECT_EQ(disks.docs[2]["c/foo"], (Bytes{1, 2, 3}));
}

// ---- the Music & Packers window's memory scan (APP-06) ----------------------------------------

// 512K chip and 512K slow RAM, $0-$C80000 scanned: a find in slow RAM is reported as base +
// offset, so every byte has to sit at its own offset, gaps and all
TEST(MemorySearcherTest, ReadRangeKeepsEveryByteAtItsAddress)
{
    constexpr size_t kCap = 64u * 1024 * 1024;
    Bytes chip(0x80000, 0x11), slow(0x80000, 0x22);
    chip[0x10] = 'M';
    slow[0x20] = 'K';
    MemorySearcher searcher;
    searcher.SetRegions({{slow.data(), 0xC00000, 0x80000, "Slow RAM"},
                         {chip.data(), 0x000000, 0x80000, "Chip RAM"}});

    const auto all = searcher.ReadRange(0, 0xC80000, kCap);
    ASSERT_EQ(all.size(), 0xC80000u);
    EXPECT_EQ(all[0x10], 'M');
    EXPECT_EQ(all[0xC00020], 'K') << "after the gap, at its own address";
    EXPECT_EQ(all[0x80000], 0) << "the gap reads as zero";

    // A range that starts in the gap and ends inside a region
    const auto tail = searcher.ReadRange(0xBFFF00, 0xC00100, kCap);
    ASSERT_EQ(tail.size(), 0x200u);
    EXPECT_EQ(tail[0x100 + 0x20], 'K');
    EXPECT_EQ(tail[0], 0);

    // Nothing mapped, an empty range, and one over the cap (4 GB, never allocated)
    EXPECT_TRUE(searcher.ReadRange(0x200000, 0x300000, kCap).empty());
    EXPECT_TRUE(searcher.ReadRange(0x10, 0x10, kCap).empty());
    EXPECT_TRUE(searcher.ReadRange(0, 0xFFFFFFFF, kCap).empty());
    EXPECT_TRUE(searcher.ReadRange(0, 0xC80000, 0xC7FFFF).empty());
}

// ---- a tool that does not answer --version (APP-14) -------------------------------------------

namespace {

// What Preferences may name instead of the tool: a program that ignores --version and runs on
// (here for about a minute)
std::filesystem::path WriteSleeper(const std::string& stem)
{
    namespace fs = std::filesystem;
#ifdef _WIN32
    const auto path = fs::temp_directory_path() / (stem + ".bat");
    std::ofstream(path, std::ios::binary) << "@ping -n 61 127.0.0.1 >nul\r\n";
#else
    const auto path = fs::temp_directory_path() / stem;
    std::ofstream(path, std::ios::binary) << "#!/bin/sh\nexec sleep 60\n";
    fs::permissions(path, fs::perms::owner_all, fs::perm_options::add);
#endif
    return path;
}

std::string Utf8(const std::filesystem::path& path)
{
    const auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

double SecondsSince(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

TEST(RipToolsTest, LocateGivesUpOnAToolThatDoesNotAnswer)
{
    const auto sleeper = WriteSleeper("peekaboo-rip-sleeper-locate");
    const auto t0 = std::chrono::steady_clock::now();
    const auto info =
        LocateRipTool(RipToolKind::Prowiz, Utf8(sleeper), {}, {}, std::chrono::milliseconds(500));
    const double seconds = SecondsSince(t0);
    std::error_code ec;
    std::filesystem::remove(sleeper, ec);
    EXPECT_FALSE(info.Usable());
    EXPECT_NE(info.problem.find("did not answer --version"), std::string::npos) << info.problem;
    EXPECT_LT(seconds, 5.0);
}

// Closing Peekaboo while the look for the tools waits on such a program
TEST(RipToolsServiceTest, DestructorCancelsLocate)
{
    const auto sleeper = WriteSleeper("peekaboo-rip-sleeper-service");
    auto service = std::make_unique<RipToolsService>();
    RipToolSettings settings;
    settings.xfdPath = Utf8(std::filesystem::temp_directory_path() / "peekaboo-no-such-xfdnative");
    settings.prowizPath = Utf8(sleeper);
    service->Configure(settings, {});
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the child is running
    EXPECT_FALSE(service->GetStatus().located);
    const auto t0 = std::chrono::steady_clock::now();
    service.reset();
    const double seconds = SecondsSince(t0);
    std::error_code ec;
    std::filesystem::remove(sleeper, ec);
    EXPECT_LT(seconds, 2.0);
}

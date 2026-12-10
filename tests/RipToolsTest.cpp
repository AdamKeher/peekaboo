#include "core/RipTools.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#include "core/McpRipTools.h"
#include "core/McpServer.h"
#include "core/McpToolHandler.h"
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

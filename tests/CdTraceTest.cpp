// next-ten #5 (core 1.132.0, patch 1690): the CD command trace, and CD and bus events over MCP.
//
// The text and JSON forms from records built here; the console's CDTRACE against a fake host;
// and a CD32 booting a blank ISO 9660 disc, whose Kickstart asks the drive for its firmware,
// reads the TOC and reads the data track: each command is traced with its stages in order, and
// arrives as a "cd" event. Bus events are checked on every CPU loop in FaultInjectionTest.
#include "core/AmigaEmulator.h"
#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/CdTrace.h"
#include "core/FaultInjection.h"
#include "core/McpCdTraceTools.h"
#include "core/McpToolHandler.h"
#include "core/WaveformTypes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using adm::AmigaEmulator;
using namespace adm::core;
namespace fs = std::filesystem;

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

// The layout the record has in the core (the fork's od-peekaboo/cdtrace.cpp).
static_assert(offsetof(CdTraceRecord, cmd) == 4);
static_assert(offsetof(CdTraceRecord, units) == 8);
static_assert(offsetof(CdTraceRecord, bytes) == 12);
static_assert(offsetof(CdTraceRecord, reply) == 28);
static_assert(offsetof(CdTraceRecord, t) == 48);
static_assert(offsetof(BusEventRecord, access) == 8);
static_assert(offsetof(BusEventRecord, vpos) == 12);
static_assert(offsetof(BusEventRecord, frame) == 16);

CdTraceStamp Stamp(uint64_t cck, uint32_t frame, uint16_t vpos, uint16_t hpos)
{
    CdTraceStamp s;
    s.cck = cck;
    s.frame = frame;
    s.vpos = vpos;
    s.hpos = hpos;
    return s;
}

// A data read of LBA 16 onwards, as cd.device sends it: command $x4, 12 bytes and a checksum.
CdTraceRecord DataRead()
{
    CdTraceRecord r;
    r.seq = 7;
    r.cmd = 0x34;
    r.len = 13;
    const uint8_t bytes[13] = {0x34, 0x00, 0x02, 0x16, 0x00, 0x02, 0x17,
                               0x80, 0x40, 0x00, 0x04, 0x00, 0x00};
    std::copy(bytes, bytes + 13, r.bytes);
    r.replyLen = 3;
    r.reply[0] = 0x34;
    r.reply[1] = 0x02;
    r.reply[2] = 0xC9;
    r.flags = kCdTraceDataRead;
    r.units = 5;
    r.t[kCdAccepted] = Stamp(1'000'000, 100, 40, 20);
    r.t[kCdExecuted] = Stamp(1'000'000 + 3547, 100, 56, 0);     // 1 ms
    r.t[kCdReplied] = Stamp(1'000'000 + 7094, 100, 72, 10);     // 2 ms
    r.t[kCdFirstUnit] = Stamp(1'000'000 + 354690, 106, 50, 30); // 100 ms
    return r;
}

// --- The text and JSON forms ------------------------------------------------------------------

TEST(CdTraceText, NamesACommandByItsLowNibble)
{
    CdTraceRecord r;
    r.cmd = 0x57; // the high nibble is cd.device's counter
    EXPECT_EQ(CdTraceName(r), "info");
    r.cmd = 0x15;
    EXPECT_EQ(CdTraceName(r), "led");
    r.cmd = 0x24;
    EXPECT_EQ(CdTraceName(r), "play");
    r.flags = kCdTraceToc;
    EXPECT_EQ(CdTraceName(r), "toc");
    r.flags = kCdTraceDataRead;
    EXPECT_EQ(CdTraceName(r), "read");
    r.flags = kCdTraceUnknown;
    r.cmd = 0x0c;
    EXPECT_EQ(CdTraceName(r), "unknown $C");
    r.flags = kCdTraceUnsolicited;
    r.cmd = 0x0a;
    EXPECT_EQ(CdTraceName(r), "media status");
    r.cmd = 0x04;
    EXPECT_EQ(CdTraceName(r), "play status");
}

TEST(CdTraceText, TheLineGivesEachStageFromAcceptance)
{
    const std::string line = FormatCdTraceLine(DataRead(), kCckHzPal);
    EXPECT_NE(line.find("read"), std::string::npos) << line;
    EXPECT_NE(line.find("f100"), std::string::npos) << line;
    EXPECT_NE(line.find("[34.00.02.16.00.02.17.80.40.00.04.00.00]"), std::string::npos) << line;
    EXPECT_NE(line.find("exec +1.000ms"), std::string::npos) << line;
    EXPECT_NE(line.find("reply +2.000ms"), std::string::npos) << line;
    EXPECT_NE(line.find("unit +100.000ms"), std::string::npos) << line;
    EXPECT_NE(line.find("-> [34.02.C9]"), std::string::npos) << line;
    EXPECT_NE(line.find("5 sectors"), std::string::npos) << line;
}

TEST(CdTraceText, TheJsonHasTheStampsAndLatencies)
{
    const auto j = CdTraceToJson(DataRead(), kCckHzPal);
    EXPECT_EQ(j["seq"], 7);
    EXPECT_EQ(j["name"], "read");
    EXPECT_EQ(j["command"], "$34");
    EXPECT_EQ(j["reply"], "34.02.C9");
    EXPECT_EQ(j["sectors"], 5);
    EXPECT_EQ(j["flags"], nlohmann::json::array({"dataRead"}));
    EXPECT_EQ(j["accepted"]["frame"], 100);
    EXPECT_EQ(j["accepted"]["vpos"], 40);
    EXPECT_EQ(j["firstUnit"]["frame"], 106);
    EXPECT_NEAR(j["latencyUs"]["executed"].get<double>(), 1000.0, 0.15); // to 0.1 us
    EXPECT_NEAR(j["latencyUs"]["replied"].get<double>(), 2000.0, 0.15);
    EXPECT_NEAR(j["latencyUs"]["firstUnit"].get<double>(), 100000.0, 0.15);

    CdTraceRecord unsolicited;
    unsolicited.seq = 1;
    unsolicited.cmd = 0x0a;
    unsolicited.flags = kCdTraceUnsolicited;
    unsolicited.replyLen = 3;
    unsolicited.reply[0] = 0x0a;
    unsolicited.reply[1] = 0x01;
    unsolicited.reply[2] = 0xF4;
    unsolicited.t[kCdReplied] = Stamp(5000, 2, 10, 10);
    const auto u = CdTraceToJson(unsolicited, kCckHzPal);
    EXPECT_EQ(u["name"], "media status");
    EXPECT_FALSE(u.contains("bytes")) << "nothing was sent for it";
    EXPECT_FALSE(u.contains("accepted"));
    EXPECT_FALSE(u.contains("latencyUs"));
    EXPECT_EQ(u["replied"]["frame"], 2);
}

TEST(CdTraceText, ABusEvent)
{
    BusEventRecord e;
    e.addr = 0x00E80000;
    e.pc = 0x00F80123;
    e.access = kFaultWrite;
    e.size = 2;
    e.injected = 1;
    e.vpos = 100;
    e.hpos = 50;
    const auto j = BusEventToJson(e, 1234);
    EXPECT_EQ(j["frame"], 1234);
    EXPECT_EQ(j["addr"], "$00E80000");
    EXPECT_EQ(j["pc"], "$00F80123");
    EXPECT_EQ(j["access"], "write");
    EXPECT_EQ(j["size"], 2);
    EXPECT_EQ(j["injected"], true);
    EXPECT_EQ(j["beam"]["vpos"], 100);
}

// --- The console ------------------------------------------------------------------------------

TEST(CdTraceConsole, ListsTheNewestAndClears)
{
    ArMemoryAccess mem;
    ArHost host;
    std::vector<CdTraceRecord> trace;
    for (uint32_t i = 1; i <= 30; ++i) {
        CdTraceRecord r = DataRead();
        r.seq = i;
        trace.push_back(r);
    }
    host.cdTrace = [&]() -> std::optional<std::vector<CdTraceRecord>> { return trace; };
    host.clearCdTrace = [&]() { trace.clear(); };
    host.colourClockHz = []() { return kCckHzPal; };
    ArCommandInterpreter interp(&mem, std::move(host));
    std::vector<std::string> out;
    interp.emitLine = [&out](const ArLine& l) { out.push_back(l.text); };
    auto run = [&](const std::string& line) {
        out.clear();
        interp.ExecuteLine(line);
    };

    run("CDTRACE");
    ASSERT_EQ(out.size(), 21u) << "a heading and the newest 20";
    EXPECT_NE(out[1].find("   11 read"), std::string::npos) << out[1];
    EXPECT_NE(out.back().find("   30 read"), std::string::npos) << out.back();
    run("CDTRACE 3");
    ASSERT_EQ(out.size(), 4u);
    EXPECT_NE(out[1].find("   28 read"), std::string::npos) << out[1];
    run("CDTRACE 0");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_NE(out[0].find("1 to 64"), std::string::npos) << out[0];
    run("CDTRACE CLEAR");
    EXPECT_TRUE(trace.empty());
    run("CDTRACE");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_NE(out[0].find("No CD commands traced"), std::string::npos) << out[0];
}

TEST(CdTraceConsole, SaysSoOnACoreWithoutTheTrace)
{
    ArMemoryAccess mem;
    ArHost host;
    host.cdTrace = []() -> std::optional<std::vector<CdTraceRecord>> { return std::nullopt; };
    host.clearCdTrace = []() {};
    ArCommandInterpreter interp(&mem, std::move(host));
    std::string all;
    interp.emitLine = [&all](const ArLine& l) { all += l.text + "\n"; };
    interp.ExecuteLine("CDTRACE");
    EXPECT_NE(all.find("the loaded core has no CD trace"), std::string::npos) << all;
    EXPECT_EQ(all.find("PuAE"), std::string::npos) << all;
}

// --- A CD32 -------------------------------------------------------------------------------------

struct Cd32
{
    std::unique_ptr<AmigaEmulator> emulator;
    fs::path folder;
    std::string skip;
    ~Cd32()
    {
        if (emulator)
            emulator->UnloadCore();
        std::error_code ec;
        if (!folder.empty())
            fs::remove_all(folder, ec);
    }
};

// A CD32 with a data disc of nothing in its drive: sixteen empty sectors, then an ISO 9660
// descriptor set. Not bootable: the Kickstart reads it, finds no CD32.TM and waits.
std::unique_ptr<Cd32> BootCd32WithABlankDisc(const char* folderName)
{
    auto boot = std::make_unique<Cd32>();
    const auto systemDirectory = fs::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!fs::is_regular_file(corePath)) {
        boot->skip = "the bundled core is not in emulation/";
        return boot;
    }
    if (!fs::is_regular_file(systemDirectory / "kick40060.CD32") ||
        !fs::is_regular_file(systemDirectory / "kick40060.CD32.ext")) {
        boot->skip = "the CD32 ROMs are not in emulation/";
        return boot;
    }
    std::error_code ec;
    boot->folder = fs::temp_directory_path() / folderName;
    fs::remove_all(boot->folder, ec);
    fs::create_directories(boot->folder, ec);
    const auto iso = boot->folder / "blank.iso";
    {
        std::vector<char> image(2048 * 40, 0);
        const char pvd[7] = {'\x01', 'C', 'D', '0', '0', '1', '\x01'};
        std::copy(pvd, pvd + 7, image.begin() + 2048 * 16);
        const char end[7] = {'\xFF', 'C', 'D', '0', '0', '1', '\x01'};
        std::copy(end, end + 7, image.begin() + 2048 * 17);
        std::ofstream(iso, std::ios::binary).write(image.data(), image.size());
    }
    auto emulator = std::make_unique<AmigaEmulator>(); // ~5 MB: not on the stack
    emulator->SetMuted(true);                          // a machine start opens a playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::CD32) ||
        !emulator->LoadCore(corePath.string())) {
        boot->skip = "the core would not load";
        return boot;
    }
    if (!emulator->HasCdTrace()) {
        boot->skip = "the bundled core has no CD trace (1.132.0)";
        return boot;
    }
    EmulatorLaunchProfile profile = emulator->CreateLaunchProfile();
    profile.modelId = "CD32";
    profile.cdImage = iso;
    std::string error;
    if (!emulator->StartHostMountProfile(profile, error)) {
        boot->skip = "the CD32 would not start: " + error;
        return boot;
    }
    boot->emulator = std::move(emulator);
    return boot;
}

bool HasDataReadWithSectors(const std::vector<CdTraceRecord>& trace)
{
    return std::any_of(trace.begin(), trace.end(), [](const CdTraceRecord& r) {
        return (r.flags & kCdTraceDataRead) && r.units > 0;
    });
}

// Runs until the trace holds a data read that delivered sectors, up to `frames` frames.
std::vector<CdTraceRecord> RunUntilADataRead(AmigaEmulator& emulator, int frames,
                                             McpToolHandler* handler = nullptr)
{
    std::vector<CdTraceRecord> trace;
    for (int i = 0; i < frames; i += 10) {
        for (int j = 0; j < 10; ++j)
            emulator.StepOneFrame(false);
        if (handler)
            handler->Tick();
        trace = emulator.GetCdTrace();
        if (HasDataReadWithSectors(trace))
            break;
    }
    return trace;
}

TEST(CdTraceCd32, ABootTracesTheDriveCommandsWithTheirStages)
{
    auto boot = BootCd32WithABlankDisc("adm-cdtrace-boot");
    if (!boot->emulator)
        GTEST_SKIP() << boot->skip;
    AmigaEmulator& emu = *boot->emulator;
    const auto trace = RunUntilADataRead(emu, 3000);
    ASSERT_FALSE(trace.empty()) << "the Kickstart sent the drive nothing";

    std::string listing;
    for (const auto& r : trace)
        listing += FormatCdTraceLine(r, kCckHzPal) + "\n";
    SCOPED_TRACE(listing);

    // cd.device asks the drive who it is; the reply carries the firmware string.
    const auto info = std::find_if(trace.begin(), trace.end(), [](const CdTraceRecord& r) {
        return !(r.flags & kCdTraceUnsolicited) && (r.cmd & 0x0f) == 7;
    });
    ASSERT_NE(info, trace.end()) << "no info command";
    EXPECT_GE(info->replyLen, 3) << "no firmware reply";

    // The data track is read, and its sectors counted.
    const auto read = std::find_if(trace.begin(), trace.end(), [](const CdTraceRecord& r) {
        return (r.flags & kCdTraceDataRead) && r.units > 0;
    });
    ASSERT_NE(read, trace.end()) << "no data read delivered a sector";
    EXPECT_EQ(read->cmd & 0x0f, 4);
    EXPECT_EQ(read->len, 13) << "12 bytes and the checksum";

    bool sawStatus = false;
    uint64_t lastAccepted = 0;
    for (const auto& r : trace) {
        EXPECT_FALSE(r.flags & kCdTraceChecksum) << "seq " << r.seq;
        if (r.flags & kCdTraceUnsolicited) {
            sawStatus |= r.cmd == 0x0a;
            EXPECT_FALSE(r.t[kCdAccepted].Set()) << "seq " << r.seq;
            continue;
        }
        // Each stage after the one before, and the commands in the order they came.
        ASSERT_TRUE(r.t[kCdAccepted].Set()) << "seq " << r.seq;
        EXPECT_GT(r.t[kCdAccepted].cck, lastAccepted) << "seq " << r.seq;
        lastAccepted = r.t[kCdAccepted].cck;
        if (r.t[kCdExecuted].Set())
            EXPECT_GE(r.t[kCdExecuted].cck, r.t[kCdAccepted].cck) << "seq " << r.seq;
        if (r.t[kCdReplied].Set()) {
            ASSERT_TRUE(r.t[kCdExecuted].Set()) << "replied but never run: seq " << r.seq;
            EXPECT_GE(r.t[kCdReplied].cck, r.t[kCdExecuted].cck) << "seq " << r.seq;
            EXPECT_GE(r.t[kCdReplied].frame, r.t[kCdAccepted].frame) << "seq " << r.seq;
        }
        if (r.t[kCdFirstUnit].Set()) {
            EXPECT_TRUE(r.flags & kCdTraceDataRead) << "seq " << r.seq;
            EXPECT_GE(r.t[kCdFirstUnit].cck, r.t[kCdExecuted].cck) << "seq " << r.seq;
        }
    }
    EXPECT_TRUE(sawStatus) << "a CD32 started with a disc reports its media status unasked";
    EXPECT_TRUE(read->t[kCdFirstUnit].Set());

    emu.ClearCdTrace();
    EXPECT_TRUE(emu.GetCdTrace().empty());
}

TEST(CdTraceCd32, GetCdTraceAndCdEventsOverMcp)
{
    auto boot = BootCd32WithABlankDisc("adm-cdtrace-mcp");
    if (!boot->emulator)
        GTEST_SKIP() << boot->skip;
    AmigaEmulator& emu = *boot->emulator;
    McpHost host;
    host.appVersion = "test";
    host.emulator = [&emu]() { return &emu; };
    host.isRunning = []() { return true; };
    host.isPaused = []() { return false; };
    McpToolHandler handler(std::move(host));

    const auto sub = handler.Handle("subscribe_events", {{"kinds", {"cd", "bus"}}});
    ASSERT_FALSE(sub.contains("error")) << sub.dump();
    EXPECT_EQ(sub["kinds"], nlohmann::json::array({"cd", "bus"}));
    EXPECT_FALSE(sub.contains("noteCdBus")) << sub.dump();
    ASSERT_TRUE(emu.IsCdTapOn());

    const auto trace = RunUntilADataRead(emu, 3000, &handler);
    ASSERT_TRUE(HasDataReadWithSectors(trace)) << "no data read";
    for (int i = 0; i < 20; ++i) // a later command, or the read's first sector, lets it out
        emu.StepOneFrame(false);
    handler.Tick();

    const auto polled = handler.Handle("poll_events", {{"since", 0}, {"max", 1000}});
    ASSERT_FALSE(polled.contains("error")) << polled.dump();
    int cdEvents = 0, reads = 0, bus = 0;
    for (const auto& e : polled["events"]) {
        if (e["kind"] == "cd") {
            ++cdEvents;
            EXPECT_TRUE(e.contains("frame")) << e.dump();
            EXPECT_TRUE(e.contains("replied")) << "an event before its reply: " << e.dump();
            if (e["name"] == "read" && e.contains("firstUnit"))
                ++reads;
        } else if (e["kind"] == "bus") {
            ++bus;
        }
    }
    EXPECT_GE(cdEvents, 3) << polled.dump();
    EXPECT_GE(reads, 1) << "no read event with its first sector: " << polled.dump();
    EXPECT_EQ(bus, 0) << "a CD32 booting gives no bus errors: " << polled.dump();

    // Each record once: the same seq never comes twice.
    std::vector<int> seqs;
    for (const auto& e : polled["events"])
        if (e["kind"] == "cd")
            seqs.push_back(e["seq"].get<int>());
    std::sort(seqs.begin(), seqs.end());
    EXPECT_EQ(std::adjacent_find(seqs.begin(), seqs.end()), seqs.end()) << polled.dump();

    auto r = handler.Handle("get_cd_trace", {{"count", 2}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(r["records"].size(), 2u);
    EXPECT_DOUBLE_EQ(r["clockHz"].get<double>(), kCckHzPal);
    r = handler.Handle("get_cd_trace", {{"clear", true}});
    EXPECT_GE(r["records"].size(), 3u);
    EXPECT_EQ(r["cleared"], true);
    r = handler.Handle("get_cd_trace", nlohmann::json::object());
    EXPECT_TRUE(r["records"].empty()) << r.dump();
    EXPECT_TRUE(r.contains("note"));
    r = handler.Handle("get_cd_trace", {{"count", 0}});
    EXPECT_TRUE(r.contains("error"));

    handler.Handle("subscribe_events", {{"kinds", nlohmann::json::array()}});
}

TEST(CdTraceMcp, SaysSoWithNoEmulator)
{
    McpHost host;
    host.emulator = []() -> AmigaEmulator* { return nullptr; };
    const auto r = DispatchMcpCdTraceTool("get_cd_trace", nlohmann::json::object(), host);
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->contains("error"));
    EXPECT_FALSE(DispatchMcpCdTraceTool("list_faults", nlohmann::json::object(), host));
}

} // namespace

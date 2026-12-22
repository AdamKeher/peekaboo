#include "core/AmigaEmulator.h"
#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/McpToolHandler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

// Core 1.135.0: PCMCIA cards put in and taken out of an A1200's slot while it runs, checked
// where the Amiga sees them: the card's attribute memory (its CIS) at $A00000 and an SRAM card's
// common memory at $600000. The A1200 without Fast RAM, because the 8 MB Zorro II board of the
// usual preset covers $600000, on the real machine too (that case has its own test).
//
// The WinUAE core's gayle.cpp accessor block does what PuAE's 1720 patch did.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

using Kind = adm::AmigaEmulator::PcmciaCardKind;

#define PCMCIA_TEST(name) TEST(PcmciaHotInsert, name)

constexpr uint32_t kCommon = 0x600000;    // an SRAM card's memory
constexpr uint32_t kAttribute = 0xA00000; // every card's CIS
constexpr int kCistplDevice = 0x01;       // the first tuple of the CIS Gayle's cards carry

void RunFrames(adm::AmigaEmulator& emu, int frames)
{
    for (int i = 0; i < frames; ++i)
        emu.StepOneFrame(false);
}

// Booted as far as Kickstart's insert-disk picture, with card.resource up.
std::unique_ptr<adm::AmigaEmulator> Boot(adm::AmigaModel model)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    auto corePath = systemDirectory / kCoreName;
    if (const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE"); env && *env)
        corePath = std::filesystem::u8path(env);
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(model))
        return nullptr;
    if (!emulator->LoadCore(corePath.string()))
        return nullptr;
    if (!emulator->HasPcmciaControl())
        return nullptr;
    if (!emulator->StartEmpty())
        return nullptr;
    RunFrames(*emulator, 250);
    return emulator;
}

// A byte as the Amiga reads it, through the debugger's memory dump; -1 where it shows none
// (nothing readable is mapped there).
int ReadByte(const adm::AmigaEmulator& emu, uint32_t address)
{
    std::string out;
    char cmd[32];
    std::snprintf(cmd, sizeof(cmd), "m %x 1", address);
    if (!emu.ExecuteDebugCommand(cmd, out))
        return -1;
    // "00600000 1234 5678 ..." - the first word after the address.
    std::istringstream in(out);
    std::string addr, word;
    if (!(in >> addr >> word) || word.size() != 4 || word == "****")
        return -1;
    return static_cast<int>(std::strtoul(word.substr(0, 2).c_str(), nullptr, 16));
}

void WriteByte(const adm::AmigaEmulator& emu, uint32_t address, int value)
{
    std::string out;
    char cmd[40];
    std::snprintf(cmd, sizeof(cmd), "W %x %x", address, value);
    emu.ExecuteDebugCommand(cmd, out);
}

std::filesystem::path Scratch(const char* name)
{
    const auto dir = std::filesystem::temp_directory_path() / "adm-pcmcia";
    std::filesystem::create_directories(dir);
    return dir / name;
}

void WriteImage(const std::filesystem::path& path, size_t size, const std::string& head)
{
    std::vector<char> bytes(size, 0);
    std::copy(head.begin(), head.end(), bytes.begin());
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::vector<unsigned char> ReadFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

uint32_t ReadLong(const adm::AmigaEmulator& emu, uint32_t address)
{
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4; ++i)
        v = (v << 8) | static_cast<uint32_t>(ReadByte(emu, address + i) & 0xff);
    return v;
}

struct ExecMemory
{
    uint32_t lower, upper;
    int attributes;
};

// exec's MemList (ExecBase+322): each MemHeader's bounds and MEMF_ attributes.
std::vector<ExecMemory> ExecMemoryList(const adm::AmigaEmulator& emu)
{
    std::vector<ExecMemory> list;
    const uint32_t exec = ReadLong(emu, 4);
    uint32_t node = ReadLong(emu, exec + 322);
    for (int i = 0; i < 16 && node && ReadLong(emu, node); ++i) {
        list.push_back({ReadLong(emu, node + 20), ReadLong(emu, node + 24),
                        (ReadByte(emu, node + 14) << 8) | ReadByte(emu, node + 15)});
        node = ReadLong(emu, node);
    }
    return list;
}

bool HasCardMemory(const std::vector<ExecMemory>& list, uint32_t upper)
{
    return std::any_of(list.begin(), list.end(), [&](const ExecMemory& m) {
        return m.lower >= kCommon && m.lower < kCommon + 0x1000 && m.upper == upper &&
               (m.attributes & 4) != 0; // MEMF_FAST
    });
}

#define BOOT_OR_SKIP(emu, model)                                                                   \
    auto emu = Boot(model);                                                                        \
    if (!emu)                                                                                      \
    GTEST_SKIP() << "no core, or no Kickstart for the model, under emulation/"

} // namespace

PCMCIA_TEST(AnA500HasNoSlot)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A500);
    EXPECT_FALSE(emu->GetPcmciaStatus().hasSlot);
    const auto image = Scratch("noslot.sram");
    WriteImage(image, 64 * 1024, "X");
    std::string error;
    EXPECT_FALSE(emu->InsertPcmciaCard(Kind::Sram, image, false, error));
    EXPECT_NE(error.find("no PCMCIA slot"), std::string::npos) << error;
    EXPECT_FALSE(emu->EjectPcmciaCard(error));
}

PCMCIA_TEST(AnSramCardGoesInAndItsWritesComeOutWithIt)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    auto st = emu->GetPcmciaStatus();
    ASSERT_TRUE(st.hasSlot);
    EXPECT_EQ(st.kind, Kind::None);
    EXPECT_EQ(ReadByte(*emu, kAttribute), -1);

    const auto image = Scratch("card.sram");
    WriteImage(image, 512 * 1024, "PKBOOCARD");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, image, false, error)) << error;
    EXPECT_TRUE(emu->GetPcmciaStatus().insertPending);
    RunFrames(*emu, 2);

    st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::Sram);
    EXPECT_FALSE(st.insertPending);
    EXPECT_FALSE(st.readOnly);
    EXPECT_FALSE(st.lastInsertFailed);
    EXPECT_FALSE(st.memoryHidden);
    EXPECT_EQ(st.image, image);
    EXPECT_EQ(ReadByte(*emu, kAttribute), kCistplDevice);
    EXPECT_EQ(ReadByte(*emu, kCommon), 'P');
    EXPECT_EQ(ReadByte(*emu, kCommon + 4), 'O');

    // What the Amiga writes on the card is in the image once the card is out, and the image
    // is closed then: the host can delete it.
    WriteByte(*emu, kCommon + 0x10, 0xA5);
    EXPECT_EQ(ReadByte(*emu, kCommon + 0x10), 0xA5);
    ASSERT_TRUE(emu->EjectPcmciaCard(error)) << error;
    EXPECT_TRUE(emu->GetPcmciaStatus().ejectPending);
    RunFrames(*emu, 2);
    st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::None);
    EXPECT_TRUE(st.image.empty());
    EXPECT_EQ(ReadByte(*emu, kAttribute), -1);
    EXPECT_EQ(ReadByte(*emu, kCommon), -1);
    const auto bytes = ReadFile(image);
    ASSERT_EQ(bytes.size(), 512u * 1024u);
    EXPECT_EQ(bytes[0x10], 0xA5);
    EXPECT_EQ(bytes[0], 'P');
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::remove(image, ec)) << ec.message();
}

PCMCIA_TEST(AWriteProtectedCardKeepsItsImage)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    const auto image = Scratch("protected.sram");
    WriteImage(image, 256 * 1024, "RO");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, image, true, error)) << error;
    RunFrames(*emu, 2);
    EXPECT_TRUE(emu->GetPcmciaStatus().readOnly);
    WriteByte(*emu, kCommon + 0x10, 0x5A);
    EXPECT_EQ(ReadByte(*emu, kCommon + 0x10), 0);
    ASSERT_TRUE(emu->EjectPcmciaCard(error)) << error;
    RunFrames(*emu, 2);
    EXPECT_EQ(ReadFile(image).at(0x10), 0);
}

PCMCIA_TEST(ACompactFlashCardGoesInAndComesOut)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    const auto image = Scratch("card.hdf");
    WriteImage(image, 2 * 1024 * 1024, "");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::CompactFlash, image, false, error)) << error;
    RunFrames(*emu, 2);
    auto st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::CompactFlash);
    EXPECT_EQ(st.image, image);
    EXPECT_NE(ReadByte(*emu, kAttribute), -1); // its CIS
    ASSERT_TRUE(emu->EjectPcmciaCard(error)) << error;
    RunFrames(*emu, 2);
    EXPECT_EQ(emu->GetPcmciaStatus().kind, Kind::None);
    EXPECT_EQ(ReadByte(*emu, kAttribute), -1);
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::remove(image, ec)) << ec.message();
}

PCMCIA_TEST(ASwapLeavesTheSlotEmptyForASecond)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    const auto sram = Scratch("swap.sram");
    const auto cf = Scratch("swap.hdf");
    WriteImage(sram, 64 * 1024, "S");
    WriteImage(cf, 1024 * 1024, "");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, sram, false, error)) << error;
    RunFrames(*emu, 2);
    ASSERT_EQ(emu->GetPcmciaStatus().kind, Kind::Sram);

    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::CompactFlash, cf, false, error)) << error;
    RunFrames(*emu, 2);
    auto st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::None);
    EXPECT_TRUE(st.insertPending);
    RunFrames(*emu, 55);
    st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::CompactFlash);
    EXPECT_FALSE(st.insertPending);
    EXPECT_EQ(st.image, cf);
}

PCMCIA_TEST(ACardStaysInAcrossAReset)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    const auto image = Scratch("reset.sram");
    WriteImage(image, 128 * 1024, "RESET");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, image, false, error)) << error;
    RunFrames(*emu, 2);
    ASSERT_EQ(emu->GetPcmciaStatus().kind, Kind::Sram);

    ASSERT_TRUE(emu->Reset());
    RunFrames(*emu, 250);
    const auto st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::Sram);
    EXPECT_EQ(st.image, image);
    EXPECT_EQ(ReadByte(*emu, kAttribute), kCistplDevice);
    EXPECT_EQ(ReadByte(*emu, kCommon), 'R');
}

PCMCIA_TEST(ACardStaysInAcrossAColdBoot)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    const auto image = Scratch("cold.sram");
    WriteImage(image, 128 * 1024, "COLD");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, image, false, error)) << error;
    RunFrames(*emu, 2);
    emu->HardReset(); // the machine rebuilt from scratch, the core still loaded
    RunFrames(*emu, 250);
    const auto st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::Sram);
    EXPECT_EQ(st.image, image);
    EXPECT_EQ(ReadByte(*emu, kAttribute), kCistplDevice);
}

PCMCIA_TEST(EightMegabytesOfFastRamHideAnSramCard)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200); // 8 MB of Zorro II Fast RAM at $200000
    const auto image = Scratch("hidden.sram");
    WriteImage(image, 64 * 1024, "H");
    std::string error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, image, false, error)) << error;
    RunFrames(*emu, 2);
    const auto st = emu->GetPcmciaStatus();
    EXPECT_EQ(st.kind, Kind::Sram);
    EXPECT_TRUE(st.memoryHidden);
    EXPECT_EQ(ReadByte(*emu, kAttribute), kCistplDevice); // the card is there all the same
}

PCMCIA_TEST(AnImageThatIsNotACardIsRefused)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    std::string error;
    EXPECT_FALSE(emu->InsertPcmciaCard(Kind::Sram, Scratch("missing.sram"), false, error));
    EXPECT_NE(error.find("no such file"), std::string::npos) << error;

    const auto empty = Scratch("empty.sram");
    WriteImage(empty, 0, "");
    EXPECT_FALSE(emu->InsertPcmciaCard(Kind::Sram, empty, false, error));
    EXPECT_NE(error.find("empty"), std::string::npos) << error;

    const auto big = Scratch("big.sram");
    WriteImage(big, 5 * 1024 * 1024, "");
    EXPECT_FALSE(emu->InsertPcmciaCard(Kind::Sram, big, false, error));
    EXPECT_NE(error.find("4 MB"), std::string::npos) << error;
    std::filesystem::remove(big);

    EXPECT_FALSE(emu->InsertPcmciaCard(Kind::Other, empty, false, error));
    EXPECT_EQ(emu->GetPcmciaStatus().kind, Kind::None);
}

TEST(PcmciaHotInsert, ABlankSramCardIsZeros)
{
    const auto image = Scratch("blank.sram");
    std::string error;
    ASSERT_TRUE(adm::AmigaEmulator::CreateBlankSramCard(image, 1024 * 1024, error)) << error;
    const auto bytes = ReadFile(image);
    ASSERT_EQ(bytes.size(), 1024u * 1024u);
    EXPECT_EQ(std::count(bytes.begin(), bytes.end(), 0), static_cast<long>(bytes.size()));
    EXPECT_FALSE(adm::AmigaEmulator::CreateBlankSramCard(image, 5 * 1024 * 1024, error));
}

// Kickstart, finding a blank SRAM card in the slot as it starts, adds it as Fast RAM - and sets
// Gayle to reset the machine when that card comes out, so taking it out reboots without it.
PCMCIA_TEST(KickstartTakesABlankCardAsFastRamAndRebootsWhenItGoes)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    EXPECT_FALSE(HasCardMemory(ExecMemoryList(*emu), kCommon + 0x100000));
    const auto image = Scratch("ram.sram");
    std::string error;
    ASSERT_TRUE(adm::AmigaEmulator::CreateBlankSramCard(image, 1024 * 1024, error)) << error;
    ASSERT_TRUE(emu->InsertPcmciaCard(Kind::Sram, image, false, error)) << error;
    RunFrames(*emu, 2);
    ASSERT_TRUE(emu->Reset());
    RunFrames(*emu, 300);
    EXPECT_TRUE(HasCardMemory(ExecMemoryList(*emu), kCommon + 0x100000))
        << "Kickstart did not add the card's megabyte";

    ASSERT_TRUE(emu->EjectPcmciaCard(error)) << error;
    RunFrames(*emu, 300);
    EXPECT_EQ(emu->GetPcmciaStatus().kind, Kind::None);
    EXPECT_FALSE(HasCardMemory(ExecMemoryList(*emu), kCommon + 0x100000))
        << "the machine still lists the card's memory";
}

// --- The console and MCP -----------------------------------------------------------------------

TEST(PcmciaConsole, ShowsTheSlotAndPassesTheCardOn)
{
    using adm::core::PcmciaCardKind;
    adm::core::ArMemoryAccess mem;
    adm::core::ArHost host;
    adm::core::PcmciaStatus slot;
    slot.hasSlot = true;
    PcmciaCardKind gotKind = PcmciaCardKind::None;
    std::string gotPath;
    bool gotReadOnly = false;
    host.pcmciaStatus = [&]() { return slot; };
    host.pcmciaInsert = [&](PcmciaCardKind kind, const std::string& path, bool readOnly,
                            std::string&) {
        gotKind = kind;
        gotPath = path;
        gotReadOnly = readOnly;
        return true;
    };
    host.pcmciaEject = [&](std::string& error) {
        error = "this machine has no PCMCIA slot";
        return false;
    };
    adm::core::ArCommandInterpreter interp(&mem, std::move(host));
    std::vector<std::string> out;
    interp.emitLine = [&out](const adm::core::ArLine& l) { out.push_back(l.text); };
    auto run = [&](const std::string& line) {
        out.clear();
        interp.ExecuteLine(line);
    };

    run("PCMCIA");
    ASSERT_EQ(out.size(), 3u);
    EXPECT_NE(out[0].find("none"), std::string::npos) << out[0];
    EXPECT_NE(out[2].find("empty"), std::string::npos) << out[2];

    run("PCMCIA CF \"C:/cards/my card.hdf\" RO");
    EXPECT_EQ(gotKind, PcmciaCardKind::CompactFlash);
    EXPECT_EQ(gotPath, "C:/cards/my card.hdf");
    EXPECT_TRUE(gotReadOnly);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_NE(out[0].find("CompactFlash card going in"), std::string::npos) << out[0];

    slot.kind = PcmciaCardKind::Sram;
    slot.image = "card.sram";
    slot.memoryHidden = true;
    run("PCMCIA");
    ASSERT_EQ(out.size(), 4u);
    EXPECT_NE(out[0].find("SRAM"), std::string::npos) << out[0];
    EXPECT_NE(out[1].find("card.sram"), std::string::npos) << out[1];
    EXPECT_NE(out[3].find("hides"), std::string::npos) << out[3];

    run("PCMCIA EJECT");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_NE(out[0].find("no PCMCIA slot"), std::string::npos) << out[0];
    run("PCMCIA DISK x");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_NE(out[0].find("Usage"), std::string::npos) << out[0];
}

TEST(PcmciaMcp, InsertsANewCardAndReportsTheSlot)
{
    BOOT_OR_SKIP(emu, adm::AmigaModel::A1200OG);
    adm::core::McpHost host;
    host.appVersion = "test";
    adm::AmigaEmulator* raw = emu.get();
    host.emulator = [raw]() { return raw; };
    host.isRunning = []() { return true; };
    host.isPaused = []() { return false; };
    adm::core::McpToolHandler handler(std::move(host));

    auto r = handler.Handle("pcmcia", {});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(r["hasSlot"], true);
    EXPECT_EQ(r["card"], "none");

    const auto image = Scratch("mcp.sram");
    std::filesystem::remove(image);
    const auto u8 = image.u8string();
    r = handler.Handle("pcmcia", {{"action", "insert"},
                                  {"path", std::string(u8.begin(), u8.end())},
                                  {"createBytes", 262144}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(r["insertPending"], true);
    EXPECT_EQ(std::filesystem::file_size(image), 262144u);
    RunFrames(*emu, 2);
    r = handler.Handle("pcmcia", {{"action", "status"}});
    EXPECT_EQ(r["card"], "SRAM") << r.dump();
    EXPECT_EQ(r["memoryHidden"], false);
    EXPECT_EQ(r["readOnly"], false);

    r = handler.Handle("pcmcia", {{"action", "insert"}, {"kind", "zip"}, {"path", "x"}});
    EXPECT_TRUE(r.contains("error")) << r.dump();
    r = handler.Handle("pcmcia", {{"action", "eject"}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    RunFrames(*emu, 2);
    EXPECT_EQ(handler.Handle("pcmcia", {})["card"], "none");
}

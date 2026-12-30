#include "core/AmigaEmulator.h"
#include "core/KickstartRoms.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

#ifdef _WIN32
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

uint32_t Crc32(const std::string& data)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char c : data) {
        crc ^= c;
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void Put16(std::string& out, uint32_t v)
{
    out.push_back(char(v & 0xFF));
    out.push_back(char((v >> 8) & 0xFF));
}

void Put32(std::string& out, uint32_t v)
{
    Put16(out, v & 0xFFFF);
    Put16(out, v >> 16);
}

// A .zip holding one file, stored (not compressed).
std::string StoredZip(const std::string& name, const std::string& data)
{
    const uint32_t crc = Crc32(data);
    const auto size = static_cast<uint32_t>(data.size());
    std::string zip;
    Put32(zip, 0x04034b50); // local file header
    Put16(zip, 10);
    Put16(zip, 0);
    Put16(zip, 0); // stored
    Put16(zip, 0);
    Put16(zip, 0x21); // 1 Jan 1980
    Put32(zip, crc);
    Put32(zip, size);
    Put32(zip, size);
    Put16(zip, static_cast<uint32_t>(name.size()));
    Put16(zip, 0);
    zip += name;
    zip += data;
    const auto central = static_cast<uint32_t>(zip.size());
    Put32(zip, 0x02014b50); // central directory
    Put16(zip, 20);
    Put16(zip, 10);
    Put16(zip, 0);
    Put16(zip, 0);
    Put16(zip, 0);
    Put16(zip, 0x21);
    Put32(zip, crc);
    Put32(zip, size);
    Put32(zip, size);
    Put16(zip, static_cast<uint32_t>(name.size()));
    Put16(zip, 0);
    Put16(zip, 0);
    Put16(zip, 0);
    Put16(zip, 0);
    Put32(zip, 0);
    Put32(zip, 0); // the local header's offset
    zip += name;
    const auto centralSize = static_cast<uint32_t>(zip.size()) - central;
    Put32(zip, 0x06054b50); // end of central directory
    Put16(zip, 0);
    Put16(zip, 0);
    Put16(zip, 1);
    Put16(zip, 1);
    Put32(zip, centralSize);
    Put32(zip, central);
    Put16(zip, 0);
    return zip;
}

void WriteFile(const std::filesystem::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string ReadFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

} // namespace

// Group 9: ROM identification, archive extraction, WHDLoad and the live-drive lists are services
// (no PkcCore, any thread), reached through the loaded library's table. Each through the host's
// call, with no machine built - as the ROM scan does it.
TEST(ServicesLive, TheServicesAnswerWithNoMachine)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(systemDirectory.string());

    // No library: nothing, and the lists fall back to the host's own.
    EXPECT_FALSE(emu.HasRomIdentification());
    EXPECT_FALSE(emu.HasArchiveExtraction());
    EXPECT_FALSE(emu.HasWhdloadSupport());
    EXPECT_EQ(emu.GetBridgeDriverList(), adm::AmigaEmulator::GetKnownBridgeDriverList());

    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath.string()));
    ASSERT_FALSE(emu.IsGameLoaded());
    ASSERT_TRUE(emu.HasRomIdentification());
    ASSERT_TRUE(emu.HasArchiveExtraction());
    ASSERT_TRUE(emu.HasWhdloadSupport());

    const auto scratch = std::filesystem::temp_directory_path() /
                         ("peekaboo-services-" +
                          std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
    std::filesystem::remove_all(scratch);
    std::filesystem::create_directories(scratch);

    // identify_rom: Kickstart 1.3 (34.5) is in the database; a file of zeros isn't; a missing
    // file can't be read.
    const auto kick13 = systemDirectory / "kick34005.A500";
    if (std::filesystem::is_regular_file(kick13)) {
        adm::core::RomIdentity id;
        EXPECT_EQ(emu.IdentifyRom(kick13, {}, id), 1);
        EXPECT_FALSE(id.name.empty());
        EXPECT_EQ(id.romVersion, 34);
        EXPECT_EQ(id.romRevision, 5);
        EXPECT_EQ(id.size, 262144u);
        EXPECT_NE(id.crc32, 0u);
        EXPECT_FALSE(id.encrypted);
    }
    WriteFile(scratch / "zeros.rom", std::string(2048, '\0'));
    adm::core::RomIdentity unknown;
    EXPECT_EQ(emu.IdentifyRom(scratch / "zeros.rom", {}, unknown), 0);
    EXPECT_TRUE(unknown.name.empty());
    EXPECT_EQ(unknown.size, 2048u);
    adm::core::RomIdentity missing;
    EXPECT_EQ(emu.IdentifyRom(scratch / "no-such.rom", {}, missing), -1);

    // extract_archive, from another thread: a .zip's file lands in the folder; a file that isn't
    // an archive is refused.
    WriteFile(scratch / "one.zip", StoredZip("hello.txt", "peekaboo services\n"));
    bool extracted = false;
    std::thread worker(
        [&] { extracted = emu.ExtractArchive(scratch / "one.zip", scratch / "out"); });
    worker.join();
    EXPECT_TRUE(extracted);
    EXPECT_EQ(ReadFile(scratch / "out" / "hello.txt"), "peekaboo services\n");
    EXPECT_FALSE(emu.ExtractArchive(scratch / "zeros.rom", scratch / "out2"));

    // list_archive and extract_archive_limit (core 2.0.6, December review EMU-05), from another
    // thread too: the file and its bytes, unpacking nothing; nothing written over the budget, and
    // the core's reason given; the file written within it.
    std::vector<adm::pkc::ArchiveFile> files;
    bool listed = false;
    bool overBudget = true;
    bool withinBudget = false;
    std::string why;
    std::thread second([&] {
        listed = emu.ListArchive(scratch / "one.zip", files);
        overBudget = emu.ExtractArchiveLimited(scratch / "one.zip", scratch / "small", 17, &why);
        withinBudget = emu.ExtractArchiveLimited(scratch / "one.zip", scratch / "fits", 18);
    });
    second.join();
    ASSERT_TRUE(listed);
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].path, "hello.txt");
    EXPECT_EQ(files[0].bytes, 18u);
    EXPECT_FALSE(overBudget);
    EXPECT_NE(why.find("more than the 17 allowed"), std::string::npos) << why;
    EXPECT_FALSE(std::filesystem::exists(scratch / "small" / "hello.txt"));
    EXPECT_TRUE(withinBudget);
    EXPECT_EQ(ReadFile(scratch / "fits" / "hello.txt"), "peekaboo services\n");
    EXPECT_FALSE(emu.ListArchive(scratch / "zeros.rom", files));
    EXPECT_TRUE(files.empty());

    // The WHDLoad install (the host's own, F29): into the core's save folder, and says where.
    adm::AmigaEmulator::WhdloadPayload payload;
    std::string error;
    const bool prepared = emu.PrepareWhdloadPayload(false, false, 0, 0, payload, error);
    EXPECT_EQ(payload.whdloadDirectory.filename(), "WHDLoad") << error;
    EXPECT_EQ(std::filesystem::weakly_canonical(payload.whdloadDirectory.parent_path()),
              std::filesystem::weakly_canonical(emu.GetSaveDirectory()));
    if (prepared)
        EXPECT_TRUE(std::filesystem::is_directory(payload.whdloadDirectory));
    else
        EXPECT_NE(error.find("WHDLoad"), std::string::npos) << error;

    // The live-drive lists: the drivers the core has compiled in, in index order, and the
    // serial ports (whatever this machine has, none empty).
    EXPECT_EQ(emu.GetBridgeDriverList(), adm::AmigaEmulator::GetKnownBridgeDriverList());
    for (const auto& port : emu.EnumBridgeComPorts())
        EXPECT_FALSE(port.empty());

    emu.UnloadCore();
    EXPECT_FALSE(emu.HasRomIdentification());
    EXPECT_FALSE(emu.ExtractArchive(scratch / "one.zip", scratch / "out3"));
    EXPECT_FALSE(emu.ListArchive(scratch / "one.zip", files));
    EXPECT_FALSE(emu.ExtractArchiveLimited(scratch / "one.zip", scratch / "out4", 1024));
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
}

// The cleanup after group 9: the fork check (VerifyCore) and the version probe (ProbeVersion)
// load a library and ask the adapter about it, which alone resolves its symbols.
TEST(ServicesLive, TheForkCheckAsksTheAdapter)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    std::string error;
    EXPECT_TRUE(adm::AmigaEmulator::VerifyCore(corePath.string(), error)) << error;
    EXPECT_TRUE(error.empty()) << error;
    const std::string version = adm::AmigaEmulator::ProbeVersion(corePath.string());
    EXPECT_FALSE(version.empty());

    // The version a loaded core reports is the one probed.
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator->LoadCore(corePath.string()));
    EXPECT_EQ(emulator->GetCoreVersion(), version);
    emulator->UnloadCore();

    EXPECT_FALSE(
        adm::AmigaEmulator::VerifyCore((systemDirectory / "no-such-core").string(), error));
    EXPECT_TRUE(
        adm::AmigaEmulator::ProbeVersion((systemDirectory / "no-such-core").string()).empty());
#ifdef _WIN32
    // A library that isn't a core: the export it lacks is named.
    error.clear();
    EXPECT_FALSE(adm::AmigaEmulator::VerifyCore("kernel32.dll", error));
    EXPECT_NE(error.find("peekaboo_core_get_api"), std::string::npos) << error;
    EXPECT_TRUE(adm::AmigaEmulator::ProbeVersion("kernel32.dll").empty());
#endif
}

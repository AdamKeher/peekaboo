#include "core/AmigaEmulator.h"
#include "core/UaeAssembler.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

#ifdef _WIN32
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

} // namespace

// F18: assemble's outcomes through the host call - the words, a line that doesn't parse
// (PKC_E_PARSE), one too long (PKC_E_ARGUMENT) and words past the caller's buffer
// (PKC_E_BUFFER) - and the AR console's messages for them, which must not change.
TEST(AssembleLive, TheThreeOutcomesAndTheConsolesMessages)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath.string()));
    ASSERT_TRUE(emulator->HasAssembler());

    adm::core::UaeAssembler console(
        [&](const std::string& src, uint32_t addr, uint16_t* words, int maxWords) {
            return emulator->Assemble(src, addr, words, maxWords);
        });
    std::vector<uint8_t> bytes;
    std::string err;

    // No machine yet: unavailable.
    uint16_t words[16] = {};
    EXPECT_EQ(emulator->Assemble("nop", 0x1000, words, 16), -2);
    EXPECT_FALSE(console.AssembleOne("nop", 0x1000, bytes, err));
    EXPECT_EQ(err, "ASSEMBLER UNAVAILABLE");

    ASSERT_TRUE(emulator->StartEmpty());
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);

    // The words.
    ASSERT_EQ(emulator->Assemble("move.l d0,d1", 0x1000, words, 16), 1);
    EXPECT_EQ(words[0], 0x2200);
    ASSERT_EQ(emulator->Assemble("move.l #$12345678,d0", 0x1000, words, 16), 3);
    EXPECT_EQ(words[0], 0x203C);
    EXPECT_EQ(words[1], 0x1234);
    EXPECT_EQ(words[2], 0x5678);
    ASSERT_TRUE(console.AssembleOne("nop", 0x1000, bytes, err)) << err;
    EXPECT_EQ(bytes, (std::vector<uint8_t>{0x4E, 0x71}));

    // Words past the buffer: the ones that fit and the whole count, as the core always gave.
    uint16_t one[2] = {0, 0xBEEF};
    EXPECT_EQ(emulator->Assemble("move.l #$12345678,d0", 0x1000, one, 1), 3);
    EXPECT_EQ(one[0], 0x203C);
    EXPECT_EQ(one[1], 0xBEEF) << "nothing written past the buffer";

    // A line that doesn't parse.
    EXPECT_EQ(emulator->Assemble("frobnicate d0", 0x1000, words, 16), 0);
    EXPECT_FALSE(console.AssembleOne("frobnicate d0", 0x1000, bytes, err));
    EXPECT_EQ(err, "SYNTAX ERROR");

    // A line too long to take (m68k_asm refuses more than 100 characters).
    const std::string tooLong = "nop" + std::string(120, ' ');
    EXPECT_EQ(emulator->Assemble(tooLong, 0x1000, words, 16), -1);
    EXPECT_FALSE(console.AssembleOne(tooLong, 0x1000, bytes, err));
    EXPECT_EQ(err, "LINE TOO LONG");

    emulator->UnloadCore();
    EXPECT_FALSE(emulator->HasAssembler());
}

#include "core/SymbolAttach.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

// A program a disk's own loader placed has no seglist; attach_symbols finds its code by the bytes
// the loader cannot change. Checked on the validation program's real ELF.
namespace {

std::vector<uint8_t> ValidationElf()
{
    for (const char* p : {"tests/amiga_validation/fixtures/peekaboo_validation.elf",
                          "../tests/amiga_validation/fixtures/peekaboo_validation.elf",
                          "../../tests/amiga_validation/fixtures/peekaboo_validation.elf"}) {
        std::ifstream in(p, std::ios::binary);
        if (in)
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    return {};
}

TEST(SymbolAttach, FindsTheCodeWhereverTheLoaderPutIt)
{
    const auto elf = ValidationElf();
    if (elf.empty())
        GTEST_SKIP() << "peekaboo_validation.elf not found";
    std::vector<adm::core::ElfSectionBytes> sections;
    std::string error;
    ASSERT_TRUE(adm::core::ReadElfSectionBytes(elf, sections, error)) << error;
    const adm::core::ElfSectionBytes* text = nullptr;
    for (const auto& s : sections)
        if (s.exec && !s.bss)
            text = &s;
    ASSERT_NE(text, nullptr);

    // Relocated as a loader would: every relocation site rewritten, the rest as linked.
    std::vector<uint8_t> chip(0x80000, 0);
    constexpr uint32_t kAt = 0x00012340;
    for (size_t i = 0; i < text->bytes.size(); ++i)
        chip[kAt + i] =
            text->relocated[i] ? static_cast<uint8_t>(text->bytes[i] ^ 0x5A) : text->bytes[i];
    std::vector<adm::core::MemorySpan> memory{{0, chip.data(), static_cast<uint32_t>(chip.size())}};
    auto hits = adm::core::FindSectionImage(*text, memory);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0], kAt);

    // A second copy makes it ambiguous rather than a guess.
    std::copy(chip.begin() + kAt, chip.begin() + kAt + text->bytes.size(), chip.begin() + 0x40000);
    hits = adm::core::FindSectionImage(*text, memory);
    EXPECT_EQ(hits.size(), 2u);
}

TEST(SymbolAttach, RefusesAFileThatIsNotAnElf)
{
    std::vector<adm::core::ElfSectionBytes> sections;
    std::string error;
    const std::vector<uint8_t> junk(64, 0);
    EXPECT_FALSE(adm::core::ReadElfSectionBytes(junk, sections, error));
    EXPECT_FALSE(error.empty());
}

} // namespace

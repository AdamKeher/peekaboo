#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../src/core/SizeProfile.h"

using adm::core::BuildSizeProfile;
using adm::core::SizeProfileSpeedscope;
using adm::core::SizeProfileToJson;

namespace {

void Append32(std::vector<uint8_t>& b, uint32_t v)
{
    b.push_back(static_cast<uint8_t>(v >> 24));
    b.push_back(static_cast<uint8_t>(v >> 16));
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v));
}

void Symbol(std::vector<uint8_t>& b, const char (&name)[5], uint32_t value)
{
    Append32(b, 1); // one long of name
    b.insert(b.end(), name, name + 4);
    Append32(b, value);
}

// CODE of 6 longs: "init" @0, "main" @8, "loop" @16 (to the end). DATA of 2 longs, no
// symbols. BSS of 16 longs.
std::vector<uint8_t> HunkExe()
{
    std::vector<uint8_t> b;
    Append32(b, 0x3F3); // HUNK_HEADER
    Append32(b, 0);
    Append32(b, 3);
    Append32(b, 0);
    Append32(b, 2);
    Append32(b, 6);
    Append32(b, 2);
    Append32(b, 16);
    Append32(b, 0x3E9); // HUNK_CODE
    Append32(b, 6);
    for (int i = 0; i < 6; ++i)
        Append32(b, 0x4E714E71);
    Append32(b, 0x3F0); // HUNK_SYMBOL
    Symbol(b, "main", 8);
    Symbol(b, "init", 0);
    Symbol(b, "loop", 16);
    Append32(b, 0);
    Append32(b, 0x3F2); // HUNK_END
    Append32(b, 0x3EA); // HUNK_DATA
    Append32(b, 2);
    Append32(b, 1);
    Append32(b, 2);
    Append32(b, 0x3F2);
    Append32(b, 0x3EB); // HUNK_BSS
    Append32(b, 16);
    Append32(b, 0x3F2);
    return b;
}

// An ELF32 of either byte order: .text (code, $20 bytes at $0), .data ($8 at $20), .bss ($40 at
// $28, no bytes in the file) and an allocated section whose name offset is past the name table,
// where .text's bytes follow it.
std::vector<uint8_t> Elf(bool bigEndian)
{
    std::vector<uint8_t> f(52, 0);
    auto put16 = [&](size_t at, uint16_t v) {
        f[at + (bigEndian ? 0 : 1)] = static_cast<uint8_t>(v >> 8);
        f[at + (bigEndian ? 1 : 0)] = static_cast<uint8_t>(v);
    };
    auto put32 = [&](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i)
            f[at + (bigEndian ? i : 3 - i)] = static_cast<uint8_t>(v >> (24 - 8 * i));
    };
    const uint8_t ident[] = {0x7f, 'E', 'L', 'F', 1, static_cast<uint8_t>(bigEndian ? 2 : 1), 1};
    std::copy(std::begin(ident), std::end(ident), f.begin());

    const char names[] = "\0.text\0.data\0.bss\0.shstrtab"; // .text 1, .data 7, .bss 13, 18
    const size_t namesOff = f.size();
    f.insert(f.end(), names, names + sizeof(names));
    const size_t textOff = f.size();
    f.resize(textOff + 0x20, 0x4E);
    const size_t dataOff = f.size();
    f.resize(dataOff + 8, 0);

    constexpr uint16_t kShNum = 6;
    const size_t shoff = f.size();
    f.resize(shoff + kShNum * 40, 0);
    put32(0x20, static_cast<uint32_t>(shoff));
    put16(0x2E, 40);
    put16(0x30, kShNum);
    put16(0x32, 4);
    auto section = [&](int i, uint32_t name, uint32_t type, uint32_t flags, uint32_t addr,
                       size_t off, uint32_t size) {
        const size_t h = shoff + static_cast<size_t>(i) * 40;
        put32(h + 0, name);
        put32(h + 4, type);
        put32(h + 8, flags);
        put32(h + 12, addr);
        put32(h + 16, static_cast<uint32_t>(off));
        put32(h + 20, size);
    };
    section(1, 1, 1, 0x6, 0x00, textOff, 0x20);   // PROGBITS, ALLOC|EXECINSTR
    section(2, 7, 1, 0x3, 0x20, dataOff, 8);      // PROGBITS, WRITE|ALLOC
    section(3, 13, 8, 0x3, 0x28, f.size(), 0x40); // NOBITS, past the end of the file
    section(4, 18, 3, 0, 0, namesOff, sizeof(names));
    section(5, sizeof(names) + 4, 1, 0x2, 0x68, dataOff, 4); // its name would be .text's bytes
    return f;
}

} // namespace

TEST(SizeProfile, AHunkExecutableBySymbol)
{
    std::string error;
    const auto p = BuildSizeProfile(HunkExe(), error);
    ASSERT_TRUE(p) << error;
    EXPECT_EQ(p->format, "hunk");
    ASSERT_EQ(p->sections.size(), 3u);
    EXPECT_EQ(p->sections[0].kind, "code");
    EXPECT_EQ(p->sections[0].size, 24u);
    EXPECT_EQ(p->sections[1].kind, "data");
    EXPECT_EQ(p->sections[2].kind, "bss");
    EXPECT_EQ(p->sections[2].size, 64u);

    // A hunk symbol has no size: each runs to the next one, the last to the hunk's end.
    auto find = [&](const std::string& name, const std::string& section) {
        for (const auto& s : p->symbols)
            if (s.name == name && s.section == section)
                return s;
        return adm::core::SizeSymbol{};
    };
    EXPECT_EQ(find("init", "hunk 0").size, 8u);
    EXPECT_EQ(find("main", "hunk 0").size, 8u);
    EXPECT_EQ(find("loop", "hunk 0").size, 8u);
    EXPECT_TRUE(find("loop", "hunk 0").estimated);
    // What no symbol covers still adds up.
    EXPECT_EQ(find("(no symbol)", "hunk 1").size, 8u);
    EXPECT_EQ(find("(no symbol)", "hunk 2").size, 64u);
    EXPECT_EQ(find("(no symbol)", "hunk 0").size, 0u); // all of the code is named

    const auto j = SizeProfileToJson(*p, 10);
    EXPECT_EQ(j["total"], 24 + 8 + 64);
    EXPECT_EQ(j["code"], 24);
    EXPECT_EQ(j["data"], 8);
    EXPECT_EQ(j["bss"], 64);
    EXPECT_EQ(j["symbolCount"], 3);
    EXPECT_EQ(j["sections"][1]["noSymbol"], 8);
}

TEST(SizeProfile, TheSpeedscopeWeightsAreTheBytes)
{
    std::string error;
    const auto p = BuildSizeProfile(HunkExe(), error);
    ASSERT_TRUE(p) << error;
    const auto doc = nlohmann::json::parse(SizeProfileSpeedscope(*p, "test"));
    const auto& prof = doc["profiles"][0];
    EXPECT_EQ(prof["type"], "sampled");
    EXPECT_EQ(prof["unit"], "bytes");
    uint64_t sum = 0;
    for (const auto& w : prof["weights"])
        sum += w.get<uint64_t>();
    EXPECT_EQ(sum, 96u);
    EXPECT_EQ(prof["endValue"], 96);
    ASSERT_EQ(prof["samples"].size(), prof["weights"].size());
    // Each stack is section > symbol (no file without a line table).
    const auto& frames = doc["shared"]["frames"];
    const auto& first = prof["samples"][0];
    ASSERT_EQ(first.size(), 2u);
    EXPECT_EQ(frames[first[0].get<size_t>()]["name"], "hunk 2"); // the largest row first
}

TEST(SizeProfile, AnElfOfEitherByteOrderBySection)
{
    for (bool bigEndian : {true, false}) {
        std::string error;
        const auto p = BuildSizeProfile(Elf(bigEndian), error);
        ASSERT_TRUE(p) << error;
        EXPECT_EQ(p->format, "elf");
        ASSERT_EQ(p->sections.size(), 4u);
        EXPECT_EQ(p->sections[0].name, ".text");
        EXPECT_EQ(p->sections[0].kind, "code");
        EXPECT_EQ(p->sections[0].size, 0x20u);
        EXPECT_EQ(p->sections[1].name, ".data");
        EXPECT_EQ(p->sections[1].kind, "data");
        EXPECT_EQ(p->sections[1].address, 0x20u);
        EXPECT_EQ(p->sections[2].name, ".bss");
        EXPECT_EQ(p->sections[2].kind, "bss");
        EXPECT_EQ(p->sections[2].size, 0x40u);
        // A name is read inside the name table only, not on into the bytes after it.
        EXPECT_EQ(p->sections[3].name, "");
        EXPECT_EQ(p->sections[3].size, 4u);
    }
}

TEST(SizeProfile, AnElfWhoseSectionHeadersRunPastTheEndIsRefused)
{
    auto elf = Elf(true);
    elf.resize(elf.size() - 1);
    std::string error;
    EXPECT_FALSE(BuildSizeProfile(elf, error));
    EXPECT_NE(error.find("section headers"), std::string::npos) << error;
}

TEST(SizeProfile, TheFixtureElfBySymbolAndFile)
{
    std::vector<uint8_t> bytes;
    for (const char* candidate : {"tests/images/a.elf", "../tests/images/a.elf",
                                  "../../tests/images/a.elf", "../../../tests/images/a.elf"}) {
        std::ifstream f(candidate, std::ios::binary);
        if (f) {
            bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            break;
        }
    }
    if (bytes.empty())
        GTEST_SKIP() << "tests/images/a.elf fixture not found";
    std::string error;
    const auto p = BuildSizeProfile(bytes, error);
    ASSERT_TRUE(p) << error;
    EXPECT_EQ(p->format, "elf");
    bool code = false;
    for (const auto& s : p->sections)
        code = code || (s.kind == "code" && !s.name.empty());
    EXPECT_TRUE(code);
    size_t named = 0, withFile = 0;
    for (const auto& s : p->symbols) {
        named += s.name != "(no symbol)";
        withFile += !s.file.empty();
    }
    EXPECT_GT(named, 50u);
    EXPECT_GT(withFile, 10u);
}

TEST(SizeProfile, RefusesWhatIsNotAProgram)
{
    std::string error;
    EXPECT_FALSE(BuildSizeProfile({'D', 'O', 'S', 0, 1, 2, 3, 4}, error));
    EXPECT_FALSE(error.empty());
}

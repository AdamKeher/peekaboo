#include <gtest/gtest.h>

#include <cstdint>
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

TEST(SizeProfile, RefusesWhatIsNotAProgram)
{
    std::string error;
    EXPECT_FALSE(BuildSizeProfile({'D', 'O', 'S', 0, 1, 2, 3, 4}, error));
    EXPECT_FALSE(error.empty());
}

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

#include "../src/core/JsonRead.h"

namespace jr = adm::core::jsonread;
using nlohmann::json;

TEST(JsonReadTest, ReadsMatchingTypes)
{
    const json j = json::parse(R"({"i": 7, "u": 9, "neg": -3, "d": 1.5, "s": "x", "b": true})");
    EXPECT_EQ(jr::ReadOr(j, "i", 0), 7);
    EXPECT_EQ(jr::ReadOr(j, "u", 0u), 9u);
    EXPECT_EQ(jr::ReadOr(j, "neg", 0), -3);
    EXPECT_DOUBLE_EQ(jr::ReadOr(j, "d", 0.0), 1.5);
    EXPECT_DOUBLE_EQ(jr::ReadOr(j, "i", 0.0), 7.0);
    EXPECT_EQ(jr::ReadOr(j, "s", ""), "x");
    EXPECT_TRUE(jr::ReadOr(j, "b", false));
}

TEST(JsonReadTest, WrongTypesGiveTheDefault)
{
    const json j =
        json::parse(R"({"i": "7", "n": null, "d": 1.5, "s": 3, "b": 1, "arr": [1], "o": {}})");
    EXPECT_EQ(jr::ReadOr(j, "i", 4), 4);
    EXPECT_EQ(jr::ReadOr(j, "n", 4), 4);
    EXPECT_EQ(jr::ReadOr(j, "d", 4), 4); // a float is not an integer
    EXPECT_EQ(jr::ReadOr(j, "s", "def"), "def");
    EXPECT_FALSE(jr::ReadOr(j, "b", false));
    EXPECT_EQ(jr::ReadOr(j, "arr", 4), 4);
    EXPECT_EQ(jr::ReadOr(j, "o", 4), 4);
    EXPECT_EQ(jr::ReadOr(j, "missing", 4), 4);
}

TEST(JsonReadTest, NonObjectGivesTheDefault)
{
    EXPECT_EQ(jr::ReadOr(json::array({1, 2}), "x", 5), 5);
    EXPECT_EQ(jr::ReadOr(json(nullptr), "x", 5), 5);
    EXPECT_EQ(jr::ReadOr(json("text"), "x", 5), 5);
}

TEST(JsonReadTest, RangeIsCheckedForNarrowTypes)
{
    const json j = json::parse(R"({"big": 70000, "neg": -1, "huge": 99999999999})");
    EXPECT_EQ(jr::ReadOr<uint16_t>(j, "big", 3), 3);
    EXPECT_EQ(jr::ReadOr<uint32_t>(j, "neg", 3u), 3u);
    EXPECT_EQ(jr::ReadOr(j, "huge", 3), 3);
    EXPECT_EQ(jr::ReadOr<int64_t>(j, "huge", 3), 99999999999LL);
    EXPECT_EQ(jr::ReadOr<uint8_t>(j, "neg", 2), 2);
}

TEST(JsonReadTest, ReadIfLeavesOutAloneOnMismatch)
{
    const json j = json::parse(R"({"a": 1, "b": "no"})");
    int out = 9;
    EXPECT_FALSE(jr::ReadIf(j, "b", out));
    EXPECT_EQ(out, 9);
    EXPECT_TRUE(jr::ReadIf(j, "a", out));
    EXPECT_EQ(out, 1);
}

TEST(JsonReadTest, WorksWithOrderedJson)
{
    const nlohmann::ordered_json j = nlohmann::ordered_json::parse(R"({"exocet": "1"})");
    EXPECT_EQ(jr::ReadOr(j, "exocet", 0), 0);
}

// DBG-A2: outside JSON (.peek sidecars, .exocet packs, breakpoint and KPrintF rules,
// user_prefs.json, GitHub's release answer) is read through jsonread, or with get<T>() after an
// is_*() check. nlohmann's value() and an unchecked get<T>() throw on a type mismatch, and these
// files' readers run where nothing catches it. A heuristic over the source: value( with an argument
// is always flagged; get< passes only with an is_ test on its own line or one of the three before.
// ApplicationDebugServers.cpp is left out: its value() reads are of the MCP handler's own answers.
TEST(JsonReadLint, OutsideJsonReadersUseNoThrowingAccessors)
{
    namespace fs = std::filesystem;
    fs::path core = fs::path(__FILE__).parent_path().parent_path() / "src" / "core";
    for (const char* up : {"../../src/core", "../src/core", "src/core"})
        if (!fs::exists(core / "JsonRead.h") && fs::exists(fs::path(up) / "JsonRead.h"))
            core = up;
    ASSERT_TRUE(fs::exists(core / "JsonRead.h")) << "no source tree at " << core;

    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(core)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("Application", 0) == 0 && entry.path().extension() == ".cpp" &&
            name != "ApplicationDebugServers.cpp")
            files.push_back(entry.path());
    }
    for (const char* name : {"BreakpointModel.cpp", "ExocetPack.cpp", "KprintfBreakpoints.cpp",
                             "UpdateChecker.cpp", "UserPreferences.h"})
        files.push_back(core / name);
    ASSERT_GE(files.size(), 6u);

    const std::regex value(R"((\.|->)value\(\s*[^)\s])");
    const std::regex get(R"((\.|->)get<)");
    const std::regex comment(R"(^\s*//)");
    for (const auto& file : files) {
        std::ifstream in(file);
        ASSERT_TRUE(in.is_open()) << file;
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);)
            lines.push_back(line);
        for (size_t i = 0; i < lines.size(); ++i) {
            if (std::regex_search(lines[i], comment))
                continue;
            EXPECT_FALSE(std::regex_search(lines[i], value))
                << file.filename().string() << ":" << i + 1 << ": " << lines[i];
            if (!std::regex_search(lines[i], get))
                continue;
            bool checked = false;
            for (size_t back = 0; back <= 3 && back <= i && !checked; ++back)
                checked = lines[i - back].find("is_") != std::string::npos;
            EXPECT_TRUE(checked) << file.filename().string() << ":" << i + 1 << ": " << lines[i];
        }
    }
}

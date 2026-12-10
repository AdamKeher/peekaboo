#include <gtest/gtest.h>

#include "core/CodeLocation.h"
#include "core/DebugLines.h"
#include "core/SourceDebugContext.h"

#include <algorithm>
#include <filesystem>

using adm::core::CodeLocation;
using adm::core::DebugLines;
using adm::core::LooksLikeCodeLocation;
using adm::core::ProgramSymbol;
using adm::core::ResolveCodeLocation;
using adm::core::SourceDebugContext;

namespace {

std::string FindFixture()
{
    for (const char* c :
         {"tests/images/a.elf", "../tests/images/a.elf", "../../tests/images/a.elf"})
        if (std::filesystem::exists(c))
            return c;
    return {};
}

std::vector<ProgramSymbol> Symbols()
{
    ProgramSymbol main;
    main.name = "main";
    main.address = 0x20000;
    ProgramSymbol later;
    later.name = "later";
    later.link = 0x40;
    return {main, later};
}

} // namespace

TEST(CodeLocationTest, TellsLocationsFromNumbers)
{
    EXPECT_TRUE(LooksLikeCodeLocation("main"));
    EXPECT_TRUE(LooksLikeCodeLocation("_start"));
    EXPECT_TRUE(LooksLikeCodeLocation("draw.c:12"));
    EXPECT_TRUE(LooksLikeCodeLocation("add")); // a symbol and hex both: the caller tries both
    EXPECT_FALSE(LooksLikeCodeLocation("$20000"));
    EXPECT_FALSE(LooksLikeCodeLocation("0x20000"));
    EXPECT_FALSE(LooksLikeCodeLocation("20000"));
    EXPECT_FALSE(LooksLikeCodeLocation(""));
}

TEST(CodeLocationTest, SymbolsAndOffsets)
{
    SourceDebugContext ctx;
    auto loc = ResolveCodeLocation("main", ctx, Symbols());
    ASSERT_TRUE(loc.ok) << loc.error;
    EXPECT_EQ(loc.addresses, (std::vector<uint32_t>{0x20000}));

    loc = ResolveCodeLocation("main+0x10", ctx, Symbols());
    ASSERT_TRUE(loc.ok) << loc.error;
    EXPECT_EQ(loc.addresses, (std::vector<uint32_t>{0x20010}));
    EXPECT_EQ(loc.description, "main+$10");
    loc = ResolveCodeLocation("main + $10", ctx, Symbols());
    EXPECT_EQ(loc.addresses, (std::vector<uint32_t>{0x20010}));
    loc = ResolveCodeLocation("main+16", ctx, Symbols());
    EXPECT_EQ(loc.addresses, (std::vector<uint32_t>{0x20010}));

    loc = ResolveCodeLocation("later", ctx, Symbols());
    EXPECT_FALSE(loc.ok);
    EXPECT_NE(loc.error.find("not placed"), std::string::npos) << loc.error;
    loc = ResolveCodeLocation("missing", ctx, Symbols());
    EXPECT_FALSE(loc.ok);
    EXPECT_NE(loc.error.find("no symbol named \"missing\""), std::string::npos) << loc.error;
    loc = ResolveCodeLocation("main+zz", ctx, Symbols());
    EXPECT_FALSE(loc.ok);
}

TEST(CodeLocationTest, SourceLinesComeToRuntimeAddresses)
{
    const std::string fixture = FindFixture();
    ASSERT_FALSE(fixture.empty());
    DebugLines lines;
    ASSERT_TRUE(lines.LoadFromElf(fixture));
    SourceDebugContext ctx;
    ctx.lines = &lines;

    // Known from readelf: system.c:30 starts at link $2498.
    auto loc = ResolveCodeLocation("system.c:30", ctx, {});
    EXPECT_FALSE(loc.ok);
    EXPECT_NE(loc.error.find("not placed"), std::string::npos) << loc.error;

    ctx.segments = {{0x00C00000, 0x100000}};
    loc = ResolveCodeLocation("system.c:30", ctx, {});
    ASSERT_TRUE(loc.ok) << loc.error;
    EXPECT_NE(std::find(loc.addresses.begin(), loc.addresses.end(), 0x00C02498u),
              loc.addresses.end());
    EXPECT_TRUE(std::is_sorted(loc.addresses.begin(), loc.addresses.end()));
    EXPECT_EQ(loc.description.rfind("system.c:30", 0), 0u) << loc.description;

    loc = ResolveCodeLocation("nowhere.c:10", ctx, {});
    EXPECT_FALSE(loc.ok);
    EXPECT_NE(loc.error.find("no file matching"), std::string::npos) << loc.error;

    loc = ResolveCodeLocation("system.c:x", ctx, {});
    EXPECT_FALSE(loc.ok);

    SourceDebugContext none;
    loc = ResolveCodeLocation("system.c:30", none, {});
    EXPECT_FALSE(loc.ok);
    EXPECT_NE(loc.error.find("no line table"), std::string::npos) << loc.error;
}

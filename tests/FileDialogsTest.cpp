#include <gtest/gtest.h>

#include <set>
#include <string>
#include <string_view>

#include "core/FileDialogs.h"

using namespace adm::core;

// Linux without a D-Bus session bus: NFD_Init fails, and any NFD call after that hands libdbus
// a null connection, which aborts the process. So without a successful init no dialog may reach
// NFD: each answers NFD_ERROR at once, and NfdError() says why. This process never calls
// NfdInit, which is that state.
TEST(FileDialogs, WithoutAnInitEveryDialogAnswersAnErrorWithoutCallingNfd)
{
    ASSERT_FALSE(NfdAvailable());
    nfd_detail::g_initError = "no session bus (test)";

    nfdchar_t* path = nullptr;
    const nfdpathset_t* paths = nullptr;
    nfdfilteritem_t filter[1] = {{"Disk image", "adf"}};
    EXPECT_EQ(NfdOpenDialog(&path, filter, 1, nullptr), NFD_ERROR);
    EXPECT_EQ(NfdOpenDialogMultiple(&paths, filter, 1, nullptr), NFD_ERROR);
    EXPECT_EQ(NfdSaveDialog(&path, filter, 1, nullptr, "disk.adf"), NFD_ERROR);
    EXPECT_EQ(NfdPickFolder(&path, nullptr), NFD_ERROR);
    EXPECT_EQ(path, nullptr);
    EXPECT_EQ(paths, nullptr);
    EXPECT_STREQ(NfdError(), "no session bus (test)");

    NfdQuit(); // no NFD_Quit after a failed init either
    EXPECT_FALSE(NfdAvailable());
}

namespace {
std::set<std::string> Extensions(std::string_view spec)
{
    std::set<std::string> out;
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t comma = std::min(spec.find(',', start), spec.size());
        out.emplace(spec.substr(start, comma - start));
        start = comma + 1;
    }
    return out;
}
} // namespace

// File > Open preselects its first filter, so that one has to let through every file the other
// filters name, and nothing they don't.
TEST(FileDialogs, TheOpenDialogsFirstFilterIsEveryOtherFilterAtOnce)
{
    ASSERT_GE(kOpenDocumentFilterCount, 2u);
    const auto all = Extensions(kOpenDocumentFilters[0].spec);
    std::set<std::string> union_;
    for (nfdfiltersize_t i = 1; i < kOpenDocumentFilterCount; ++i) {
        for (const auto& ext : Extensions(kOpenDocumentFilters[i].spec)) {
            EXPECT_FALSE(ext.empty()) << kOpenDocumentFilters[i].name;
            EXPECT_EQ(ext.find('.'), std::string::npos) << ext; // NFD adds the "*."
            union_.insert(ext);
        }
    }
    EXPECT_EQ(all, union_);
}

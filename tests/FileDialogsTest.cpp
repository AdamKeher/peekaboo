#include <gtest/gtest.h>

#include <string>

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

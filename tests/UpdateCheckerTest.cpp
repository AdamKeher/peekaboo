#include <gtest/gtest.h>

#include "core/UpdateChecker.h"

using adm::core::UpdateChecker;

TEST(UpdateCheckerTest, ComparesVersionsNumerically)
{
    EXPECT_GT(UpdateChecker::CompareVersions("0.9.10", "0.9.9"), 0);
    EXPECT_LT(UpdateChecker::CompareVersions("0.9.2", "0.9.3"), 0);
    EXPECT_GT(UpdateChecker::CompareVersions("1.0.0", "0.99.99"), 0);
    EXPECT_EQ(UpdateChecker::CompareVersions("0.9.2", "0.9.2"), 0);
}

TEST(UpdateCheckerTest, IgnoresLeadingVMissingPartsAndSuffixes)
{
    EXPECT_EQ(UpdateChecker::CompareVersions("v0.9.2", "0.9.2"), 0);
    EXPECT_EQ(UpdateChecker::CompareVersions("0.9", "0.9.0"), 0);
    EXPECT_EQ(UpdateChecker::CompareVersions("0.9.3-rc1", "0.9.3"), 0);
    EXPECT_EQ(UpdateChecker::CompareVersions("0.9.3+1eb4cd57", "0.9.3"), 0);
}

TEST(UpdateCheckerTest, ParsesTheLatestReleaseAnswer)
{
    const std::string body = R"({"tag_name":"v0.9.3","name":"Peekaboo 0.9.3",
        "html_url":"https://github.com/AdamKeher/peekaboo/releases/tag/v0.9.3","draft":false})";
    UpdateChecker::LatestRelease latest;
    std::string error;
    ASSERT_TRUE(UpdateChecker::ParseLatestRelease(body, latest, error)) << error;
    EXPECT_EQ(latest.version, "0.9.3");
    EXPECT_EQ(latest.url, "https://github.com/AdamKeher/peekaboo/releases/tag/v0.9.3");
}

TEST(UpdateCheckerTest, RejectsAnswersWithoutAVersionTag)
{
    UpdateChecker::LatestRelease latest;
    std::string error;
    EXPECT_FALSE(UpdateChecker::ParseLatestRelease("not json", latest, error));
    EXPECT_FALSE(error.empty());
    error.clear();
    EXPECT_FALSE(UpdateChecker::ParseLatestRelease(R"({"message":"Not Found"})", latest, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(UpdateChecker::ParseLatestRelease(R"({"tag_name":"nightly"})", latest, error));
}

// EMU-06: value() threw on these, on the update check's worker thread (std::terminate)
TEST(UpdateCheckerTest, RejectsATagThatIsNotAString)
{
    UpdateChecker::LatestRelease latest;
    std::string error;
    EXPECT_FALSE(UpdateChecker::ParseLatestRelease(R"({"tag_name":1})", latest, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(UpdateChecker::ParseLatestRelease(R"({"tag_name":null})", latest, error));
    ASSERT_TRUE(
        UpdateChecker::ParseLatestRelease(R"({"tag_name":"v1.0.0","html_url":7})", latest, error));
    EXPECT_EQ(latest.url, "https://github.com/AdamKeher/peekaboo/releases/latest");
}

TEST(UpdateCheckerTest, ParsedReleaseWithoutPageFallsBackToLatest)
{
    UpdateChecker::LatestRelease latest;
    std::string error;
    ASSERT_TRUE(UpdateChecker::ParseLatestRelease(R"({"tag_name":"0.9.4"})", latest, error));
    EXPECT_EQ(latest.version, "0.9.4");
    EXPECT_EQ(latest.url, "https://github.com/AdamKeher/peekaboo/releases/latest");
}

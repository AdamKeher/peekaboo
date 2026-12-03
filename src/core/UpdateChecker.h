#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace adm::core {

/// Asks GitHub for the newest published release and compares it with this build's version.
///
/// Downloads come from the GitHub release page only, so that is the one place to ask. The
/// request carries nothing about the user: a fixed User-Agent and the public API URL.
class UpdateChecker
{
public:
    enum class State {
        Idle,
        Checking,
        UpToDate,
        UpdateAvailable,
        Failed,
    };

    struct Result
    {
        State state = State::Idle;
        std::string latestVersion; // "0.9.3", without the tag's leading v
        std::string releaseUrl;    // the release's page on GitHub
        std::string error;         // why a check failed, for the dialog
    };

    struct LatestRelease
    {
        std::string version;
        std::string url;
    };

    UpdateChecker() = default;
    ~UpdateChecker();
    UpdateChecker(const UpdateChecker&) = delete;
    UpdateChecker& operator=(const UpdateChecker&) = delete;

    /// Start a check in the background. Ignored while one is already running.
    void Start(std::string currentVersion);

    Result GetResult() const;

    /// Parse the body of GET /repos/{owner}/{repo}/releases/latest. False, with outError
    /// set, when it has no usable tag.
    static bool ParseLatestRelease(const std::string& json, LatestRelease& out,
                                   std::string& outError);

    /// Compare dotted numeric versions ("0.9.10" > "0.9.9"); a leading v is ignored, missing
    /// parts count as 0 and anything after a '-' or '+' is ignored. <0, 0 or >0.
    static int CompareVersions(std::string_view a, std::string_view b);

private:
    void Run(std::string currentVersion);

    mutable std::mutex m_mutex;
    Result m_result;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
};

} // namespace adm::core

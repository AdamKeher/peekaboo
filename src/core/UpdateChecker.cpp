#include "UpdateChecker.h"

#include <cpr/cpr.h>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <vector>

#include "Constants.h"
#include "JsonRead.h"
#include "Logger.h"

namespace adm::core {

namespace {

constexpr const char* kLatestReleaseApi =
    "https://api.github.com/repos/AdamKeher/peekaboo/releases/latest";

std::vector<unsigned long> VersionParts(std::string_view v)
{
    if (!v.empty() && (v.front() == 'v' || v.front() == 'V'))
        v.remove_prefix(1);
    const size_t suffix = v.find_first_of("-+");
    if (suffix != std::string_view::npos)
        v = v.substr(0, suffix);

    std::vector<unsigned long> parts;
    unsigned long current = 0;
    bool any = false;
    for (char c : v) {
        if (c == '.') {
            parts.push_back(current);
            current = 0;
            any = false;
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            current = current * 10 + static_cast<unsigned long>(c - '0');
            any = true;
        } else {
            break; // anything else ends the numeric part
        }
    }
    if (any || !parts.empty())
        parts.push_back(current);
    return parts;
}

} // namespace

UpdateChecker::~UpdateChecker()
{
    // The request has its own timeout, so this waits at most that long at exit.
    if (m_thread.joinable())
        m_thread.join();
}

void UpdateChecker::Start(std::string currentVersion)
{
    if (m_running.exchange(true))
        return;
    if (m_thread.joinable())
        m_thread.join();
    {
        std::lock_guard lock(m_mutex);
        m_result = Result{};
        m_result.state = State::Checking;
    }
    m_thread = std::thread(&UpdateChecker::Run, this, std::move(currentVersion));
}

UpdateChecker::Result UpdateChecker::GetResult() const
{
    std::lock_guard lock(m_mutex);
    return m_result;
}

void UpdateChecker::Run(std::string currentVersion)
{
    Result result;
    // This is the worker thread: anything thrown out of here is std::terminate (EMU-06), so the
    // whole check is a failed check instead.
    try {
        const auto response =
            cpr::Get(cpr::Url{kLatestReleaseApi},
                     cpr::Header{{"Accept", "application/vnd.github+json"},
                                 {"User-Agent", fmt::format("Peekaboo/{}", constants::AppVersion)}},
                     cpr::Timeout{15000});

        LatestRelease latest;
        std::string error;
        if (response.error) {
            result.state = State::Failed;
            result.error = response.error.message;
        } else if (response.status_code != 200) {
            result.state = State::Failed;
            result.error = fmt::format("GitHub answered HTTP {}", response.status_code);
        } else if (!ParseLatestRelease(response.text, latest, error)) {
            result.state = State::Failed;
            result.error = error;
        } else {
            result.latestVersion = latest.version;
            result.releaseUrl = latest.url;
            result.state = CompareVersions(latest.version, currentVersion) > 0
                               ? State::UpdateAvailable
                               : State::UpToDate;
        }
    } catch (const std::exception& e) {
        result = Result{};
        result.state = State::Failed;
        result.error = e.what();
    } catch (...) {
        result = Result{};
        result.state = State::Failed;
        result.error = "the update check failed";
    }

    if (result.state == State::Failed)
        Logger::Warn("Update check failed: {}", result.error);
    else
        Logger::Info("Update check: latest release {}, this build {}", result.latestVersion,
                     currentVersion);

    {
        std::lock_guard lock(m_mutex);
        m_result = std::move(result);
    }
    m_running = false;
}

bool UpdateChecker::ParseLatestRelease(const std::string& json, LatestRelease& out,
                                       std::string& outError)
{
    const auto doc = nlohmann::json::parse(json, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        outError = "GitHub's answer was not JSON";
        return false;
    }
    // GitHub's answer, or a proxy's: a field of another type is no tag (EMU-06)
    const std::string tag = jsonread::ReadOr(doc, "tag_name", "");
    if (tag.empty() || VersionParts(tag).empty()) {
        outError = "the latest release has no version tag";
        return false;
    }
    out.version = (tag.front() == 'v' || tag.front() == 'V') ? tag.substr(1) : tag;
    out.url = jsonread::ReadOr(doc, "html_url", "");
    if (out.url.empty())
        out.url = "https://github.com/AdamKeher/peekaboo/releases/latest";
    return true;
}

int UpdateChecker::CompareVersions(std::string_view a, std::string_view b)
{
    const auto pa = VersionParts(a);
    const auto pb = VersionParts(b);
    const size_t n = std::max(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned long x = i < pa.size() ? pa[i] : 0;
        const unsigned long y = i < pb.size() ? pb[i] : 0;
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

} // namespace adm::core

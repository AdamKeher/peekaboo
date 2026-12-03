#pragma once

#include <imgui.h>

#include <string>

namespace adm::ui {

/// Where the program's help lives: the product site and its guides at peekaboo.demoscene.au.
/// The guides are written for the released program, so they are linked rather than shipped.
inline constexpr const char* kWebsiteUrl = "https://peekaboo.demoscene.au/";
inline constexpr const char* kGuidesUrl = "https://peekaboo.demoscene.au/docs/";
inline constexpr const char* kReleasesUrl = "https://github.com/AdamKeher/peekaboo/releases";

struct HelpGuide
{
    const char* label; // menu text
    const char* page;  // file under kGuidesUrl
};

/// The guides in the order the guides hub lists them.
inline constexpr HelpGuide kHelpGuides[] = {
    {"Explorer", "explorer.html"}, {"Archivist", "archivist.html"}, {"Tinkerer", "tinkerer.html"},
    {"Curious", "curious.html"},   {"Pirate", "pirate.html"},       {"Developer", "developer.html"},
    {"AI Enthusiast", "ai.html"},
};

inline std::string GuideUrl(const char* page) { return std::string(kGuidesUrl) + page; }

/// Open a URL in the system browser, through the same shell hook ImGui's TextLinkOpenURL uses
/// (ShellExecute on Windows, `open` on macOS).
inline void OpenHelpUrl(const std::string& url)
{
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    if (pio.Platform_OpenInShellFn)
        pio.Platform_OpenInShellFn(ImGui::GetCurrentContext(), url.c_str());
}

} // namespace adm::ui

#include "HostClipboard.h"

#include <imgui.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace adm::ui {

namespace {
#ifdef _WIN32
bool g_seen = false;
DWORD g_sequence = 0;
#endif
} // namespace

bool HostClipboardMayHaveChanged()
{
#ifdef _WIN32
    const DWORD seq = GetClipboardSequenceNumber();
    if (g_seen && seq == g_sequence)
        return false;
    g_seen = true;
    g_sequence = seq;
#endif
    return true;
}

std::optional<std::string> ReadHostClipboardText()
{
#ifdef _WIN32
    // Without text GLFW reports an error for every read; ask first, without opening it.
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT))
        return std::nullopt;
#endif
    const char* text = ImGui::GetClipboardText();
    if (!text)
        return std::nullopt;
    return std::string(text);
}

void WriteHostClipboardText(const std::string& utf8) { ImGui::SetClipboardText(utf8.c_str()); }

} // namespace adm::ui

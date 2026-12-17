#pragma once

// The host clipboard, read no more often than clipboard sharing needs: opening the Windows
// clipboard several times a second makes other programs' clipboard calls fail while it is
// held, so it is opened only after it has changed.

#include <optional>
#include <string>

namespace adm::ui {

// True when the host clipboard may have changed since the last call (always the first time).
// On Windows from the clipboard's sequence number, which does not open it; elsewhere always.
bool HostClipboardMayHaveChanged();
// The host clipboard's text (UTF-8), or nothing when it holds no text.
std::optional<std::string> ReadHostClipboardText();
void WriteHostClipboardText(const std::string& utf8);

} // namespace adm::ui

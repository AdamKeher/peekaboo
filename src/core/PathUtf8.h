#pragma once

// Paths to and from UTF-8 text, without throwing.
//
// On Windows libstdc++ reads narrow text as UTF-8 whenever it makes a path - u8path,
// path(std::string) and path(std::u8string) alike - and throws filesystem_error on bytes that are
// not UTF-8; path::u8string() throws on a name with an unpaired UTF-16 surrogate. So a path made
// straight from text is safe only for text Peekaboo made itself. Text from outside (a playlist,
// another emulator's state or configuration, a manifest, the command line) can be in the ANSI
// code page: read it through PathFromUtf8, and decide where it is read what a path that cannot be
// read means there.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace adm::core {

// Well-formed UTF-8: no stray continuation bytes, overlong forms, surrogates or code points past
// U+10FFFF.
inline bool IsUtf8(std::string_view text)
{
    const auto* s = reinterpret_cast<const unsigned char*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = s[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t len = 0;
        char32_t cp = 0;
        char32_t least = 0;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
            least = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
            least = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
            least = 0x10000;
        } else {
            return false;
        }
        if (n - i < len)
            return false;
        for (size_t k = 1; k < len; ++k) {
            if ((s[i + k] & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if (cp < least || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += len;
    }
    return true;
}

// One code point onto UTF-8 text. A surrogate or a value past U+10FFFF goes on as U+FFFD.
inline void AppendUtf8(std::string& out, char32_t cp)
{
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
        cp = 0xFFFD;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// The path UTF-8 text names; nullopt for text that is not UTF-8. Never throws for the text.
inline std::optional<std::filesystem::path> PathFromUtf8(std::string_view utf8)
{
    if (!IsUtf8(utf8))
        return std::nullopt;
    try {
        return std::filesystem::path(
            std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
    } catch (const std::filesystem::filesystem_error&) {
        return std::nullopt; // text the library refuses that the check above let through
    }
}

// A path's native string as UTF-8. On Windows that is UTF-16, where a name can hold a surrogate
// with no partner: it reads as U+FFFD.
inline std::string PathUtf8FromNative(const std::filesystem::path::string_type& native)
{
#ifdef _WIN32
    std::string out;
    out.reserve(native.size());
    for (size_t i = 0; i < native.size(); ++i) {
        char32_t cp = static_cast<char16_t>(native[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < native.size()) {
            const char32_t low = static_cast<char16_t>(native[i + 1]);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            }
        }
        AppendUtf8(out, cp);
    }
    return out;
#else
    return native; // the bytes as they are, as path::u8string() gives them
#endif
}

// A path as UTF-8 text, with the platform's separators; never throws.
inline std::string PathToUtf8(const std::filesystem::path& path)
{
    return PathUtf8FromNative(path.native());
}

// A path as UTF-8 text with '/' separators (path::generic_u8string()); never throws.
inline std::string GenericPathToUtf8(const std::filesystem::path& path)
{
    return PathUtf8FromNative(path.generic_string<std::filesystem::path::value_type>());
}

} // namespace adm::core

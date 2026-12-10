#include "GuestDebug.h"

#include <charconv>

namespace adm::core {

const char* GuestSectionKindName(int kind)
{
    switch (kind) {
        case 0:
            return "text";
        case 1:
            return "data";
        case 2:
            return "bss";
        default:
            return "?";
    }
}

std::optional<uint32_t> ParseGuestDebugArg(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    bool negative = false;
    if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text.remove_prefix(2);
    } else if (text.size() > 1 && text[0] == '$') {
        base = 16;
        text.remove_prefix(1);
    }
    if (text.empty())
        return std::nullopt;
    uint64_t magnitude = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), magnitude, base);
    if (ec != std::errc{} || end != text.data() + text.size())
        return std::nullopt;
    if (negative) {
        if (magnitude > 0x80000000ull)
            return std::nullopt;
        return static_cast<uint32_t>(0x100000000ull - magnitude);
    }
    if (magnitude > 0xFFFFFFFFull)
        return std::nullopt;
    return static_cast<uint32_t>(magnitude);
}

} // namespace adm::core

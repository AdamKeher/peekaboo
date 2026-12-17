#pragma once

// A cursor over a fuzz input, for targets that take more than one buffer or a few parameters
// besides the bytes. Reads past the end give zeros / empty spans, never an error, so every
// input is a valid call.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace adm::fuzz {

class FuzzInput
{
public:
    FuzzInput(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    [[nodiscard]] size_t Remaining() const { return m_size - m_pos; }

    uint8_t U8()
    {
        if (m_pos >= m_size)
            return 0;
        return m_data[m_pos++];
    }

    uint16_t U16()
    {
        const uint16_t hi = U8();
        return static_cast<uint16_t>((hi << 8) | U8());
    }

    uint32_t U32()
    {
        const uint32_t hi = U16();
        return (hi << 16) | U16();
    }

    /// The next `n` bytes, or fewer at the end.
    std::span<const uint8_t> Bytes(size_t n)
    {
        n = std::min(n, Remaining());
        std::span<const uint8_t> out(m_data + m_pos, n);
        m_pos += n;
        return out;
    }

    /// A buffer whose length is a 32-bit prefix, capped to what is left.
    std::span<const uint8_t> Sized() { return Bytes(U32()); }

    std::span<const uint8_t> Rest() { return Bytes(Remaining()); }

    std::vector<uint8_t> RestVector()
    {
        auto r = Rest();
        return {r.begin(), r.end()};
    }

    /// A string up to `maxLen` bytes, ended by a NUL in the input or by `maxLen`.
    std::string String(size_t maxLen)
    {
        std::string s;
        while (s.size() < maxLen && m_pos < m_size) {
            const char c = static_cast<char>(m_data[m_pos++]);
            if (c == '\0')
                break;
            s.push_back(c);
        }
        return s;
    }

private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_pos = 0;
};

} // namespace adm::fuzz

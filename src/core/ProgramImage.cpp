#include "ProgramImage.h"

#include <algorithm>

#include <fmt/format.h>

namespace adm::core {

namespace {

constexpr uint32_t HUNK_NAME = 0x3E8;
constexpr uint32_t HUNK_CODE = 0x3E9;
constexpr uint32_t HUNK_DATA = 0x3EA;
constexpr uint32_t HUNK_BSS = 0x3EB;
constexpr uint32_t HUNK_RELOC32 = 0x3EC;
constexpr uint32_t HUNK_SYMBOL = 0x3F0;
constexpr uint32_t HUNK_DEBUG = 0x3F1;
constexpr uint32_t HUNK_END = 0x3F2;
constexpr uint32_t HUNK_HEADER = 0x3F3;
constexpr uint32_t HUNK_DREL32 = 0x3F7; // RELOC32SHORT, as V37+ LoadSeg reads it in executables
constexpr uint32_t HUNK_RELOC32SHORT = 0x3FC;

constexpr uint32_t kTypeMask = 0x3FFFFFFF; // strips HUNKF_CHIP / HUNKF_FAST
constexpr uint32_t kHunkfChip = 1u << 30;
constexpr uint32_t kHunkfFast = 1u << 31;
// More than any Amiga can hold; past this a size field is garbage, not a program.
constexpr uint64_t kMaxImageBytes = 16u * 1024u * 1024u;

std::string UnsupportedName(uint32_t type)
{
    switch (type) {
        case 0x3ED:
            return "HUNK_RELOC16";
        case 0x3EE:
            return "HUNK_RELOC8";
        case 0x3EF:
            return "HUNK_EXT (an object file, not an executable)";
        case 0x3F5:
            return "HUNK_OVERLAY";
        case 0x3F6:
            return "HUNK_BREAK";
        case 0x3F8:
            return "HUNK_DREL16";
        case 0x3F9:
            return "HUNK_DREL8";
        case 0x3FA:
            return "HUNK_LIB";
        case 0x3FB:
            return "HUNK_INDEX";
        case 0x3FD:
            return "HUNK_RELRELOC32";
        case 0x3FE:
            return "HUNK_ABSRELOC16";
        default:
            return fmt::format("hunk type ${:X}", type);
    }
}

// Big-endian cursor over the file. Every read is bounds-checked; `ok` latches false on the
// first overrun so a truncated file is one error, not a cascade.
class Reader
{
public:
    explicit Reader(const std::vector<uint8_t>& d) : m_d(d) {}
    bool AtEnd() const { return m_pos >= m_d.size(); }
    size_t Pos() const { return m_pos; }
    bool ok = true;

    uint32_t Long()
    {
        if (m_pos + 4 > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return 0;
        }
        const uint32_t v = (uint32_t(m_d[m_pos]) << 24) | (uint32_t(m_d[m_pos + 1]) << 16) |
                           (uint32_t(m_d[m_pos + 2]) << 8) | uint32_t(m_d[m_pos + 3]);
        m_pos += 4;
        return v;
    }
    uint16_t Word()
    {
        if (m_pos + 2 > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return 0;
        }
        const uint16_t v = static_cast<uint16_t>((m_d[m_pos] << 8) | m_d[m_pos + 1]);
        m_pos += 2;
        return v;
    }
    bool Skip(uint64_t bytes)
    {
        if (m_pos + bytes > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return false;
        }
        m_pos += static_cast<size_t>(bytes);
        return true;
    }
    const uint8_t* Here() const { return m_d.data() + m_pos; }

private:
    const std::vector<uint8_t>& m_d;
    size_t m_pos = 0;
};

uint32_t Align8(uint32_t v) { return (v + 7u) & ~7u; }

std::optional<ProgramImage> BuildHunk(const std::vector<uint8_t>& file, uint32_t base,
                                      std::string& error)
{
    Reader r(file);
    if (r.Long() != HUNK_HEADER) {
        error = "not a hunk executable (no HUNK_HEADER)";
        return std::nullopt;
    }
    // Resident library names: a list of counted strings ending in a zero count.
    for (uint32_t n = r.Long(); r.ok && n != 0; n = r.Long())
        r.Skip(uint64_t(n) * 4);
    r.Long(); // table size
    const uint32_t first = r.Long();
    const uint32_t last = r.Long();
    if (!r.ok || last < first || last - first > 4096) {
        error = "malformed HUNK_HEADER";
        return std::nullopt;
    }
    const uint32_t count = last - first + 1;

    ProgramImage img;
    img.hunk = true;
    img.base = base;
    img.entry = base;
    std::vector<uint32_t> allocBytes(count);
    uint64_t cursor = base;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = r.Long();
        if ((v & (kHunkfChip | kHunkfFast)) == (kHunkfChip | kHunkfFast))
            r.Long(); // extended memory attributes follow
        allocBytes[i] = (v & kTypeMask) * 4u;
        ProgramSection s;
        s.index = static_cast<int>(i);
        s.addr = static_cast<uint32_t>(i == 0 ? cursor : Align8(static_cast<uint32_t>(cursor)));
        s.size = allocBytes[i];
        if ((v & kHunkfChip) && !(v & kHunkfFast))
            s.memory = "chip";
        else if ((v & kHunkfFast) && !(v & kHunkfChip))
            s.memory = "fast";
        cursor = uint64_t(s.addr) + s.size;
        img.sections.push_back(s);
    }
    if (!r.ok) {
        error = "truncated HUNK_HEADER";
        return std::nullopt;
    }
    if (cursor - base > kMaxImageBytes || cursor > 0x100000000ull) {
        error = fmt::format("the hunks need {} bytes from ${:08X}, more than fits", cursor - base,
                            base);
        return std::nullopt;
    }
    img.bytes.assign(static_cast<size_t>(cursor - base), 0);

    for (uint32_t h = 0; h < count; ++h) {
        ProgramSection& sec = img.sections[h];
        const uint32_t secOff = sec.addr - base;
        bool ended = false;
        while (!ended) {
            if (r.AtEnd()) {
                // The last hunk is allowed to run into the end of the file without HUNK_END;
                // any hunk still to come is not.
                if (h + 1 == count && !sec.kind.empty())
                    break;
                error = fmt::format("file ends before hunk {} is complete", h);
                return std::nullopt;
            }
            const uint32_t type = r.Long() & kTypeMask;
            switch (type) {
                case HUNK_NAME:
                case HUNK_DEBUG:
                    r.Skip(uint64_t(r.Long()) * 4);
                    break;
                case HUNK_CODE:
                case HUNK_DATA: {
                    const uint32_t bytes = (r.Long() & kTypeMask) * 4u;
                    if (bytes > sec.size) {
                        error = fmt::format("hunk {} carries {} bytes but HUNK_HEADER gave it {}",
                                            h, bytes, sec.size);
                        return std::nullopt;
                    }
                    const uint8_t* src = r.Here();
                    if (!r.Skip(bytes))
                        break;
                    std::copy(src, src + bytes, img.bytes.begin() + secOff);
                    sec.kind = type == HUNK_CODE ? "code" : "data";
                    sec.fileSize = bytes;
                    break;
                }
                case HUNK_BSS:
                    r.Long(); // the size; HUNK_HEADER's is the one that is allocated
                    sec.kind = "bss";
                    break;
                case HUNK_RELOC32:
                case HUNK_RELOC32SHORT:
                case HUNK_DREL32: {
                    const bool shortForm = type != HUNK_RELOC32;
                    uint64_t words = 0;
                    for (;;) {
                        const uint32_t n = shortForm ? r.Word() : r.Long();
                        words += 1;
                        if (!r.ok || n == 0)
                            break;
                        const uint32_t target = (shortForm ? r.Word() : r.Long()) - first;
                        words += 1;
                        if (target >= count) {
                            error = fmt::format("hunk {} relocates against hunk {}, which does "
                                                "not exist",
                                                h, target + first);
                            return std::nullopt;
                        }
                        for (uint32_t k = 0; k < n && r.ok; ++k) {
                            const uint32_t off = shortForm ? r.Word() : r.Long();
                            words += 1;
                            if (uint64_t(off) + 4 > sec.size) {
                                error = fmt::format("relocation at +${:X} lies outside hunk {}",
                                                    off, h);
                                return std::nullopt;
                            }
                            uint8_t* p = img.bytes.data() + secOff + off;
                            uint32_t v = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                                         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
                            v += img.sections[target].addr;
                            p[0] = static_cast<uint8_t>(v >> 24);
                            p[1] = static_cast<uint8_t>(v >> 16);
                            p[2] = static_cast<uint8_t>(v >> 8);
                            p[3] = static_cast<uint8_t>(v);
                            ++img.relocations;
                        }
                    }
                    if (shortForm && (words & 1))
                        r.Word(); // padded to a longword
                    break;
                }
                case HUNK_SYMBOL:
                    for (uint32_t n = r.Long(); r.ok && n != 0; n = r.Long())
                        r.Skip((uint64_t(n & 0x00FFFFFF) + 1) * 4); // name, then its value
                    break;
                case HUNK_END:
                    ended = true;
                    break;
                default:
                    error = fmt::format("{} in hunk {} is not supported", UnsupportedName(type), h);
                    return std::nullopt;
            }
            if (!r.ok) {
                error = fmt::format("file ends inside hunk {}", h);
                return std::nullopt;
            }
        }
        if (sec.kind.empty())
            sec.kind = "bss"; // a hunk with nothing but HUNK_END
    }
    return img;
}

} // namespace

std::optional<ProgramImage> BuildProgramImage(const std::vector<uint8_t>& file, uint32_t base,
                                              ProgramFormat format, std::string& error)
{
    if (file.empty()) {
        error = "the file is empty";
        return std::nullopt;
    }
    const bool looksHunk =
        file.size() >= 4 && file[0] == 0 && file[1] == 0 && file[2] == 3 && file[3] == 0xF3;
    if (format == ProgramFormat::Hunk || (format == ProgramFormat::Auto && looksHunk))
        return BuildHunk(file, base, error);

    if (file.size() > kMaxImageBytes || uint64_t(base) + file.size() > 0x100000000ull) {
        error = fmt::format("{} bytes do not fit from ${:08X}", file.size(), base);
        return std::nullopt;
    }
    ProgramImage img;
    img.base = base;
    img.entry = base;
    img.bytes = file;
    ProgramSection s;
    s.kind = "raw";
    s.addr = base;
    s.size = static_cast<uint32_t>(file.size());
    s.fileSize = s.size;
    img.sections.push_back(s);
    return img;
}

} // namespace adm::core

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

/**
 * @file DwarfReader.h
 * @brief The DWARF primitives the debug-info readers share: a big-endian cursor, the
 *        abbreviation table, attribute forms, range lists and the ELF section-header walk.
 *
 * Big-endian 32-bit ELF only, which is what the m68k-amiga-elf toolchain writes. Not a general
 * DWARF library: each reader (DebugInline, DebugVariables, DebugLines, DebugFrame) walks its own
 * section itself and keeps only what it needs. They share this cursor and this ELF walk so that
 * a bounds fix reaches all of them: they once each had a copy, and fixes reached only one.
 */
namespace adm::core::dwarf {

// --- ELF32 ---
inline constexpr uint8_t kElfMag[4] = {0x7f, 'E', 'L', 'F'};
inline constexpr int kEiClass = 4;
inline constexpr int kEiData = 5;
inline constexpr uint8_t kElfClass32 = 1;
inline constexpr uint8_t kElfData2Lsb = 1;
inline constexpr uint8_t kElfData2Msb = 2;
inline constexpr size_t kShdrSize = 40;
inline constexpr size_t kShName = 0;
inline constexpr size_t kShType = 4;
inline constexpr size_t kShFlags = 8;
inline constexpr size_t kShAddr = 12;
inline constexpr size_t kShOffset = 16;
inline constexpr size_t kShSize = 20;
inline constexpr size_t kShLink = 24;
inline constexpr size_t kShEntsize = 36;

// --- tags ---
inline constexpr uint32_t kTagArrayType = 0x01;
inline constexpr uint32_t kTagEnumerationType = 0x04;
inline constexpr uint32_t kTagFormalParameter = 0x05;
inline constexpr uint32_t kTagLexicalBlock = 0x0b;
inline constexpr uint32_t kTagMember = 0x0d;
inline constexpr uint32_t kTagPointerType = 0x0f;
inline constexpr uint32_t kTagReferenceType = 0x10;
inline constexpr uint32_t kTagCompileUnit = 0x11;
inline constexpr uint32_t kTagStructureType = 0x13;
inline constexpr uint32_t kTagSubroutineType = 0x15;
inline constexpr uint32_t kTagTypedef = 0x16;
inline constexpr uint32_t kTagUnionType = 0x17;
inline constexpr uint32_t kTagInlinedSubroutine = 0x1d;
inline constexpr uint32_t kTagSubrangeType = 0x21;
inline constexpr uint32_t kTagBaseType = 0x24;
inline constexpr uint32_t kTagConstType = 0x26;
inline constexpr uint32_t kTagEnumerator = 0x28;
inline constexpr uint32_t kTagSubprogram = 0x2e;
inline constexpr uint32_t kTagVariable = 0x34;
inline constexpr uint32_t kTagVolatileType = 0x35;
inline constexpr uint32_t kTagRestrictType = 0x37;
inline constexpr uint32_t kTagAtomicType = 0x47;

// --- attributes ---
inline constexpr uint32_t kAtLocation = 0x02;
inline constexpr uint32_t kAtName = 0x03;
inline constexpr uint32_t kAtByteSize = 0x0b;
inline constexpr uint32_t kAtStmtList = 0x10;
inline constexpr uint32_t kAtLowPc = 0x11;
inline constexpr uint32_t kAtHighPc = 0x12;
inline constexpr uint32_t kAtConstValue = 0x1c;
inline constexpr uint32_t kAtUpperBound = 0x2f;
inline constexpr uint32_t kAtAbstractOrigin = 0x31;
inline constexpr uint32_t kAtCount = 0x37;
inline constexpr uint32_t kAtDataMemberLocation = 0x38;
inline constexpr uint32_t kAtDeclaration = 0x3c;
inline constexpr uint32_t kAtEncoding = 0x3e;
inline constexpr uint32_t kAtExternal = 0x3f;
inline constexpr uint32_t kAtFrameBase = 0x40;
inline constexpr uint32_t kAtSpecification = 0x47;
inline constexpr uint32_t kAtType = 0x49;
inline constexpr uint32_t kAtRanges = 0x55;
inline constexpr uint32_t kAtCallFile = 0x58;
inline constexpr uint32_t kAtCallLine = 0x59;
inline constexpr uint32_t kAtDataBitOffset = 0x6b;
inline constexpr uint32_t kAtBitSize = 0x0d;
inline constexpr uint32_t kAtLoclistsBase = 0x8c;

// --- forms ---
inline constexpr uint32_t kFormAddr = 0x01;
inline constexpr uint32_t kFormBlock2 = 0x03;
inline constexpr uint32_t kFormBlock4 = 0x04;
inline constexpr uint32_t kFormData2 = 0x05;
inline constexpr uint32_t kFormData4 = 0x06;
inline constexpr uint32_t kFormData8 = 0x07;
inline constexpr uint32_t kFormString = 0x08;
inline constexpr uint32_t kFormBlock = 0x09;
inline constexpr uint32_t kFormBlock1 = 0x0a;
inline constexpr uint32_t kFormData1 = 0x0b;
inline constexpr uint32_t kFormFlag = 0x0c;
inline constexpr uint32_t kFormSdata = 0x0d;
inline constexpr uint32_t kFormStrp = 0x0e;
inline constexpr uint32_t kFormUdata = 0x0f;
inline constexpr uint32_t kFormRefAddr = 0x10;
inline constexpr uint32_t kFormRef1 = 0x11;
inline constexpr uint32_t kFormRef2 = 0x12;
inline constexpr uint32_t kFormRef4 = 0x13;
inline constexpr uint32_t kFormRef8 = 0x14;
inline constexpr uint32_t kFormRefUdata = 0x15;
inline constexpr uint32_t kFormIndirect = 0x16;
inline constexpr uint32_t kFormSecOffset = 0x17;
inline constexpr uint32_t kFormExprloc = 0x18;
inline constexpr uint32_t kFormFlagPresent = 0x19;
inline constexpr uint32_t kFormStrx = 0x1a;
inline constexpr uint32_t kFormAddrx = 0x1b;
inline constexpr uint32_t kFormData16 = 0x1e;
inline constexpr uint32_t kFormLineStrp = 0x1f;
inline constexpr uint32_t kFormImplicitConst = 0x21;
inline constexpr uint32_t kFormLoclistx = 0x22;
inline constexpr uint32_t kFormRnglistx = 0x23;
inline constexpr uint32_t kFormStrx1 = 0x25;
inline constexpr uint32_t kFormStrx2 = 0x26;
inline constexpr uint32_t kFormStrx3 = 0x27;
inline constexpr uint32_t kFormStrx4 = 0x28;
inline constexpr uint32_t kFormAddrx1 = 0x29;
inline constexpr uint32_t kFormAddrx2 = 0x2a;
inline constexpr uint32_t kFormAddrx3 = 0x2b;
inline constexpr uint32_t kFormAddrx4 = 0x2c;

// --- DWARF 5 range-list entry kinds ---
inline constexpr uint8_t kRleEndOfList = 0x00;
inline constexpr uint8_t kRleBaseAddressx = 0x01;
inline constexpr uint8_t kRleStartxEndx = 0x02;
inline constexpr uint8_t kRleStartxLength = 0x03;
inline constexpr uint8_t kRleOffsetPair = 0x04;
inline constexpr uint8_t kRleBaseAddress = 0x05;
inline constexpr uint8_t kRleStartEnd = 0x06;
inline constexpr uint8_t kRleStartLength = 0x07;

/// Big-endian cursor over a byte span with LEB128 (m68k ELF = big-endian). A read past the end
/// returns 0 and clears Ok(); callers check Ok() once after a run of reads.
///
/// Every bound is tested as `n > Remaining()`, never as `pos + n > end`: n is often a length
/// from the file (a ULEB up to 2^64-1), and the sum wraps past the check. The position never
/// passes the end: a start or a Seek beyond it is clamped to it.
class Cursor
{
public:
    Cursor(std::span<const uint8_t> data, size_t pos, size_t end)
        : m_data(data), m_pos(std::min({pos, end, data.size()})), m_end(std::min(end, data.size())),
          m_ok(true)
    {
    }
    bool Ok() const { return m_ok; }
    size_t Pos() const { return m_pos; }
    size_t End() const { return m_end; }
    size_t Remaining() const { return m_pos < m_end ? m_end - m_pos : 0; }
    bool AtEnd() const { return m_pos >= m_end; }

    uint8_t U8()
    {
        if (Remaining() < 1)
            return static_cast<uint8_t>(Fail());
        return m_data[m_pos++];
    }
    uint16_t U16()
    {
        if (Remaining() < 2)
            return static_cast<uint16_t>(Fail());
        uint16_t v = static_cast<uint16_t>((m_data[m_pos] << 8) | m_data[m_pos + 1]);
        m_pos += 2;
        return v;
    }
    uint32_t U24()
    {
        uint32_t hi = U8();
        uint32_t mid = U8();
        uint32_t lo = U8();
        return (hi << 16) | (mid << 8) | lo;
    }
    uint32_t U32()
    {
        if (Remaining() < 4)
            return Fail();
        uint32_t v = (static_cast<uint32_t>(m_data[m_pos]) << 24) |
                     (static_cast<uint32_t>(m_data[m_pos + 1]) << 16) |
                     (static_cast<uint32_t>(m_data[m_pos + 2]) << 8) |
                     static_cast<uint32_t>(m_data[m_pos + 3]);
        m_pos += 4;
        return v;
    }
    uint64_t U64()
    {
        uint64_t hi = U32();
        uint64_t lo = U32();
        return (hi << 32) | lo;
    }
    uint64_t Uleb()
    {
        uint64_t r = 0;
        int shift = 0;
        while (m_pos < m_end) {
            uint8_t b = m_data[m_pos++];
            if (shift < 64)
                r |= static_cast<uint64_t>(b & 0x7f) << shift;
            shift += 7;
            if ((b & 0x80) == 0)
                return r;
        }
        m_ok = false;
        return r;
    }
    /// An unterminated SLEB at the end clears Ok(), as an unterminated ULEB does.
    int64_t Sleb()
    {
        int64_t r = 0;
        int shift = 0;
        uint8_t b = 0;
        bool complete = false;
        while (m_pos < m_end) {
            b = m_data[m_pos++];
            if (shift < 64)
                r |= static_cast<int64_t>(b & 0x7f) << shift;
            shift += 7;
            if ((b & 0x80) == 0) {
                complete = true;
                break;
            }
        }
        if (!complete) {
            m_ok = false;
            return r;
        }
        if (shift < 64 && (b & 0x40))
            r |= -(static_cast<int64_t>(1) << shift);
        return r;
    }
    std::string CStr()
    {
        std::string s;
        while (m_pos < m_end && m_data[m_pos] != 0)
            s += static_cast<char>(m_data[m_pos++]);
        if (m_pos < m_end)
            ++m_pos;
        else
            m_ok = false;
        return s;
    }
    /// The next n bytes as a span, consumed. Empty (and !Ok()) if they run past the end.
    std::span<const uint8_t> Bytes(size_t n)
    {
        if (n > Remaining()) {
            m_ok = false;
            m_pos = m_end;
            return {};
        }
        auto s = m_data.subspan(m_pos, n);
        m_pos += n;
        return s;
    }
    void Skip(size_t n)
    {
        if (n > Remaining()) {
            m_ok = false;
            m_pos = m_end;
        } else {
            m_pos += n;
        }
    }
    /// Clamped: callers seek to offsets built from the file.
    void Seek(size_t p) { m_pos = std::min(p, m_end); }
    /// Give up on the rest: Ok() is false and the cursor is at its end.
    void Invalidate()
    {
        m_ok = false;
        m_pos = m_end;
    }

private:
    uint32_t Fail()
    {
        m_ok = false;
        return 0;
    }
    std::span<const uint8_t> m_data;
    size_t m_pos;
    size_t m_end;
    bool m_ok;
};

std::string StrAt(std::span<const uint8_t> section, uint64_t off);

struct AttrSpec
{
    uint32_t attr;
    uint32_t form;
    int64_t implicitConst;
};
struct AbbrevDecl
{
    uint32_t tag = 0;
    bool hasChildren = false;
    std::vector<AttrSpec> attrs;
};
using AbbrevTable = std::unordered_map<uint64_t, AbbrevDecl>;

/// Parse the abbreviation table at `off` in .debug_abbrev.
AbbrevTable ParseAbbrev(std::span<const uint8_t> abbrev, size_t off);

struct FormVal
{
    uint64_t num = 0;
    std::string str;
    bool haveStr = false;
    /// The bytes of a block or exprloc form; empty for every other form.
    std::span<const uint8_t> block;
};

FormVal ReadForm(Cursor& c, uint32_t form, uint32_t addrSize, int64_t implicitConst,
                 std::span<const uint8_t> debugStr, std::span<const uint8_t> debugLineStr);

/// True for the forms that name another DIE by an offset within the unit.
inline bool IsUnitRef(uint32_t form)
{
    return form == kFormRef1 || form == kFormRef2 || form == kFormRef4 || form == kFormRef8 ||
           form == kFormRefUdata;
}

/// Resolve a range list at section offset `off` into concrete [lo,hi) intervals.
void ParseRnglist(std::span<const uint8_t> rnglists, uint64_t off, uint32_t cuBase,
                  std::vector<std::pair<uint32_t, uint32_t>>& out);

/// One ELF32 section header.
struct ElfSection
{
    std::string name; ///< empty when the section-name table is missing or damaged
    uint32_t type = 0;
    uint32_t flags = 0;
    uint32_t address = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t link = 0;
    uint32_t entsize = 0;
    bool inFile = false;            ///< offset..offset+size lies inside the file
    std::span<const uint8_t> bytes; ///< that range, when inFile
};

/// Every section header of an ELF32, in table order (a section's index is its position). False
/// when the data is not an ELF32, is little-endian and `anyByteOrder` is not set, or its section
/// header table does not fit the file. Names come from the e_shstrndx table, when that fits.
bool ReadElfSections(std::span<const uint8_t> data, std::vector<ElfSection>& out,
                     bool anyByteOrder = false);

/// The sections of a big-endian ELF32 that lie inside the file, by name; the first of a name
/// wins. False when it is not one.
bool FindElfSections(std::span<const uint8_t> data,
                     std::unordered_map<std::string, std::span<const uint8_t>>& out);

} // namespace adm::core::dwarf

#include "DwarfReader.h"

#include <cstring>

namespace adm::core::dwarf {

namespace {

// DW_FORM_indirect hops followed before the form is taken as damaged. The format allows an
// indirect form to name DW_FORM_indirect again; nothing writes more than one.
constexpr int kMaxIndirectHops = 64;

} // namespace

std::string StrAt(std::span<const uint8_t> section, uint64_t off)
{
    std::string s;
    for (size_t i = off; i < section.size() && section[i] != 0; ++i)
        s += static_cast<char>(section[i]);
    return s;
}

AbbrevTable ParseAbbrev(std::span<const uint8_t> abbrev, size_t off)
{
    AbbrevTable table;
    Cursor c(abbrev, off, abbrev.size());
    while (c.Ok()) {
        uint64_t code = c.Uleb();
        if (code == 0)
            break;
        AbbrevDecl d;
        d.tag = static_cast<uint32_t>(c.Uleb());
        d.hasChildren = c.U8() != 0;
        while (true) {
            uint32_t attr = static_cast<uint32_t>(c.Uleb());
            uint32_t form = static_cast<uint32_t>(c.Uleb());
            if (attr == 0 && form == 0)
                break;
            int64_t ic = (form == kFormImplicitConst) ? c.Sleb() : 0;
            d.attrs.push_back({attr, form, ic});
            if (!c.Ok())
                break;
        }
        table.emplace(code, std::move(d));
    }
    return table;
}

FormVal ReadForm(Cursor& c, uint32_t form, uint32_t addrSize, int64_t implicitConst,
                 std::span<const uint8_t> debugStr, std::span<const uint8_t> debugLineStr)
{
    FormVal v;
    switch (form) {
        case kFormAddr:
            v.num = (addrSize == 8) ? c.U64() : c.U32();
            break;
        case kFormData1:
            v.num = c.U8();
            break;
        case kFormData2:
            v.num = c.U16();
            break;
        case kFormData4:
            v.num = c.U32();
            break;
        case kFormData8:
            v.num = c.U64();
            break;
        case kFormData16:
            v.block = c.Bytes(16);
            break;
        case kFormSdata:
            v.num = static_cast<uint64_t>(c.Sleb());
            break;
        case kFormUdata:
            v.num = c.Uleb();
            break;
        case kFormString:
            v.str = c.CStr();
            v.haveStr = true;
            break;
        case kFormStrp:
            v.num = c.U32();
            v.str = StrAt(debugStr, v.num);
            v.haveStr = true;
            break;
        case kFormLineStrp:
            v.num = c.U32();
            v.str = StrAt(debugLineStr, v.num);
            v.haveStr = true;
            break;
        case kFormRefAddr:
            v.num = c.U32();
            break;
        case kFormRef1:
            v.num = c.U8();
            break;
        case kFormRef2:
            v.num = c.U16();
            break;
        case kFormRef4:
            v.num = c.U32();
            break;
        case kFormRef8:
            v.num = c.U64();
            break;
        case kFormRefUdata:
            v.num = c.Uleb();
            break;
        case kFormSecOffset:
            v.num = c.U32();
            break;
        case kFormFlag:
            v.num = c.U8();
            break;
        case kFormFlagPresent:
            v.num = 1;
            break;
        case kFormExprloc:
        case kFormBlock:
            v.block = c.Bytes(static_cast<size_t>(c.Uleb()));
            break;
        case kFormBlock1:
            v.block = c.Bytes(c.U8());
            break;
        case kFormBlock2:
            v.block = c.Bytes(c.U16());
            break;
        case kFormBlock4:
            v.block = c.Bytes(c.U32());
            break;
        case kFormImplicitConst:
            v.num = static_cast<uint64_t>(implicitConst);
            break;
        case kFormStrx:
        case kFormAddrx:
        case kFormRnglistx:
        case kFormLoclistx:
            v.num = c.Uleb();
            break;
        case kFormStrx1:
        case kFormAddrx1:
            v.num = c.U8();
            break;
        case kFormStrx2:
        case kFormAddrx2:
            v.num = c.U16();
            break;
        case kFormStrx3:
        case kFormAddrx3:
            v.num = c.U24();
            break;
        case kFormStrx4:
        case kFormAddrx4:
            v.num = c.U32();
            break;
        case kFormIndirect: {
            // The form is in the data, and the file sets how long a chain of indirect forms is:
            // follow it in a loop (each hop was a recursion), and only so far.
            uint32_t f = kFormIndirect;
            for (int hop = 0; hop < kMaxIndirectHops && f == kFormIndirect && c.Ok(); ++hop)
                f = static_cast<uint32_t>(c.Uleb());
            if (f == kFormIndirect || !c.Ok()) {
                c.Invalidate();
                return v;
            }
            return ReadForm(c, f, addrSize, 0, debugStr, debugLineStr);
        }
        default:
            break; // unknown form: cannot advance - leave as-is (walk will bail on bounds)
    }
    return v;
}

void ParseRnglist(std::span<const uint8_t> rnglists, uint64_t off, uint32_t cuBase,
                  std::vector<std::pair<uint32_t, uint32_t>>& out)
{
    Cursor c(rnglists, off, rnglists.size());
    uint32_t base = cuBase;
    for (int guard = 0; guard < 100000 && c.Ok(); ++guard) {
        uint8_t kind = c.U8();
        if (kind == kRleEndOfList)
            return;
        switch (kind) {
            case kRleBaseAddress:
                base = c.U32();
                break;
            case kRleOffsetPair: {
                uint64_t s = c.Uleb();
                uint64_t e = c.Uleb();
                if (e > s)
                    out.emplace_back(base + s, base + e);
                break;
            }
            case kRleStartEnd: {
                uint32_t s = c.U32();
                uint32_t e = c.U32();
                if (e > s)
                    out.emplace_back(s, e);
                break;
            }
            case kRleStartLength: {
                uint32_t s = c.U32();
                uint64_t len = c.Uleb();
                if (len > 0)
                    out.emplace_back(s, static_cast<uint32_t>(s + len));
                break;
            }
            // Indexed variants need .debug_addr, which this toolchain doesn't emit.
            case kRleBaseAddressx:
                c.Uleb();
                break;
            case kRleStartxEndx:
            case kRleStartxLength:
                c.Uleb();
                c.Uleb();
                break;
            default:
                return; // unknown entry - stop
        }
    }
}

bool ReadElfSections(std::span<const uint8_t> data, std::vector<ElfSection>& out, bool anyByteOrder)
{
    out.clear();
    if (data.size() < 52 || std::memcmp(data.data(), kElfMag, 4) != 0)
        return false;
    if (data[kEiClass] != kElfClass32)
        return false;
    const bool be = data[kEiData] == kElfData2Msb;
    if (!be && !(anyByteOrder && data[kEiData] == kElfData2Lsb))
        return false;

    // Every offset below is inside the header (52 bytes) or the section header table, which is
    // checked to fit before it is read.
    auto u16 = [&](size_t o) {
        return be ? static_cast<uint16_t>((data[o] << 8) | data[o + 1])
                  : static_cast<uint16_t>((data[o + 1] << 8) | data[o]);
    };
    auto u32 = [&](size_t o) {
        return be ? (static_cast<uint32_t>(data[o]) << 24) |
                        (static_cast<uint32_t>(data[o + 1]) << 16) |
                        (static_cast<uint32_t>(data[o + 2]) << 8) |
                        static_cast<uint32_t>(data[o + 3])
                  : (static_cast<uint32_t>(data[o + 3]) << 24) |
                        (static_cast<uint32_t>(data[o + 2]) << 16) |
                        (static_cast<uint32_t>(data[o + 1]) << 8) | static_cast<uint32_t>(data[o]);
    };

    const uint32_t shoff = u32(0x20);
    const uint16_t shentsize = u16(0x2e);
    const uint16_t shnum = u16(0x30);
    const uint16_t shstrndx = u16(0x32);
    if (shentsize < kShdrSize || shnum == 0)
        return false;
    // Subtraction form: shoff + the table's size can pass a sum check by wrapping.
    if (shoff == 0 || shoff > data.size() ||
        static_cast<uint64_t>(shnum) * shentsize > data.size() - shoff)
        return false;

    out.resize(shnum);
    std::vector<uint32_t> nameOffsets(shnum);
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t sh = shoff + static_cast<size_t>(i) * shentsize;
        ElfSection& s = out[i];
        nameOffsets[i] = u32(sh + kShName);
        s.type = u32(sh + kShType);
        s.flags = u32(sh + kShFlags);
        s.address = u32(sh + kShAddr);
        s.offset = u32(sh + kShOffset);
        s.size = u32(sh + kShSize);
        s.link = u32(sh + kShLink);
        s.entsize = u32(sh + kShEntsize);
        s.inFile = s.offset <= data.size() && s.size <= data.size() - s.offset;
        if (s.inFile)
            s.bytes = data.subspan(s.offset, s.size);
    }
    if (shstrndx < shnum && out[shstrndx].inFile) {
        const std::span<const uint8_t> names = out[shstrndx].bytes;
        for (uint16_t i = 0; i < shnum; ++i) {
            if (nameOffsets[i] < names.size())
                out[i].name = StrAt(names, nameOffsets[i]);
        }
    }
    return true;
}

bool FindElfSections(std::span<const uint8_t> data,
                     std::unordered_map<std::string, std::span<const uint8_t>>& out)
{
    out.clear();
    std::vector<ElfSection> sections;
    if (!ReadElfSections(data, sections))
        return false;
    for (ElfSection& s : sections) {
        if (!s.name.empty() && s.inFile)
            out.emplace(std::move(s.name), s.bytes);
    }
    return true;
}

} // namespace adm::core::dwarf

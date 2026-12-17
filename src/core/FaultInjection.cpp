#include "FaultInjection.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include <fmt/format.h>

namespace adm::core {

using json = nlohmann::json;

const char* DiskFaultKindName(DiskFaultKind kind)
{
    switch (kind) {
        case DiskFaultKind::Corrupt:
            return "corrupt";
        case DiskFaultKind::NoSync:
            return "nosync";
        case DiskFaultKind::DropWrite:
            return "dropwrite";
    }
    return "?";
}

bool LookupDiskFaultKind(const std::string& name, DiskFaultKind& out)
{
    std::string n;
    for (char c : name)
        if (c != '-' && c != '_' && c != ' ')
            n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (n == "corrupt" || n == "corruptread" || n == "bitflip") {
        out = DiskFaultKind::Corrupt;
        return true;
    }
    if (n == "nosync" || n == "missingsync" || n == "lostsync") {
        out = DiskFaultKind::NoSync;
        return true;
    }
    if (n == "dropwrite" || n == "droppedwrite" || n == "lostwrite") {
        out = DiskFaultKind::DropWrite;
        return true;
    }
    return false;
}

std::string FaultAccessLetters(uint32_t access)
{
    std::string s;
    if (access & kFaultRead)
        s += 'R';
    if (access & kFaultWrite)
        s += 'W';
    if (access & kFaultFetch)
        s += 'X';
    return s.empty() ? "-" : s;
}

bool ParseFaultAccess(const std::string& letters, uint32_t& out)
{
    uint32_t a = 0;
    for (char c : letters) {
        switch (std::toupper(static_cast<unsigned char>(c))) {
            case 'R':
                a |= kFaultRead;
                break;
            case 'W':
                a |= kFaultWrite;
                break;
            case 'X':
            case 'F':
                a |= kFaultFetch;
                break;
            default:
                return false;
        }
    }
    if (!a)
        return false;
    out = a;
    return true;
}

std::string FaultRateText(uint32_t ratePpm)
{
    if (ratePpm >= kFaultRateMax)
        return "100%";
    std::string s = fmt::format("{:.4f}", ratePpm / 10000.0);
    while (!s.empty() && s.back() == '0')
        s.pop_back();
    if (!s.empty() && s.back() == '.')
        s.pop_back();
    return s + "%";
}

bool ParseFaultRate(const std::string& text, uint32_t& outPpm)
{
    std::string t = text;
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back())))
        t.pop_back();
    if (t.empty())
        return false;
    double fraction = 0.0;
    const auto slash = t.find('/');
    char* end = nullptr;
    if (slash != std::string::npos) {
        const std::string a = t.substr(0, slash), b = t.substr(slash + 1);
        const double num = std::strtod(a.c_str(), &end);
        if (a.empty() || *end)
            return false;
        const double den = std::strtod(b.c_str(), &end);
        if (b.empty() || *end || den <= 0.0)
            return false;
        fraction = num / den;
    } else {
        if (t.back() == '%')
            t.pop_back();
        const double pct = std::strtod(t.c_str(), &end);
        if (t.empty() || *end)
            return false;
        fraction = pct / 100.0;
    }
    if (!(fraction >= 0.0 && fraction <= 1.0))
        return false;
    outPpm = static_cast<uint32_t>(std::lround(fraction * kFaultRateMax));
    return true;
}

std::string DescribeBusFault(const BusFaultRule& r)
{
    return fmt::format("${:08X}-${:08X} {} ({} bytes), {} hits", r.start, r.end - 1,
                       FaultAccessLetters(r.access), r.end - r.start, r.hits);
}

std::string DescribeDiskFault(const DiskFaultRule& r)
{
    std::string where = r.drive < 0 ? "any drive" : fmt::format("DF{}", r.drive);
    if (r.cylLo >= 0 || r.cylHi >= 0) {
        const int lo = r.cylLo < 0 ? 0 : r.cylLo;
        if (r.cylHi < 0)
            where += fmt::format(", cylinders {}-", lo);
        else if (r.cylHi == lo)
            where += fmt::format(", cylinder {}", lo);
        else
            where += fmt::format(", cylinders {}-{}", lo, r.cylHi);
    }
    if (r.side >= 0)
        where += fmt::format(", side {}", r.side);
    return fmt::format("{} {} on {}, {} hits", DiskFaultKindName(r.kind), FaultRateText(r.ratePpm),
                       where, r.hits);
}

std::string DescribeLastBusFault(const LastBusFault& l)
{
    if (!l.total)
        return "no bus error raised yet";
    const char* what = l.access == kFaultFetch   ? "fetch"
                       : l.access == kFaultWrite ? "write"
                                                 : "read";
    return fmt::format("{} bus error{} raised; the last: {} of ${:08X} by the instruction at "
                       "${:08X}",
                       l.total, l.total == 1 ? "" : "s", what, l.addr, l.pc);
}

namespace {

json AccessArray(uint32_t a)
{
    json arr = json::array();
    if (a & kFaultRead)
        arr.push_back("read");
    if (a & kFaultWrite)
        arr.push_back("write");
    if (a & kFaultFetch)
        arr.push_back("fetch");
    return arr;
}

bool ReadU32(const json& j, const char* key, uint32_t& out, std::string& error)
{
    if (!j.contains(key))
        return false;
    const json& v = j[key];
    if (v.is_number_unsigned() || (v.is_number_integer() && v.get<int64_t>() >= 0)) {
        const auto n = v.get<uint64_t>();
        if (n > 0xFFFFFFFFull) {
            error = fmt::format("{} is out of range", key);
            return false;
        }
        out = static_cast<uint32_t>(n);
        return true;
    }
    if (v.is_string()) {
        std::string s = v.get<std::string>();
        int base = 10;
        if (!s.empty() && s[0] == '$') {
            s.erase(0, 1);
            base = 16;
        } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            s.erase(0, 2);
            base = 16;
        }
        char* end = nullptr;
        const unsigned long long n = std::strtoull(s.c_str(), &end, base);
        if (s.empty() || *end || n > 0xFFFFFFFFull) {
            error = fmt::format("{}: '{}' is not an address", key, v.get<std::string>());
            return false;
        }
        out = static_cast<uint32_t>(n);
        return true;
    }
    error = fmt::format("{} must be a number or a hex string", key);
    return false;
}

} // namespace

json FaultStatusToJson(const FaultStatus& s)
{
    json bus = json::array();
    for (size_t i = 0; i < s.bus.size(); ++i) {
        const auto& r = s.bus[i];
        bus.push_back({{"id", fmt::format("B{}", i + 1)},
                       {"start", fmt::format("${:08X}", r.start)},
                       {"end", fmt::format("${:08X}", r.end)},
                       {"length", r.end - r.start},
                       {"access", AccessArray(r.access)},
                       {"hits", r.hits}});
    }
    json disk = json::array();
    for (size_t i = 0; i < s.disk.size(); ++i) {
        const auto& r = s.disk[i];
        json e{{"id", fmt::format("D{}", i + 1)},
               {"fault", DiskFaultKindName(r.kind)},
               {"rate", r.ratePpm / static_cast<double>(kFaultRateMax)},
               {"hits", r.hits}};
        e["drive"] = r.drive < 0 ? json(nullptr) : json(r.drive);
        if (r.cylLo >= 0 || r.cylHi >= 0)
            e["cylinders"] = json::array(
                {r.cylLo < 0 ? 0 : r.cylLo, r.cylHi < 0 ? json(nullptr) : json(r.cylHi)});
        e["side"] = r.side < 0 ? json(nullptr) : json(r.side);
        disk.push_back(std::move(e));
    }
    json out{{"supported", s.supported},
             {"bus", std::move(bus)},
             {"disk", std::move(disk)},
             {"seed", s.seed}};
    if (s.last.total)
        out["lastBusError"] = {{"address", fmt::format("${:08X}", s.last.addr)},
                               {"pc", fmt::format("${:08X}", s.last.pc)},
                               {"access", s.last.access == kFaultFetch   ? "fetch"
                                          : s.last.access == kFaultWrite ? "write"
                                                                         : "read"},
                               {"total", s.last.total}};
    return out;
}

bool BusFaultFromJson(const json& j, BusFaultRule& out, std::string& error)
{
    if (!j.is_object()) {
        error = "a bus fault is an object";
        return false;
    }
    BusFaultRule r;
    if (!ReadU32(j, "start", r.start, error)) {
        if (error.empty())
            error = "start is required";
        return false;
    }
    uint32_t end = 0, length = 0;
    if (ReadU32(j, "end", end, error)) {
        if (end <= r.start) {
            error = "end must be past start (end is one past the last byte)";
            return false;
        }
        r.end = end;
    } else if (!error.empty()) {
        return false;
    } else if (ReadU32(j, "length", length, error)) {
        if (!length || static_cast<uint64_t>(r.start) + length > 0x100000000ull) {
            error = "length must be at least 1 and stay inside the 32-bit address space";
            return false;
        }
        r.end = r.start + length;
    } else {
        if (error.empty())
            error = "end or length is required";
        return false;
    }
    if (j.contains("access")) {
        const json& a = j["access"];
        uint32_t access = 0;
        if (a.is_string()) {
            if (!ParseFaultAccess(a.get<std::string>(), access)) {
                error = "access: letters R, W and X";
                return false;
            }
        } else if (a.is_array()) {
            for (const auto& v : a) {
                const std::string s = v.is_string() ? v.get<std::string>() : "";
                if (s == "read")
                    access |= kFaultRead;
                else if (s == "write")
                    access |= kFaultWrite;
                else if (s == "fetch" || s == "execute")
                    access |= kFaultFetch;
                else {
                    error = "access: \"read\", \"write\" or \"fetch\"";
                    return false;
                }
            }
            if (!access) {
                error = "access is empty";
                return false;
            }
        } else {
            error = "access: an array or a string of letters";
            return false;
        }
        r.access = access;
    }
    out = r;
    return true;
}

bool DiskFaultFromJson(const json& j, DiskFaultRule& out, std::string& error)
{
    if (!j.is_object()) {
        error = "a disk fault is an object";
        return false;
    }
    DiskFaultRule r;
    const std::string kind = j.value("fault", std::string());
    if (!LookupDiskFaultKind(kind, r.kind)) {
        error = "fault: \"corrupt\", \"nosync\" or \"dropwrite\"";
        return false;
    }
    if (j.contains("rate")) {
        if (!j["rate"].is_number()) {
            error = "rate: a number from 0 to 1";
            return false;
        }
        const double rate = j["rate"].get<double>();
        if (!(rate >= 0.0 && rate <= 1.0)) {
            error = "rate: a number from 0 to 1";
            return false;
        }
        r.ratePpm = static_cast<uint32_t>(std::lround(rate * kFaultRateMax));
    }
    if (j.contains("drive") && !j["drive"].is_null()) {
        if (!j["drive"].is_number_integer() || j["drive"].get<int>() < 0 ||
            j["drive"].get<int>() > 3) {
            error = "drive: 0-3";
            return false;
        }
        r.drive = j["drive"].get<int>();
    }
    if (j.contains("cylinder")) {
        if (!j["cylinder"].is_number_integer() || j["cylinder"].get<int>() < 0) {
            error = "cylinder: a cylinder number";
            return false;
        }
        r.cylLo = r.cylHi = j["cylinder"].get<int>();
    }
    if (j.contains("cylinders")) {
        const json& c = j["cylinders"];
        if (!c.is_array() || c.size() != 2 || !c[0].is_number_integer() ||
            !(c[1].is_number_integer() || c[1].is_null())) {
            error = "cylinders: [first, last] (last may be null)";
            return false;
        }
        r.cylLo = c[0].get<int>();
        r.cylHi = c[1].is_null() ? -1 : c[1].get<int>();
        if (r.cylLo < 0 || (r.cylHi >= 0 && r.cylHi < r.cylLo)) {
            error = "cylinders: first <= last, both from 0";
            return false;
        }
    }
    if (j.contains("side") && !j["side"].is_null()) {
        if (!j["side"].is_number_integer() || j["side"].get<int>() < 0 ||
            j["side"].get<int>() > 1) {
            error = "side: 0 or 1";
            return false;
        }
        r.side = j["side"].get<int>();
    }
    out = r;
    return true;
}

} // namespace adm::core

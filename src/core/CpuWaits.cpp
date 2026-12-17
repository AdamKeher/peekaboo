#include "CpuWaits.h"

#include <algorithm>
#include <functional>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

namespace adm::core {

namespace cpuwait {

namespace {

struct OwnerInfo
{
    const char* name;
    const char* key;
    int dmaType; // DMARECORD_*
};

OwnerInfo Info(uint8_t code)
{
    switch (code) {
        case Bitplane:
            return {"Bitplane", "bitplane", 6};
        case Refresh:
            return {"Refresh", "refresh", 1};
        case Strobe:
            return {"Strobe", "strobe", 1};
        case Disk:
            return {"Disk", "disk", 8};
        case Audio:
            return {"Audio", "audio", 4};
        case Sprite:
            return {"Sprite", "sprite", 7};
        case Copper:
            return {"Copper", "copper", 3};
        case Blitter:
            return {"Blitter", "blitter", 5};
        case BlitterNasty:
            return {"Blitter (BLTPRI)", "blitterNasty", 5};
        case OtherDma:
            return {"Other DMA", "otherDma", 9};
        case Cpu:
            return {"CPU", "cpu", 2};
        case Unknown:
            return {"Unknown", "unknown", 9};
        default:
            return {"?", "other", 0};
    }
}

} // namespace

const char* OwnerName(uint8_t code) { return Info(code).name; }
const char* OwnerKey(uint8_t code) { return Info(code).key; }
int OwnerDmaRecordType(uint8_t code) { return Info(code).dmaType; }

} // namespace cpuwait

uint8_t CpuWaitReport::OwnerAt(int line, int hpos) const
{
    if (line < 0 || hpos < 0 || hpos >= cpuwait::kHpos)
        return 0;
    const size_t i = static_cast<size_t>(line) * cpuwait::kHpos + static_cast<size_t>(hpos);
    return i < map.size() ? map[i] : 0;
}

double CpuWaitReport::WaitShareOfFrame() const
{
    const double total = static_cast<double>(lines) * 227.0;
    return total > 0 ? waitCck / total : 0.0;
}

bool SummarizeCpuWaits(const cpuwait::RawFrame& raw, size_t maxPcs, CpuWaitReport& out)
{
    if (raw.size != sizeof(cpuwait::RawFrame))
        return false;
    out = CpuWaitReport{};
    out.complete = raw.complete != 0;
    out.frame = raw.frame;
    out.lines = std::min<uint32_t>(raw.lines, cpuwait::kLines);
    out.accesses = raw.accesses;
    out.waited = raw.waited;
    out.waitCck = raw.waitCck;
    out.dataReadCck = raw.kindCck[1];
    out.fetchCck = raw.kindCck[2];
    out.writeCck = raw.kindCck[3];
    std::copy(std::begin(raw.ownerCck), std::end(raw.ownerCck), out.ownerCck.begin());
    out.pcOtherCck = raw.pcOtherCck;

    std::vector<CpuWaitPc> pcs;
    for (int i = 0; i < cpuwait::kPcs; ++i) {
        if (raw.pc[i] != 0 && raw.pcCck[i] != 0)
            pcs.push_back({raw.pc[i] - 1, raw.pcCck[i]});
    }
    std::sort(pcs.begin(), pcs.end(), [](const CpuWaitPc& a, const CpuWaitPc& b) {
        return a.cck != b.cck ? a.cck > b.cck : a.pc < b.pc;
    });
    if (pcs.size() > maxPcs)
        pcs.resize(maxPcs);
    out.topPcs = std::move(pcs);

    out.lineCck.assign(raw.lineCck, raw.lineCck + out.lines);
    out.map.assign(raw.map, raw.map + static_cast<size_t>(out.lines) * cpuwait::kHpos);
    return true;
}

nlohmann::json CpuWaitsToJson(const CpuWaitReport& r, const CpuWaitJsonOptions& opt,
                              const std::function<std::string(uint32_t pc)>* describe)
{
    using nlohmann::json;
    auto pct = [](double part, double whole) {
        return whole > 0 ? static_cast<double>(static_cast<int>(part * 1000.0 / whole + 0.5)) / 10.0
                         : 0.0;
    };
    json owners = json::object();
    for (int c = 1; c < cpuwait::kOwners; ++c) {
        if (r.ownerCck[c] != 0)
            owners[cpuwait::OwnerKey(static_cast<uint8_t>(c))] = r.ownerCck[c];
    }
    json pcs = json::array();
    for (const auto& p : r.topPcs) {
        json e{{"pc", fmt::format("${:08X}", p.pc)},
               {"cck", p.cck},
               {"percent", pct(p.cck, r.waitCck)}};
        if (describe && *describe) {
            const std::string d = (*describe)(p.pc);
            if (!d.empty())
                e["where"] = d;
        }
        pcs.push_back(std::move(e));
    }
    json j{
        {"ok", true},
        {"frame", r.frame},
        {"complete", r.complete},
        {"lines", r.lines},
        {"accesses", r.accesses},
        {"waitedAccesses", r.waited},
        {"waitCck", r.waitCck},
        {"waitPercentOfFrame", pct(r.WaitShareOfFrame(), 1.0)},
        {"byOwner", std::move(owners)},
        {"byAccess", {{"dataRead", r.dataReadCck}, {"fetch", r.fetchCck}, {"write", r.writeCck}}},
        {"topPcs", std::move(pcs)}};
    if (r.pcOtherCck != 0)
        j["unattributedCck"] = r.pcOtherCck;
    if (opt.lines)
        j["lineCck"] = r.lineCck;
    if (opt.spans) {
        // Per line, runs of colour clocks the CPU spent waiting on one owner: [hstart, hend, key].
        json spans = json::array();
        for (uint32_t line = 0; line < r.lines; ++line) {
            if (r.lineCck[line] == 0)
                continue;
            json runs = json::array();
            int start = -1;
            uint8_t owner = 0;
            for (int h = 0; h <= cpuwait::kHpos; ++h) {
                const uint8_t o = h < cpuwait::kHpos ? r.OwnerAt(static_cast<int>(line), h) : 0;
                if (o == owner)
                    continue;
                if (owner != 0)
                    runs.push_back(json::array({start, h - 1, cpuwait::OwnerKey(owner)}));
                owner = o;
                start = h;
            }
            spans.push_back({{"line", line}, {"runs", std::move(runs)}});
        }
        j["spans"] = std::move(spans);
    }
    return j;
}

} // namespace adm::core

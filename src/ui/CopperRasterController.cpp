#include "CopperRasterController.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>

#include <fmt/format.h>

#include <imgui.h>

#include "../core/AmigaScreenMap.h"
#include "../core/CheckpointProfile.h"
#include "../core/Constants.h"
#include "../core/CopperRaster.h"
#include "../core/Logger.h"
#include "../core/RasterFrameMap.h"
#include "DmaColors.h"
#include "RasterOverlaySettings.h"
#include "views/DebuggerView.h"
#include "views/EmulatorView.h"

namespace adm::ui {

void CopperRasterController::Init(EmulatorView* emulatorView, DebuggerView* debuggerView)
{
    m_emulatorView = emulatorView;
    m_debuggerView = debuggerView;
}

// Arms/disarms the core's DMA recording for the raster and releases its texture when off.
// Mode 1 records without PuAE drawing its own overlay into the framebuffer (drawing.c gates that
// on debug_dma > 1), which is the same mode DmaStatsView uses.
void CopperRasterController::SetEnabled(bool enabled)
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (emu && emu->HasDmaDebug() && enabled)
        emu->SetDebugDma(1);

    if (!enabled) {
        m_copperRaster.Reset(); // don't hold a raster-sized buffer while switched off
        if (m_emulatorView) {
            m_emulatorView->SetRasterFrameMode(false);
            m_emulatorView->SetRasterLegendMeasure(nullptr);
        }
        // Deliberately NOT turning debug_dma off here: DmaStatsView may still be open and using
        // it. Whichever consumer closes last leaves it armed, which costs a recording pass and
        // nothing else; both re-arm it every frame anyway.
    }
}

void CopperRasterController::Update(AmigaEmulator* emu, const AmigaEmulator::DmaSlotRecord* records,
                                    int hposCount, int vposCount,
                                    const std::vector<AmigaEmulator::CopperExecEvent>& copperEvents)
{
    if (!emu || !m_debuggerView || !m_emulatorView)
        return;

    const auto& settings = m_debuggerView->GetRasterSettings();
    // CPU wait capture follows the layer, unless something else (CPUWAIT, MCP) turned it on.
    // Asked of the core, not the setting: a machine that has not taken it is given it again.
    const bool wantCpuWaits = settings.enabled && settings.showCpuWaits && emu->HasCpuWaits();
    if (wantCpuWaits && !emu->IsCpuWaitCaptureLive()) {
        if (!emu->IsCpuWaitCapture())
            m_cpuWaitsArmedHere = true;
        emu->SetCpuWaitCapture(true);
    } else if (!wantCpuWaits && m_cpuWaitsArmedHere) {
        emu->SetCpuWaitCapture(false);
        m_cpuWaitsArmedHere = false;
    }
    m_cpuWaits.reset();
    if (wantCpuWaits)
        m_cpuWaits = emu->GetCpuWaits(emu->IsPartialFrame(), 0);

    // The beam view wins over the Copper overlay: they share one raster.
    const bool copperOverlay = settings.copperOverlay && !settings.enabled;
    if (!settings.enabled && !copperOverlay) {
        m_emulatorView->SetRasterFrameMode(false);
        m_emulatorView->SetRasterLegendMeasure(nullptr);
        return;
    }

    // DMA recording is armed on the toggle, but an emulator restart resets debug_dma back to 0.
    // Re-check every frame and recover, the same discipline DmaStatsView uses.
    if (emu->HasDmaDebug() && emu->GetDebugDma() == 0)
        emu->SetDebugDma(1);

    // Hold the last known extent so a frame without a record (recording only just armed) keeps
    // the window geometry steady instead of collapsing the raster to nothing.
    // vposCount is the record BUFFER height (NR_DMA_REC_VPOS = 1000), not the frame height.
    // Derive the real one, or the raster ends up three times too tall and the picture is squashed
    // into a corner of it.
    const int frameLines =
        core::copraster::DeriveFrameHeight(records, hposCount, vposCount, kDefaultFrameLines);
    if (hposCount > 0 && frameLines > 0) {
        m_rasterHposCount = hposCount;
        m_rasterVposCount = frameLines;
    }
    // Before the first record arrives, fall back to a full PAL frame. Only ever transient.
    const int extentH = (m_rasterHposCount > 0)
                            ? m_rasterHposCount
                            : static_cast<int>(adm::core::constants::beam::CCKPerLine);
    const int extentV = (m_rasterVposCount > 0) ? m_rasterVposCount : kDefaultFrameLines;

    const auto smap =
        core::AmigaScreenMap::Build(emu->GetDisplayGeometry(), static_cast<int>(emu->GetWidth()),
                                    static_cast<int>(emu->GetHeight()));
    const auto map = core::RasterFrameMap::Build(smap, extentH, extentV);
    if (!map.valid) {
        m_emulatorView->SetRasterFrameMode(false);
        m_emulatorView->SetRasterLegendMeasure(nullptr);
        return;
    }

    auto& opt = m_copperRaster.MutableOptions();
    if (copperOverlay) {
        // ENGINE9000's Copper visualiser: the beam view's layout, the instructions and nothing
        // else, opaque.
        opt.showCopper = true;
        opt.showCopperWakes = true;
        opt.showWaitSpans = false;
        opt.showCopperWanted = false;
        opt.showBlanking = false;
        opt.showGeometryEvents = false;
        opt.channelMask = 0;
        opt.showCpuWaits = false;
    } else {
        opt.showCopper = settings.showCopper;
        opt.showCopperWakes = false;
        opt.showWaitSpans = settings.showWaitSpans;
        opt.showCopperWanted = settings.showCopperWanted;
        opt.showBlanking = settings.showBlanking;
        opt.showGeometryEvents = settings.showGeometryEvents;
        opt.channelMask = settings.channelMask;
        opt.showCpuWaits = settings.showCpuWaits;
    }
    // Dim the region the beam had not reached when stopped mid-frame, matching the scrubber.
    opt.breakLRef =
        emu->IsPartialFrame()
            ? (static_cast<uint32_t>(emu->GetBreakVpos()) * adm::core::constants::beam::CCKPerLine +
               static_cast<uint32_t>(emu->GetBreakHpos()))
            : UINT32_MAX;
    m_copperRaster.SetOpacity(copperOverlay ? 1.0f : settings.opacity);

    core::copraster::Input in;
    in.records = records;
    in.hposCount = hposCount;
    in.vposCount = (records && frameLines > 0) ? frameLines : vposCount;
    in.copperEvents = copperEvents.empty() ? nullptr : copperEvents.data();
    in.copperEventCount = static_cast<int>(copperEvents.size());
    // With no DMA record the copper layer still needs to know how tall the frame is.
    if (in.vposCount == 0)
        in.vposCount = extentV;
    if (m_cpuWaits && !m_cpuWaits->map.empty()) {
        in.cpuWaitMap = m_cpuWaits->map.data();
        in.cpuWaitLines = static_cast<int>(m_cpuWaits->lines);
        in.cpuWaitStride = core::cpuwait::kHpos;
    }

    m_copperRaster.Update(map, in);
    m_debuggerView->SetRasterStats(m_copperRaster.GetCopperCellCount(),
                                   m_copperRaster.GetDmaCellCount());
    m_debuggerView->SetRasterGeometry(map);

    // Log the layout once whenever it changes. "The picture is the wrong size" is otherwise an
    // unattributable complaint; these are the six numbers that determine it.
    static int lastCC = -1, lastLines = -1, lastW = -1, lastH = -1;
    const int curW = static_cast<int>(map.imageWidthCC);
    const int curH = static_cast<int>(map.imageHeightLines);
    if (map.rasterCC != lastCC || map.rasterLines != lastLines || curW != lastW || curH != lastH) {
        lastCC = map.rasterCC;
        lastLines = map.rasterLines;
        lastW = curW;
        lastH = curH;
        core::Logger::Info(
            "Raster: beam {}x{} cc, image {:.1f}x{:.1f} cc @ ({:.1f},{:.1f}), "
            "shrink x{:.2f}/{:.2f}; tex {}x{} geom fullW={} fullH={} cropX={} cropY={} "
            "vlb={} yadj={}",
            map.rasterCC, map.rasterLines, map.imageWidthCC, map.imageHeightLines, map.imageLeftCC,
            map.imageTopLine, map.RasterToImageX(), map.RasterToImageY(), emu->GetWidth(),
            emu->GetHeight(), emu->GetDisplayGeometry().fullW, emu->GetDisplayGeometry().fullH,
            emu->GetDisplayGeometry().cropX, emu->GetDisplayGeometry().cropY,
            emu->GetDisplayGeometry().visibleLeftBorder, emu->GetDisplayGeometry().frameYAdjust);
    }

    // Both modes lay the frame out the same way: the picture inset in the whole beam, so a mark
    // in the blanking has somewhere to be, and a legend the emulator window makes room for beside
    // the raster or under it.
    m_emulatorView->SetRasterFrameMap(map);
    m_emulatorView->SetRasterFrameMode(true);
    m_emulatorView->SetRasterLegendMeasure(
        [this](bool column, ImVec2 avail) { return MeasureLegend(column, avail); });
}

bool CopperRasterController::IsCopperOverlayMode() const
{
    if (!m_debuggerView)
        return false;
    const auto& settings = m_debuggerView->GetRasterSettings();
    return settings.copperOverlay && !settings.enabled;
}

int CopperRasterController::NearestCopperMark(ImVec2 pos, ImVec2 rasterMin, ImVec2 rasterMax,
                                              int& outCC, int& outLine, ImVec2& outMin,
                                              ImVec2& outMax) const
{
    const auto& result = m_copperRaster.GetResult();
    if (result.width <= 0 || result.height <= 0)
        return -1;
    const float cellW = (rasterMax.x - rasterMin.x) / static_cast<float>(result.width);
    const float cellH = (rasterMax.y - rasterMin.y) / static_cast<float>(result.height);
    if (cellW <= 0.0f || cellH <= 0.0f)
        return -1;

    constexpr float kReach = 6.0f; // pixels
    const int col = static_cast<int>(std::floor((pos.x - rasterMin.x) / cellW));
    const int row = static_cast<int>(std::floor((pos.y - rasterMin.y) / cellH));
    const int reachX = std::max(1, static_cast<int>(std::ceil(kReach / cellW)));
    const int reachY = std::max(1, static_cast<int>(std::ceil(kReach / cellH)));

    int best = -1;
    float bestDist = kReach * kReach;
    for (int r = std::max(row - reachY, 0); r <= std::min(row + reachY, result.height - 1); ++r) {
        // A column past the end of the Agnus line is the next line's leading clock (see
        // CopperRasterOverlay::CellAt): look the cell up where it really is.
        const int lineCC = (result.LineCCAt(r) > 0) ? result.LineCCAt(r) : result.width;
        for (int c = std::max(col - reachX, 0); c <= std::min(col + reachX, result.width - 1);
             ++c) {
            const bool wrapped = c >= lineCC && r + 1 < result.height;
            const int cc = wrapped ? c - lineCC : c;
            const int line = wrapped ? r + 1 : r;
            const auto* cell = result.At(cc, line);
            if (!cell || cell->copperEvent < 0)
                continue;
            const float x0 = rasterMin.x + static_cast<float>(c) * cellW;
            const float y0 = rasterMin.y + static_cast<float>(r) * cellH;
            const float dx = std::max({x0 - pos.x, 0.0f, pos.x - (x0 + cellW)});
            const float dy = std::max({y0 - pos.y, 0.0f, pos.y - (y0 + cellH)});
            const float dist = dx * dx + dy * dy;
            if (dist <= bestDist) {
                bestDist = dist;
                best = cell->copperEvent;
                outCC = cc;
                outLine = line;
                outMin = ImVec2(x0, y0);
                outMax = ImVec2(x0 + cellW, y0 + cellH);
            }
        }
    }
    return best;
}

namespace {

struct LegendEntry
{
    const char* label;
    core::copraster::CopClass cls;
};

// ENGINE9000's legend, with WAIT and SKIP apart as the raster draws them.
constexpr LegendEntry kCopperClasses[] = {
    {"WAIT", core::copraster::CopClass::Wait},
    {"SKIP", core::copraster::CopClass::Skip},
    {"MOVE SPR*", core::copraster::CopClass::MoveSprite},
    {"MOVE BLT*", core::copraster::CopClass::MoveBlitter},
    {"MOVE BPL*PT*", core::copraster::CopClass::MoveBplPtr},
    {"MOVE COLOR*", core::copraster::CopClass::MoveColor},
    {"MOVE other", core::copraster::CopClass::MoveOther},
};

// The Display window's channel order, so the legend reads like its checkboxes.
constexpr int kDmaLegendOrder[] = {
    AmigaEmulator::kDmaRecordBitplane, AmigaEmulator::kDmaRecordCopper,
    AmigaEmulator::kDmaRecordBlitter,  AmigaEmulator::kDmaRecordSprite,
    AmigaEmulator::kDmaRecordCpu,      AmigaEmulator::kDmaRecordAudio,
    AmigaEmulator::kDmaRecordDisk,     AmigaEmulator::kDmaRecordRefresh,
    AmigaEmulator::kDmaRecordConflict};

// The CPU wait layer has no colour of its own: each wait is drawn in the colour of the channel
// that held the bus, so its swatch is a few of those side by side.
constexpr int kHolderStripes[] = {AmigaEmulator::kDmaRecordBitplane,
                                  AmigaEmulator::kDmaRecordCopper, AmigaEmulator::kDmaRecordBlitter,
                                  AmigaEmulator::kDmaRecordSprite};

struct LegendItem
{
    const char* label = nullptr;
    uint32_t colour = 0;
    bool on = true;
    bool holder = false; // the CPU wait layer: kHolderStripes rather than `colour`
};

constexpr int kLegendMaxItems = 9;
constexpr int kLegendMaxSections = 3;

struct LegendSection
{
    const char* heading = nullptr;
    LegendItem items[kLegendMaxItems];
    int count = 0;

    void Add(const char* label, uint32_t colour, bool on, bool holder = false)
    {
        if (count < kLegendMaxItems)
            items[count++] = LegendItem{label, colour, on, holder};
    }
};

struct LegendSet
{
    LegendSection sections[kLegendMaxSections];
    int count = 0;
};

LegendSet CopperOverlayLegend(const core::copraster::Palette& pal)
{
    LegendSet set;
    set.count = 1;
    auto& copper = set.sections[0];
    copper.heading = "Copper";
    for (const auto& e : kCopperClasses)
        copper.Add(e.label, pal.copper[static_cast<size_t>(e.cls)], true);
    return set;
}

// Every layer the beam view can draw, each `on` as the Display window has it, so the box is the
// same size whichever are switched on.
LegendSet BeamViewLegend(const core::copraster::Palette& pal, const RasterSettings& rs)
{
    LegendSet set;
    set.count = 3;
    auto& copper = set.sections[0];
    copper.heading = "Copper";
    for (const auto& e : kCopperClasses)
        copper.Add(e.label, pal.copper[static_cast<size_t>(e.cls)], rs.showCopper);
    copper.Add("WAIT stall", pal.waitSpan, rs.showCopper && rs.showWaitSpans);
    copper.Add("Bus denied", pal.copperWanted, rs.showCopper && rs.showCopperWanted);

    auto& dma = set.sections[1];
    dma.heading = "DMA";
    for (const int type : kDmaLegendOrder)
        dma.Add(DmaTypeLabel(type), pal.channel[type], (rs.channelMask & (1u << type)) != 0);

    auto& beam = set.sections[2];
    beam.heading = "Beam";
    beam.Add("Blanking", pal.blanking, rs.showBlanking);
    beam.Add("Sync", pal.sync, rs.showBlanking);
    beam.Add("DDF", pal.ddfMark, rs.showGeometryEvents);
    beam.Add("DIW", pal.diwMark, rs.showGeometryEvents);
    beam.Add("CPU wait", 0, rs.showCpuWaits, true);
    return set;
}

constexpr float kLegendPad = 6.0f;
constexpr float kLegendGapX = 12.0f;      // between entries on a row
constexpr float kLegendGapY = 4.0f;       // between rows
constexpr float kLegendSectionGap = 8.0f; // between sections stacked in a column
constexpr float kLegendColumnGap = 16.0f; // between the columns a tall legend wraps into

float LegendSwatch() { return std::max(8.0f, ImGui::GetTextLineHeight() - 4.0f); }

float LegendItemWidth(const LegendItem& item)
{
    return LegendSwatch() + 6.0f + ImGui::CalcTextSize(item.label).x;
}

struct LegendLayout
{
    ImVec2 size;
    ImVec2 heading[kLegendMaxSections];
    ImVec2 item[kLegendMaxSections][kLegendMaxItems];
};

// As a column (beside the raster), the sections are stacked, each heading over its entries, and
// wrap into another column where `limit`, the height there is, runs out; a section is never split.
// As rows (under the raster), a section is a line: its heading, in a column of headings, then its
// entries, wrapping at `limit`, the width there is. Positions are from the box's top left.
//
// Laid out again against the size it came to, it comes out the same: that is how DrawLegend finds
// the positions the measure used, from the box alone.
LegendLayout LayoutLegend(const LegendSet& set, bool column, float limit)
{
    LegendLayout out{};
    const float step = ImGui::GetTextLineHeight() + kLegendGapY;
    if (column) {
        float x = kLegendPad;
        float y = kLegendPad;
        float columnW = 0.0f;
        float bottom = kLegendPad;
        bool columnEmpty = true;
        for (int s = 0; s < set.count; ++s) {
            const auto& sec = set.sections[s];
            const float blockH = static_cast<float>(sec.count + 1) * step - kLegendGapY;
            float blockW = ImGui::CalcTextSize(sec.heading).x;
            for (int i = 0; i < sec.count; ++i)
                blockW = std::max(blockW, LegendItemWidth(sec.items[i]));
            if (!columnEmpty && y + kLegendSectionGap + blockH > limit - kLegendPad) {
                x += columnW + kLegendColumnGap;
                y = kLegendPad;
                columnW = 0.0f;
                columnEmpty = true;
            }
            if (!columnEmpty)
                y += kLegendSectionGap;
            out.heading[s] = ImVec2(x, y);
            for (int i = 0; i < sec.count; ++i)
                out.item[s][i] = ImVec2(x, y + static_cast<float>(i + 1) * step);
            y += blockH;
            bottom = std::max(bottom, y);
            columnW = std::max(columnW, blockW);
            columnEmpty = false;
        }
        out.size = ImVec2(x + columnW + kLegendPad, bottom + kLegendPad);
        return out;
    }

    float headingW = 0.0f;
    for (int s = 0; s < set.count; ++s)
        headingW = std::max(headingW, ImGui::CalcTextSize(set.sections[s].heading).x);
    const float x0 = kLegendPad + headingW + kLegendGapX;
    float y = kLegendPad;
    float right = x0;
    for (int s = 0; s < set.count; ++s) {
        const auto& sec = set.sections[s];
        out.heading[s] = ImVec2(kLegendPad, y);
        float x = x0;
        for (int i = 0; i < sec.count; ++i) {
            const float w = LegendItemWidth(sec.items[i]);
            if (x > x0 && x + w > limit - kLegendPad) {
                x = x0;
                y += step;
            }
            out.item[s][i] = ImVec2(x, y);
            right = std::max(right, x + w);
            x += w + kLegendGapX;
        }
        y += step;
    }
    out.size = ImVec2(right + kLegendPad, y - kLegendGapY + kLegendPad);
    return out;
}

ImU32 LegendBlend(ImU32 under, uint32_t over)
{
    const ImVec4 a = ImGui::ColorConvertU32ToFloat4(under);
    const ImVec4 b = ImGui::ColorConvertU32ToFloat4(static_cast<ImU32>(over));
    const float t = b.w;
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1.0f));
}

} // namespace

ImVec2 CopperRasterController::MeasureLegend(bool column, ImVec2 avail) const
{
    if (!m_debuggerView)
        return ImVec2(0.0f, 0.0f);
    const float limit = column ? avail.y : avail.x;
    const auto& pal = m_copperRaster.GetPalette();
    const ImVec2 copper = LayoutLegend(CopperOverlayLegend(pal), column, limit).size;
    const ImVec2 beam =
        LayoutLegend(BeamViewLegend(pal, m_debuggerView->GetRasterSettings()), column, limit).size;
    return ImVec2(std::max(copper.x, beam.x), std::max(copper.y, beam.y));
}

void CopperRasterController::DrawLegend(ImDrawList* dl, bool copperMode) const
{
    ImVec2 boxMin;
    ImVec2 boxMax;
    bool column = false;
    if (!m_debuggerView || !m_emulatorView ||
        !m_emulatorView->GetRasterLegendRect(boxMin, boxMax, column))
        return;

    const auto& pal = m_copperRaster.GetPalette();
    const LegendSet set = copperMode ? CopperOverlayLegend(pal)
                                     : BeamViewLegend(pal, m_debuggerView->GetRasterSettings());
    // The box is the larger legend's; the smaller one sits in it padded out.
    const LegendLayout layout =
        LayoutLegend(set, column, column ? boxMax.y - boxMin.y : boxMax.x - boxMin.x);

    const float lineH = ImGui::GetTextLineHeight();
    const float swatch = LegendSwatch();
    const ImU32 boxBg = IM_COL32(16, 16, 18, 230);
    // Translucent layers (blanking, WAIT stalls) are shown as they land on a mid-grey picture.
    const ImU32 swatchUnder = IM_COL32(110, 110, 110, 255);

    dl->AddRectFilled(boxMin, boxMax, boxBg);
    dl->AddRect(boxMin, boxMax, IM_COL32(72, 72, 80, 255));
    for (int s = 0; s < set.count; ++s) {
        const auto& sec = set.sections[s];
        dl->AddText(ImVec2(boxMin.x + layout.heading[s].x, boxMin.y + layout.heading[s].y),
                    IM_COL32(150, 150, 160, 255), sec.heading);
        for (int i = 0; i < sec.count; ++i) {
            const auto& item = sec.items[i];
            const ImVec2 at(boxMin.x + layout.item[s][i].x, boxMin.y + layout.item[s][i].y);
            const ImVec2 s0(at.x, at.y + (lineH - swatch) * 0.5f);
            const ImVec2 s1(s0.x + swatch, s0.y + swatch);
            if (item.holder) {
                const float stripe = swatch / static_cast<float>(std::size(kHolderStripes));
                for (size_t k = 0; k < std::size(kHolderStripes); ++k)
                    dl->AddRectFilled(ImVec2(s0.x + stripe * static_cast<float>(k), s0.y),
                                      ImVec2(s0.x + stripe * static_cast<float>(k + 1), s1.y),
                                      static_cast<ImU32>(pal.channel[kHolderStripes[k]]) |
                                          IM_COL32_A_MASK);
            } else {
                dl->AddRectFilled(s0, s1, LegendBlend(swatchUnder, item.colour));
            }
            if (!item.on)
                dl->AddRectFilled(s0, s1, IM_COL32(16, 16, 18, 190));
            dl->AddRect(s0, s1, item.on ? IM_COL32(220, 220, 220, 255) : IM_COL32(80, 80, 88, 255));
            dl->AddText(ImVec2(s1.x + 6.0f, at.y),
                        item.on ? IM_COL32(232, 232, 236, 255) : IM_COL32(110, 110, 118, 255),
                        item.label);
        }
    }
}

void CopperRasterController::DrawOverlay(ImDrawList* dl, ImVec2 rasterMin, ImVec2 rasterMax,
                                         ImVec2 imgMin, ImVec2 imgMax)
{
    (void)imgMin;
    (void)imgMax;
    if (!m_debuggerView)
        return;
    const bool copperMode = IsCopperOverlayMode();
    if (!m_debuggerView->IsRasterOverlayVisible() && !copperMode)
        return;

    m_copperRaster.Draw(dl, rasterMin, rasterMax);

    // The scrubber playhead sweeps the raster as it is dragged -- the beam position made
    // physical, which is the whole reason to lay the frame out two-dimensionally.
    m_copperRaster.SetPlayheadLRef(m_debuggerView->GetScrubberLRef());
    m_copperRaster.DrawMarkers(dl, rasterMin, rasterMax);
    DrawLegend(dl, copperMode);
    if (!copperMode)
        DrawCheckpoints(dl, rasterMin, rasterMax);

    // Submitted unconditionally: an ImGui popup must be begun every frame from the window that
    // opened it, and the hover gate below returns early as soon as the mouse leaves the raster.
    DrawContextMenu();

    // Hit-testing. The overlay only reacts while the emulator window is actually hovered, so it
    // cannot steal input from a window drawn over the top of it.
    if (!ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
        return;

    int cc = -1, line = -1;
    const auto* cell =
        m_copperRaster.CellAt(ImGui::GetIO().MousePos, rasterMin, rasterMax, cc, line);
    if (copperMode) {
        // A mark is a colour clock wide and a line tall, a pixel or two on screen: the nearest
        // one within reach answers rather than only the exact cell under the cursor.
        int markCC = -1, markLine = -1;
        ImVec2 markMin, markMax;
        if (NearestCopperMark(ImGui::GetIO().MousePos, rasterMin, rasterMax, markCC, markLine,
                              markMin, markMax) >= 0) {
            cc = markCC;
            line = markLine;
            cell = m_copperRaster.GetResult().At(cc, line);
            dl->AddRect(ImVec2(markMin.x - 2.0f, markMin.y - 2.0f),
                        ImVec2(markMax.x + 2.0f, markMax.y + 2.0f), IM_COL32(255, 255, 255, 255),
                        0.0f, 0, 1.5f);
        }
    }
    if (cc < 0 || line < 0)
        return;

    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (!ImGui::IsPopupOpen(kRasterContextPopup))
        DrawTooltip(cc, line);

    const uint32_t lRef = static_cast<uint32_t>(line) * adm::core::constants::beam::CCKPerLine + cc;

    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        // JumpToLRef is the hub: scrubber, copper trace, disassembly and the display crosshair
        // all follow. A copper cell additionally opens the trace on that exact instruction.
        m_debuggerView->JumpToLRef(lRef);
        if (cell && cell->copperEvent >= 0)
            m_debuggerView->JumpToCopperTrace(lRef);
    }

    // Right-click opens a context menu rather than arming immediately: a one-shot beam breakpoint
    // stops the machine, which is too abrupt to trigger on a stray click, and the menu also makes
    // the feature discoverable. The clicked cell is latched because the mouse will have moved by
    // the time the popup is used.
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        m_rasterCtxLine = line;
        m_rasterCtxCC = cc;
        ImGui::OpenPopup(kRasterContextPopup);
    }
}

namespace {

ImU32 CheckpointColor(int index)
{
    // Neighbouring checkpoints get well-separated hues.
    const float hue = std::fmod(static_cast<float>(index) * 0.618034f, 1.0f);
    return ImColor::HSV(hue, 0.55f, 1.0f);
}

} // namespace

void CopperRasterController::DrawCheckpoints(ImDrawList* dl, ImVec2 rasterMin, ImVec2 rasterMax)
{
    if (!dl || !m_debuggerView->GetRasterSettings().showCheckpoints)
        return;
    const int lines = m_copperRaster.Lines();
    if (lines <= 0)
        return;
    m_pxPerLine = std::max((rasterMax.y - rasterMin.y) / static_cast<float>(lines), 0.01f);
    const auto& table = m_debuggerView->GetCheckpointProfile().Checkpoints();

    struct Mark
    {
        int index;
        int line;
    };
    std::vector<Mark> marks;
    for (int i = 0; i < core::CheckpointProfile::kSlots; ++i)
        if (table[i].seen && table[i].line.count > 0)
            marks.push_back({i, static_cast<int>(table[i].line.last)});
    std::sort(marks.begin(), marks.end(),
              [](const Mark& a, const Mark& b) { return a.line < b.line; });

    constexpr float kBarW = 4.0f;
    float labelBottom = rasterMin.y; // labels stack downwards when lines crowd
    for (const Mark& m : marks) {
        const core::CheckpointEntry& e = table[m.index];
        const ImU32 col = CheckpointColor(m.index);
        float top = 0, bottom = 0;
        if (m.line >= lines || !m_copperRaster.LineSpan(m.line, rasterMin, rasterMax, top, bottom))
            continue;

        // Where it is written moves from loop to loop: shade the range it has been written on.
        if (e.line.max > e.line.min) {
            float t0 = 0, b0 = 0, t1 = 0, b1 = 0;
            const int hi = std::min(static_cast<int>(e.line.max), lines - 1);
            if (m_copperRaster.LineSpan(static_cast<int>(e.line.min), rasterMin, rasterMax, t0,
                                        b0) &&
                m_copperRaster.LineSpan(hi, rasterMin, rasterMax, t1, b1))
                dl->AddRectFilled({rasterMin.x, t0}, {rasterMax.x, b1},
                                  (col & 0x00FFFFFFu) | (28u << IM_COL32_A_SHIFT));
        }

        // The phase it starts: a bar down the left edge for as many lines as it lasted, carried
        // over to the top when it runs past the end of the frame.
        if (e.cycles.count > 0) {
            const int span = static_cast<int>(std::lround(static_cast<double>(e.cycles.last) /
                                                          core::CheckpointProfile::kCckPerLine));
            int from = m.line;
            int left = std::max(span, 1);
            for (int pass = 0; pass < 2 && left > 0; ++pass) {
                const int to = std::min(from + left, lines);
                float t0 = 0, b0 = 0, t1 = 0, b1 = 0;
                if (to > from && m_copperRaster.LineSpan(from, rasterMin, rasterMax, t0, b0) &&
                    m_copperRaster.LineSpan(to - 1, rasterMin, rasterMax, t1, b1))
                    dl->AddRectFilled({rasterMin.x, t0}, {rasterMin.x + kBarW, b1},
                                      (col & 0x00FFFFFFu) | (150u << IM_COL32_A_SHIFT));
                left -= to - from;
                from = 0;
            }
        }

        dl->AddLine({rasterMin.x, top}, {rasterMax.x, top}, col, 1.5f);

        std::string label = core::CheckpointLabel(e, m.index);
        if (e.cycles.count > 0)
            label += fmt::format("  {:.1f} lines", static_cast<double>(e.cycles.Average()) /
                                                       core::CheckpointProfile::kCckPerLine);
        const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
        ImVec2 p{rasterMin.x + kBarW + 4.0f, std::max(top - ts.y - 2.0f, labelBottom)};
        dl->AddRectFilled({p.x - 2.0f, p.y}, {p.x + ts.x + 2.0f, p.y + ts.y},
                          IM_COL32(0, 0, 0, 170));
        dl->AddText(p, col, label.c_str());
        labelBottom = p.y + ts.y;
    }
}

void CopperRasterController::CheckpointTooltipLines(int line)
{
    if (!m_debuggerView->GetRasterSettings().showCheckpoints)
        return;
    const auto& table = m_debuggerView->GetCheckpointProfile().Checkpoints();
    const int64_t slack = static_cast<int64_t>(std::ceil(4.0f / m_pxPerLine));
    bool first = true;
    for (int i = 0; i < core::CheckpointProfile::kSlots; ++i) {
        const core::CheckpointEntry& e = table[i];
        if (!e.seen || e.line.count == 0 || static_cast<int64_t>(e.line.min) - slack > line ||
            static_cast<int64_t>(e.line.max) + slack < line)
            continue;
        if (first) {
            ImGui::Separator();
            first = false;
        }
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(CheckpointColor(i)), "%s",
                           core::CheckpointLabel(e, i).c_str());
        ImGui::SameLine();
        if (e.line.min == e.line.max)
            ImGui::TextDisabled("written on line %llu",
                                static_cast<unsigned long long>(e.line.last));
        else
            ImGui::TextDisabled("written on lines %llu-%llu (last %llu)",
                                static_cast<unsigned long long>(e.line.min),
                                static_cast<unsigned long long>(e.line.max),
                                static_cast<unsigned long long>(e.line.last));
        if (e.cycles.count > 0)
            ImGui::TextDisabled(
                "  phase %.1f lines avg (%.1f-%.1f), %llu CCK last",
                static_cast<double>(e.cycles.Average()) / core::CheckpointProfile::kCckPerLine,
                static_cast<double>(e.cycles.min) / core::CheckpointProfile::kCckPerLine,
                static_cast<double>(e.cycles.max) / core::CheckpointProfile::kCckPerLine,
                static_cast<unsigned long long>(e.cycles.last));
    }
}

void CopperRasterController::DrawContextMenu()
{
    if (!ImGui::BeginPopup(kRasterContextPopup))
        return;

    const int line = m_rasterCtxLine;
    const int cc = m_rasterCtxCC;
    ImGui::TextDisabled("Line %d, Clock %d", line, cc);
    ImGui::Separator();

    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    const bool beamAvail = emu && emu->HasBeamBreak();

    ImGui::BeginDisabled(!beamAvail);
    char label[96];
    snprintf(label, sizeof(label), "Break at line %d, clock %d", line, cc);
    if (ImGui::MenuItem(label)) {
        // Goes through BreakpointModel::SetBeamBreak — the same call the Breakpoints window's own
        // controls use — so the armed breakpoint shows up there rather than being set invisibly.
        m_debuggerView->SetBeamBreakAt(line, cc);
        m_debuggerView->RevealBreakpointsWindow();
    }
    snprintf(label, sizeof(label), "Break anywhere on line %d", line);
    if (ImGui::MenuItem(label)) {
        m_debuggerView->SetBeamBreakAt(line, -1);
        m_debuggerView->RevealBreakpointsWindow();
    }
    ImGui::EndDisabled();
    if (!beamAvail)
        ImGui::TextDisabled("(needs a rebuilt core)");

    int curVpos = -1, curHpos = -1;
    m_debuggerView->GetBeamBreak(curVpos, curHpos);
    if (curVpos >= 0) {
        ImGui::Separator();
        if (curHpos >= 0)
            ImGui::TextDisabled("Armed: line %d, clock %d", curVpos, curHpos);
        else
            ImGui::TextDisabled("Armed: line %d", curVpos);
        if (ImGui::MenuItem("Clear beam breakpoint")) {
            m_debuggerView->SetBeamBreakAt(-1, -1);
            m_debuggerView->RevealBreakpointsWindow();
        }
    }

    ImGui::Separator();
    if (ImGui::MenuItem("Open Breakpoints window"))
        m_debuggerView->RevealBreakpointsWindow();

    ImGui::EndPopup();
}

void CopperRasterController::DrawTooltip(int cc, int line)
{
    const auto& result = m_copperRaster.GetResult();
    const auto* cell = result.At(cc, line);
    const uint32_t lRef = static_cast<uint32_t>(line) * adm::core::constants::beam::CCKPerLine + cc;

    // A wake mark says so first; the WAIT's own description is appended to the same tooltip
    // (a second BeginTooltip in a frame adds to the first), and its line and clock are where it
    // was fetched.
    if (cell && cell->copperWake) {
        ImGui::BeginTooltip();
        ImGui::Text("WAIT woke: line %d, clock %d", line, cc);
        ImGui::Separator();
        ImGui::EndTooltip();
    }

    // A copper cell defers entirely to the Copper trace's own tooltip, so the raster and the
    // trace can never describe the same instruction differently.
    if (cell && cell->copperEvent >= 0 &&
        m_debuggerView->DrawCopperEventTooltip(cell->copperEvent, lRef))
        return;

    ImGui::BeginTooltip();
    ImGui::Text("Line %d, Clock %d  \xc2\xb7  L%07X", line, cc, lRef);
    CheckpointTooltipLines(line);

    if (cell && cell->dmaType != 0) {
        ImGui::Separator();
        ImVec4 col = ImGui::ColorConvertU32ToFloat4(ui::DmaTypeColor(cell->dmaType));
        ImGui::ColorButton("##ch", col,
                           ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoBorder,
                           ImVec2(12, 12));
        ImGui::SameLine();
        ImGui::TextUnformatted(ui::DmaTypeLabel(cell->dmaType));

        // The record carries the register and address the slot touched; both are worth more
        // than the channel name on its own.
        if (cell->dmaSlot >= 0) {
            const AmigaEmulator::DmaSlotRecord* records = nullptr;
            int hp = 0, vp = 0;
            auto* emu = m_emulatorView->GetEmulator();
            const bool ok =
                emu && (emu->IsPartialFrame()
                            ? emu->GetDmaRecordLive(
                                  const_cast<AmigaEmulator::DmaSlotRecord**>(&records), hp, vp)
                            : emu->GetDmaRecord(
                                  const_cast<AmigaEmulator::DmaSlotRecord**>(&records), hp, vp));
            if (ok && records) {
                const auto& r = records[cell->dmaSlot];
                if (r.reg != 0xFFFF)
                    ImGui::Text("Register: $%03X", r.reg & 0x1FFu);
                ImGui::Text("Address:  $%08X", r.addr);
            }
        }
    } else {
        ImGui::TextDisabled("Bus idle");
    }

    if (cell && cell->waitBlocked)
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f), "Copper stalled on a WAIT");
    if (cell && cell->copperWanted)
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.0f, 1.0f), "Copper wanted the bus, denied");
    if (cell && cell->cpuWaitOwner != 0)
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f), "CPU waited for the bus: %s",
                           core::cpuwait::OwnerName(cell->cpuWaitOwner));

    ImGui::Separator();
    ImGui::TextDisabled("Click to sync all windows here \xc2\xb7 right-click to break");
    ImGui::EndTooltip();
}

} // namespace adm::ui

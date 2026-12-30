#include "BitplaneDisplayView.h"

#include <glad/glad.h>
#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include "../../core/AmigaCustom.h"
#include "../../core/AmigaScreenMap.h"
#include "../../core/IndexFrame.h"
#include "../../core/PaletteUsage.h"
#include "../AddressLink.h"
#include "../HyperlinkText.h"
#include "../IconsFontAwesome6.h"
#include "../Magnifier.h"
#include "EmulatorView.h"

namespace adm::ui {

namespace {

constexpr ImU32 kActiveDot = IM_COL32(90, 220, 110, 255);
constexpr ImU32 kMaskedDot = IM_COL32(255, 190, 60, 255);
constexpr ImU32 kIdleDot = IM_COL32(105, 105, 105, 255);
constexpr ImU32 kCrosshair = IM_COL32(255, 255, 100, 150);

// A picture to lay the tiles out by before there is a frame: a PAL lores screen.
constexpr int kPlaceholderWidth = 320;
constexpr int kPlaceholderHeight = 256;

GLuint UploadRgba(GLuint existing, int w, int h, const uint8_t* rgba, int prevW, int prevH)
{
    GLuint tex = existing;
    if (!tex) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, tex);
    }
    if (existing && w == prevW && h == prevH)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    else
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

const char* ResolutionName(int pixelsPerLores)
{
    return pixelsPerLores >= 4 ? "SUPERHIRES" : pixelsPerLores == 2 ? "HIRES" : "LORES";
}

} // namespace

BitplaneDisplayView::BitplaneDisplayView(EmulatorView* emulatorView) : m_emulatorView(emulatorView)
{
}

BitplaneDisplayView::~BitplaneDisplayView() { FreeTextures(); }

void BitplaneDisplayView::Clear()
{
    m_frame = {};
    m_state = State::NotRunning;
    m_builtValid = false;
    m_hoverX = m_hoverY = m_lastHoverX = m_lastHoverY = -1;
}

void BitplaneDisplayView::FreeTextures()
{
    for (int i = 0; i < kTiles; ++i) {
        if (m_tex[i])
            glDeleteTextures(1, &m_tex[i]);
        m_tex[i] = 0;
        m_texW[i] = m_texH[i] = 0;
    }
}

// ---------------------------------------------------------------------------
// Preferences
// ---------------------------------------------------------------------------

void BitplaneDisplayView::SetUserPreferences(core::UserPreferences* preferences)
{
    m_userPreferences = preferences;
    if (m_userPreferences)
        ApplyPreferences(m_userPreferences->Get().bitplaneDisplay);
}

core::UserPreferences::Preferences::BitplaneDisplayPrefs
BitplaneDisplayView::CurrentPreferences() const
{
    // The tab the window shows is the window's to keep; start from what is stored.
    core::UserPreferences::Preferences::BitplaneDisplayPrefs p;
    if (m_userPreferences)
        p = m_userPreferences->Get().bitplaneDisplay;
    p.palette = m_palette;
    p.fitToWindow = m_fitToWindow;
    p.zoom = m_zoom;
    p.lockAspect = m_lockAspect;
    p.magnifier = m_magnifier;
    return p;
}

void BitplaneDisplayView::ApplyPreferences(
    const core::UserPreferences::Preferences::BitplaneDisplayPrefs& p)
{
    m_palette = p.palette;
    m_fitToWindow = p.fitToWindow;
    m_zoom = std::clamp(p.zoom, 0.25f, 8.0f);
    m_lockAspect = p.lockAspect;
    m_magnifier = p.magnifier;
}

// ---------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------

void BitplaneDisplayView::HoldCapture()
{
    if (!m_emulatorView || !m_emulatorView->IsRunning())
        return;
    auto* emu = m_emulatorView->GetEmulator();
    if (!emu || !emu->HasIndexCapture() || emu->IsIndexCaptureOn())
        return;
    // Off: never on, or a core loaded since turned it off with everything else.
    emu->SetIndexCapture(true);
    m_ownsCapture = true;
}

void BitplaneDisplayView::ReleaseCapture()
{
    if (!m_ownsCapture)
        return;
    m_ownsCapture = false;
    if (!m_emulatorView || !m_emulatorView->IsRunning())
        return;
    auto* emu = m_emulatorView->GetEmulator();
    if (emu && emu->IsIndexCaptureOn())
        emu->SetIndexCapture(false);
}

// ---------------------------------------------------------------------------
// The frame
// ---------------------------------------------------------------------------

uint64_t BitplaneDisplayView::Signature() const
{
    uint64_t sig = 1469598103934665603ull; // FNV-1a offset basis
    auto mix = [&](uint64_t v) { sig = (sig ^ (v + 0x9e3779b97f4a7c15ull)) * 1099511628211ull; };
    const auto* emu = m_emulatorView->GetEmulator();
    mix(emu->GetTotalFrameCount());
    mix(emu->GetSessionId());
    mix(emu->GetBitplaneMask());
    mix(emu->IsPartialFrame());
    const auto geom = emu->GetDisplayGeometry();
    mix(static_cast<uint32_t>(geom.fullW));
    mix(static_cast<uint32_t>(geom.fullH));
    mix(static_cast<uint32_t>(geom.cropX));
    mix(static_cast<uint32_t>(geom.cropY));
    mix(static_cast<uint32_t>(geom.visibleLeftBorder));
    mix(static_cast<uint32_t>(geom.frameYAdjust));
    mix(emu->GetWidth());
    mix(emu->GetHeight());
    return sig;
}

void BitplaneDisplayView::Refresh()
{
    if (!m_emulatorView || !m_emulatorView->IsRunning() || !m_emulatorView->GetEmulator()) {
        if (m_state != State::NotRunning)
            Clear();
        return;
    }
    auto* emu = m_emulatorView->GetEmulator();
    if (!emu->HasIndexCapture()) {
        m_state = State::Unsupported;
        m_frame = {};
        return;
    }

    // The palette only repaints what is built.
    if (m_state == State::Ready && m_palette != m_texturesPalette)
        UploadTextures();

    // Once a frame; a frame that could not be read is tried again at the next.
    const uint64_t signature = Signature();
    if (m_builtValid && signature == m_builtSignature)
        return;
    m_builtSignature = signature;
    m_builtValid = true;

    int lineShift = 0;
    if (!emu->IsIndexCaptureOn() || !emu->GetIndexFrame(m_headers, m_pixels, lineShift) ||
        std::none_of(m_headers.begin(), m_headers.end(),
                     [](const auto& h) { return (h.flags & 8) != 0; })) {
        // The core drops its frame when the capture goes off (another tool, or the window
        // closed): the one built here is still the picture if the machine hasn't run since.
        const bool sameFrame = m_state == State::Ready &&
                               m_frameNumber == emu->GetTotalFrameCount() &&
                               m_frameSession == emu->GetSessionId();
        if (!sameFrame) {
            m_state = State::Waiting;
            m_frame = {};
        }
        return;
    }

    core::DisplayPlanesInput in;
    in.headers = m_headers.data();
    in.pixels = m_pixels.data();
    in.lineCount = static_cast<int>(m_headers.size());
    in.lineBytes = adm::AmigaEmulator::kIndexLineBytes;

    // The picture the emulator window shows.
    const auto map =
        core::AmigaScreenMap::Build(emu->GetDisplayGeometry(), static_cast<int>(emu->GetWidth()),
                                    static_cast<int>(emu->GetHeight()));
    if (map.valid) {
        in.crop.leftLores = map.HOrigin();
        in.crop.widthLores = map.loresTexW;
        in.crop.topLine = map.vbase;
        in.crop.lines = static_cast<int>(std::lround(map.scanTexH));
        in.crop.valid = true;
    }

    // The registers as the index frame began. When the machine stopped mid-frame the register
    // log holds the unfinished frame after it, so there is nothing to replay.
    m_partial = emu->IsPartialFrame();
    uint16_t start[256] = {};
    if (emu->HasFrameStartCustom() && emu->GetFrameStartCustom(true, start)) {
        std::copy(std::begin(start), std::end(start), in.start.begin());
    } else {
        // No frame start yet (a state just restored): the registers as they are now.
        core::Custom regs{};
        if (emu->GetCustomRegisters(regs)) {
            for (int c = 0; c < 32; ++c)
                in.start[static_cast<size_t>((0x180 >> 1) + c)] = regs.color[c];
            in.start[0x104 >> 1] = regs.bplcon2;
            in.start[0x092 >> 1] = regs.ddfstrt;
            for (int p = 0; p < core::kDisplayPlanesMax; ++p) {
                const uint32_t pointer = core::SwapPtrWords(regs.bplpt[p]);
                in.start[static_cast<size_t>((0x0E0 >> 1) + p * 2)] =
                    static_cast<uint16_t>(pointer >> 16);
                in.start[static_cast<size_t>((0x0E0 >> 1) + p * 2 + 1)] =
                    static_cast<uint16_t>(pointer);
            }
        }
    }
    if (!m_partial) {
        m_writes.resize(adm::AmigaEmulator::kMaxRegWriteEvents);
        in.writeCount = m_emulatorView->GetRegWriteEvents(m_writes.data(),
                                                          adm::AmigaEmulator::kMaxRegWriteEvents);
        in.writes = m_writes.data();
    }
    if (const auto machine = emu->GetMachineConfig())
        in.aga = (machine->chipsetMask & core::kChipsetMaskAga) != 0;

    m_frame = core::BuildDisplayPlanes(in);
    m_frameNumber = emu->GetTotalFrameCount();
    m_frameSession = emu->GetSessionId();
    m_bitplaneMask = emu->GetBitplaneMask();
    m_state = State::Ready;
    UploadTextures();
}

void BitplaneDisplayView::UploadTextures()
{
    m_texturesPalette = m_palette;
    if (m_frame.Empty())
        return;
    const auto upload = [&](int slot, int plane) {
        core::RenderDisplayPlanes(m_frame, plane, m_palette, m_rgba);
        m_tex[slot] = UploadRgba(m_tex[slot], m_frame.width, m_frame.height, m_rgba.data(),
                                 m_texW[slot], m_texH[slot]);
        m_texW[slot] = m_frame.width;
        m_texH[slot] = m_frame.height;
    };
    for (int p = 0; p < m_frame.planeCount; ++p)
        upload(p, p);
    upload(core::kDisplayPlanesMax, -1);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void BitplaneDisplayView::DrawPtrLink(const char* idSuffix, uint32_t addr)
{
    if (m_addrCtx && m_addrCtx->valid()) {
        DrawAddressLink(idSuffix, addr, "$%06X", *m_addrCtx, AddressLinkHost::Window,
                        AddressDefault::MemoryMap);
        return;
    }
    if (m_onJumpToMemory) {
        ImGui::TextColored(kHyperlinkColor, "$%06X", addr);
        bool clicked = false;
        HoverableLink(&clicked);
        if (clicked)
            m_onJumpToMemory(addr);
        return;
    }
    ImGui::Text("$%06X", addr);
}

void BitplaneDisplayView::DrawToolbar()
{
    ImGui::Checkbox("Palette", &m_palette);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The frame's colours, as the copper and CPU left them where each pixel "
                          "was drawn.\nA plane alone is drawn on one background: the COLOR00 "
                          "most lines begin with.");
    ImGui::SameLine(0.0f, 18.0f);
    ImGui::Checkbox("Fit", &m_fitToWindow);
    if (!m_fitToWindow) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(110.0f);
        ImGui::SliderFloat("##displayzoom", &m_zoom, 0.25f, 8.0f, "%.2fx");
    }
    ImGui::SameLine();
    ImGui::Checkbox("1:1 pixels", &m_lockAspect);

    ImGui::SameLine(0.0f, 18.0f);
    const bool magnifierOn = m_magnifier;
    if (magnifierOn)
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(ICON_FA_MAGNIFYING_GLASS_PLUS "##displayMagnifier"))
        m_magnifier = !m_magnifier;
    if (magnifierOn)
        ImGui::PopStyleColor();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(m_magnifier ? "Hide Magnifier" : "Magnifier (hover to zoom)");
}

void BitplaneDisplayView::DrawStatus()
{
    switch (m_state) {
        case State::NotRunning:
            ImGui::TextDisabled("No machine is running.");
            return;
        case State::Unsupported:
            ImGui::TextDisabled("This core has no index frame.");
            return;
        case State::Waiting:
            ImGui::TextDisabled("Waiting for a whole frame: run or step the machine.");
            return;
        case State::Ready:
            break;
    }
    if (m_frame.Empty()) {
        ImGui::TextDisabled("Frame %llu has no picture.",
                            static_cast<unsigned long long>(m_frameNumber));
        return;
    }

    int first = -1, last = -1;
    bool ham = false, dualPlayfield = false, halfBrite = false;
    for (const auto& row : m_frame.rows) {
        if (!row.pxShres)
            continue;
        if (first < 0)
            first = row.line;
        last = row.line;
        ham |= (row.flags & 2) != 0;
        dualPlayfield |= (row.flags & 4) != 0;
        halfBrite |= row.planes == 6 && !(row.flags & 6);
    }
    char modes[48] = "";
    std::snprintf(modes, sizeof(modes), "%s%s%s", ham ? "  |  HAM" : "",
                  dualPlayfield ? "  |  dual playfield" : "", halfBrite ? "  |  EHB" : "");
    if (first >= 0)
        ImGui::Text("Frame %llu  |  %d plane%s  |  %s %dx%d  |  playfield lines %d-%d%s",
                    static_cast<unsigned long long>(m_frameNumber), m_frame.maxPlanes,
                    m_frame.maxPlanes == 1 ? "" : "s", ResolutionName(m_frame.pixelsPerLores),
                    m_frame.width, m_frame.height, first, last, modes);
    else
        ImGui::Text("Frame %llu  |  no bitplanes  |  %s %dx%d",
                    static_cast<unsigned long long>(m_frameNumber),
                    ResolutionName(m_frame.pixelsPerLores), m_frame.width, m_frame.height);
    if (m_partial && m_palette) {
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "colours as the frame began");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The machine stopped part way through the next frame, so this "
                              "frame's register writes are gone: every line shows the colours "
                              "the frame started with.");
    }
}

void BitplaneDisplayView::DrawTileHeader(int tile)
{
    const bool ready = m_state == State::Ready && !m_frame.Empty();
    const int planeTiles = m_frame.planeCount;
    if (tile == planeTiles) {
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Composite");
        return;
    }

    const auto& info = m_frame.planes[static_cast<size_t>(tile)];
    const bool active = ready && info.active;
    const bool masked = active && !(m_bitplaneMask & (1u << tile));

    // The indicator: fetched this frame (green), fetched but masked off (amber), or not (grey).
    ImGui::BeginGroup();
    const float lineHeight = ImGui::GetTextLineHeight();
    const ImVec2 dotPos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(lineHeight * 0.7f, lineHeight));
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(dotPos.x + lineHeight * 0.35f, dotPos.y + lineHeight * 0.55f), lineHeight * 0.26f,
        active ? (masked ? kMaskedDot : kActiveDot) : kIdleDot);
    ImGui::SameLine(0.0f, 4.0f);
    if (active)
        ImGui::TextColored(ImVec4(0.6f, 0.9f, 0.6f, 1.0f), "BPL%d", tile + 1);
    else
        ImGui::TextDisabled("BPL%d", tile + 1);
    ImGui::EndGroup();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!ready)
            ImGui::SetTooltip("No frame");
        else if (!info.active)
            ImGui::SetTooltip("Not fetched this frame");
        else if (masked)
            ImGui::SetTooltip("Fetched on lines %d-%d, hidden by the Display window's bitplane "
                              "mask",
                              info.firstLine, info.lastLine);
        else
            ImGui::SetTooltip("Fetched on lines %d-%d", info.firstLine, info.lastLine);
    }

    ImGui::SameLine(0.0f, 6.0f);
    if (!ready || (!info.active && info.pointer == 0)) {
        ImGui::TextDisabled("---");
        return;
    }
    char suffix[24];
    std::snprintf(suffix, sizeof(suffix), "display%d", tile);
    DrawPtrLink(suffix, info.pointer);

    if (!info.reloads.empty()) {
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::TextDisabled("+%d", static_cast<int>(info.reloads.size()));
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted("Written again while shown");
            for (size_t i = 0; i < info.reloads.size() && i < 24; ++i)
                ImGui::Text("line %3d  $%06X", info.reloads[i].line, info.reloads[i].pointer);
            if (info.reloads.size() > 24)
                ImGui::TextDisabled("and %d more", static_cast<int>(info.reloads.size() - 24));
            ImGui::EndTooltip();
        }
    }
}

void BitplaneDisplayView::DrawPixelTooltip(int tile, int x, int y)
{
    const bool composite = tile == m_frame.planeCount;
    const int plane = composite ? -1 : tile;
    const int slot = composite ? core::kDisplayPlanesMax : tile;
    const auto& row = m_frame.rows[static_cast<size_t>(y)];
    const uint8_t value = m_frame.At(x, y);
    const int ppl = m_frame.pixelsPerLores;

    constexpr float kLoupeWidth = 20.0f * 16.0f; // 20 lores pixels at 16 screen pixels each
    if (m_magnifier)
        ImGui::SetNextWindowSizeConstraints(ImVec2(kLoupeWidth, 0.0f),
                                            ImVec2(kLoupeWidth, FLT_MAX));
    ImGui::BeginTooltip();
    if (m_magnifier && m_tex[slot]) {
        // One of the line's own pixels is the cell: two texels of a lores line on a hires
        // picture, one of a hires line.
        const int cell = row.pxShres ? std::max(1, ppl * row.pxShres / 4) : ppl;
        MagnifierStyle style;
        style.texelScreenW = 16.0f / static_cast<float>(ppl);
        style.texelScreenH = 16.0f;
        DrawTextureLoupe(m_tex[slot], m_texW[slot], m_texH[slot], x - x % cell, y, 20 * ppl, 10,
                         cell, 1, style);
        ImGui::Separator();
    }

    const float lores = m_frame.LoresAt(x);
    if (composite)
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Composite");
    else
        ImGui::TextColored(ImVec4(0.6f, 0.9f, 0.6f, 1.0f), "BPL%d", tile + 1);
    ImGui::Text("Denise H:%d V:%d", static_cast<int>(std::floor(lores)), m_frame.LineAt(y));
    if (row.pxShres && row.pxShres < 4)
        ImGui::Text("%s H:%d", ResolutionName(4 / row.pxShres),
                    static_cast<int>(std::floor(lores * static_cast<float>(4 / row.pxShres))));

    if (value == core::kIndexNoPlayfield) {
        ImGui::TextDisabled("Border: no playfield");
    } else {
        if (!composite)
            ImGui::Text("Bit %d", (value >> plane) & 1);
        char bits[12] = {};
        const int planes = std::max<int>(row.planes, 1);
        for (int b = 0; b < planes && b < 8; ++b)
            bits[b] = (value >> (planes - 1 - b)) & 1 ? '1' : '0';
        ImGui::Text("Pen %d  %%%s", value, bits);
    }
    uint16_t colour = 0;
    if (core::DisplayPlanesColourAt(m_frame, plane, x, y, colour)) {
        const float r = static_cast<float>((colour >> 8) & 15) / 15.0f;
        const float g = static_cast<float>((colour >> 4) & 15) / 15.0f;
        const float b = static_cast<float>(colour & 15) / 15.0f;
        ImGui::ColorButton("##displaypixel", ImVec4(r, g, b, 1.0f),
                           ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoTooltip,
                           ImVec2(14.0f, 14.0f));
        ImGui::SameLine();
        ImGui::Text("$%03X", colour & 0x0FFF);
    }
    ImGui::EndTooltip();
}

void BitplaneDisplayView::DrawTiles()
{
    const bool ready = m_state == State::Ready && !m_frame.Empty();

    if (ImGui::IsWindowHovered() && ImGui::GetIO().KeyCtrl && ImGui::GetIO().MouseWheel != 0.0f) {
        m_fitToWindow = false;
        m_zoom = std::clamp(m_zoom + ImGui::GetIO().MouseWheel * 0.25f, 0.25f, 8.0f);
    }

    // A hires pixel is half a lores one wide (super-hires a quarter); 1:1 shows them square.
    const int ppl = ready ? m_frame.pixelsPerLores : 1;
    const float aspectX = m_lockAspect ? 1.0f : 1.0f / static_cast<float>(ppl);
    const int pictureW = ready ? m_frame.width : kPlaceholderWidth;
    const int pictureH = ready ? m_frame.height : kPlaceholderHeight;
    const float sourceW = std::max(1.0f, static_cast<float>(pictureW) * aspectX);
    const float sourceH = std::max(1.0f, static_cast<float>(pictureH));

    const int planeTiles = m_frame.planeCount;
    const int totalTiles = planeTiles + 1;
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const float spacingX = ImGui::GetStyle().ItemSpacing.x;
    const float spacingY = ImGui::GetStyle().ItemSpacing.y;
    const float headerHeight = ImGui::GetTextLineHeightWithSpacing();

    int columns = 1;
    float scale = m_zoom;
    if (m_fitToWindow) {
        // The grid shape that gives the biggest tiles with every one in view.
        float best = 0.05f;
        for (int c = 1; c <= totalTiles; ++c) {
            const int rows = (totalTiles + c - 1) / c;
            const float cellW = (available.x - spacingX * static_cast<float>(c - 1)) / c;
            const float cellH =
                (available.y - spacingY * static_cast<float>(rows - 1)) / rows - headerHeight;
            const float candidate = std::min(cellW / sourceW, cellH / sourceH);
            if (candidate > best) {
                best = candidate;
                columns = c;
            }
        }
        scale = best;
    } else {
        columns =
            std::clamp(static_cast<int>((available.x + spacingX) / (sourceW * scale + spacingX)), 1,
                       totalTiles);
    }
    const ImVec2 tileSize(sourceW * scale, sourceH * scale);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int tile = 0; tile < totalTiles; ++tile) {
        const bool composite = tile == planeTiles;
        const int slot = composite ? core::kDisplayPlanesMax : tile;
        const bool active =
            composite || (ready && m_frame.planes[static_cast<size_t>(tile)].active);

        if (tile > 0 && tile % columns != 0)
            ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::PushID(tile);
        DrawTileHeader(tile);

        const ImVec2 imagePos = ImGui::GetCursorScreenPos();
        if (ready && m_tex[slot]) {
            // A plane no line fetched shows what it would (nothing), greyed.
            ImGui::BeginDisabled(!active);
            dl->AddCallback(ImGui::GetPlatformIO().DrawCallback_SetSamplerNearest, nullptr);
            ImGui::Image((ImTextureID)(uintptr_t)m_tex[slot], tileSize);
            dl->AddCallback(ImGui::GetPlatformIO().DrawCallback_SetSamplerLinear, nullptr);
            ImGui::EndDisabled();

            const float pixelW = tileSize.x / static_cast<float>(m_frame.width);
            const float pixelH = tileSize.y / static_cast<float>(m_frame.height);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                const ImVec2 mouse = ImGui::GetMousePos();
                const int x = static_cast<int>((mouse.x - imagePos.x) / pixelW);
                const int y = static_cast<int>((mouse.y - imagePos.y) / pixelH);
                if (x >= 0 && x < m_frame.width && y >= 0 && y < m_frame.height) {
                    m_hoverX = x;
                    m_hoverY = y;
                    DrawPixelTooltip(tile, x, y);
                }
            }
            // The pixel under the mouse on whichever tile it is, on every tile.
            if (m_lastHoverX >= 0 && m_lastHoverX < m_frame.width && m_lastHoverY >= 0 &&
                m_lastHoverY < m_frame.height) {
                const float cx = imagePos.x + (static_cast<float>(m_lastHoverX) + 0.5f) * pixelW;
                const float cy = imagePos.y + (static_cast<float>(m_lastHoverY) + 0.5f) * pixelH;
                const ImVec2 end(imagePos.x + tileSize.x, imagePos.y + tileSize.y);
                dl->PushClipRect(imagePos, end, true);
                dl->AddLine(ImVec2(imagePos.x, cy), ImVec2(end.x, cy), kCrosshair);
                dl->AddLine(ImVec2(cx, imagePos.y), ImVec2(cx, end.y), kCrosshair);
                dl->PopClipRect();
            }
        } else {
            ImGui::Dummy(tileSize);
            dl->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                        IM_COL32(80, 80, 80, 200));
        }

        ImGui::PopID();
        ImGui::EndGroup();
    }
}

void BitplaneDisplayView::Draw()
{
    const auto before = CurrentPreferences();

    HoldCapture();
    DrawToolbar();
    Refresh();
    ImGui::Separator();
    DrawStatus();
    ImGui::Separator();

    m_lastHoverX = m_hoverX;
    m_lastHoverY = m_hoverY;
    m_hoverX = m_hoverY = -1;
    ImGui::BeginChild("##bpldisplay", ImVec2(0.0f, 0.0f), false,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::BeginDisabled(m_state != State::Ready || m_frame.Empty());
    DrawTiles();
    ImGui::EndDisabled();
    ImGui::EndChild();

    if (m_userPreferences && CurrentPreferences() != before)
        m_userPreferences->SetBitplaneDisplaySettings(CurrentPreferences());
}

} // namespace adm::ui

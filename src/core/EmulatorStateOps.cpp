#include "EmulatorStateOps.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <optional>

#include <fmt/format.h>
#include <stb_image_write.h> // declarations; implemented in external/stb

#include "AmigaEmulator.h"
#include "KickstartRoms.h"
#include "Latin1Text.h"
#include "PathUtf8.h"

namespace adm::core {

namespace {

StateOpResult Fail(std::string error)
{
    StateOpResult r;
    r.error = std::move(error);
    return r;
}

// Both operations need a live machine and a name the store can turn into a file.
std::string CheckPreconditions(AmigaEmulator& emu, const std::string& name)
{
    if (!EmulatorStateStore::IsValidName(name))
        return "name must be 1-64 characters of letters, digits, '-', '_' or '.'";
    if (!emu.IsGameLoaded())
        return "emulator not running";
    return {};
}

// A native core builds its machine in its first frame, and one that has run none has nothing to
// restore onto ("no machine"): a state restored onto a machine just started (an MCP start straight
// followed by load_state, or a .uss opened with nothing running) runs that frame first.
void BuildMachineBeforeRestore(AmigaEmulator& emu)
{
    if (emu.GetTotalFrameCount() == 0)
        emu.StepOneFrame(false);
}

} // namespace

std::vector<uint8_t> MakeStateThumbnailPng(const AmigaEmulator& emu, int maxWidth)
{
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!emu.CaptureFrameRGBA(rgba, w, h) || w <= 0 || h <= 0)
        return {};
    // A box filter: each picture pixel averages the frame pixels under it. The frame's pixels
    // are not square (hires columns, non-interlaced lines), so the height comes from the
    // display's aspect ratio, as the picture is shown, not from the frame's pixel counts.
    const int tw = std::min(w, std::max(1, maxWidth));
    const float aspect = emu.GetAspectRatio();
    const int th = std::max(1, aspect > 0.0f ? static_cast<int>(tw / aspect + 0.5f)
                                             : static_cast<int>(static_cast<int64_t>(h) * tw / w));
    std::vector<uint8_t> rgb(static_cast<size_t>(tw) * th * 3);
    for (int y = 0; y < th; ++y) {
        const int y0 = y * h / th, y1 = std::max(y0 + 1, (y + 1) * h / th);
        for (int x = 0; x < tw; ++x) {
            const int x0 = x * w / tw, x1 = std::max(x0 + 1, (x + 1) * w / tw);
            uint32_t sum[3] = {0, 0, 0};
            for (int sy = y0; sy < y1; ++sy)
                for (int sx = x0; sx < x1; ++sx) {
                    const uint8_t* p = &rgba[(static_cast<size_t>(sy) * w + sx) * 4];
                    sum[0] += p[0];
                    sum[1] += p[1];
                    sum[2] += p[2];
                }
            const uint32_t n = static_cast<uint32_t>((y1 - y0) * (x1 - x0));
            uint8_t* o = &rgb[(static_cast<size_t>(y) * tw + x) * 3];
            for (int c = 0; c < 3; ++c)
                o[c] = static_cast<uint8_t>(sum[c] / n);
        }
    }
    std::vector<uint8_t> png;
    auto writeCb = [](void* ctx, void* data, int size) {
        auto* vec = static_cast<std::vector<uint8_t>*>(ctx);
        const auto* bytes = static_cast<const uint8_t*>(data);
        vec->insert(vec->end(), bytes, bytes + size);
    };
    if (!stbi_write_png_to_func(writeCb, &png, tw, th, 3, rgb.data(), tw * 3))
        return {};
    return png;
}

StateOpResult SaveEmulatorState(AmigaEmulator& emu, EmulatorStateStore& store,
                                const std::string& name, const std::string& document, bool persist)
{
    if (auto err = CheckPreconditions(emu, name); !err.empty())
        return Fail(std::move(err));

    bool frameStart = false;
    std::vector<uint8_t> data = emu.SaveStateForRestore(&frameStart);
    if (data.empty())
        return Fail("core produced no snapshot (retro_serialize unsupported or failed)");

    std::string saveError;
    const bool wrote =
        store.Save(name, std::move(data), emu.GetTotalFrameCount(), emu.GetCoreVersion(), document,
                   persist, saveError, MakeStateThumbnailPng(emu));

    StateOpResult r;
    r.ok = true;
    r.frameStart = frameStart;
    if (auto info = store.Info(name))
        r.info = *info;
    if (persist && !wrote)
        r.warning = "kept in memory only: " + saveError;
    if (!frameStart) {
        // The fallback: serialized where the machine stands. A restore resumes at vpos 0
        // regardless, so everything between vpos 0 and here runs a second time.
        const std::string note =
            "saved mid-field, not at a frame start (no frame boundary has passed since the "
            "machine started, or the core predates the capture); a restore re-runs the "
            "scanlines before this point. Step a frame and save again for an exact state.";
        r.warning = r.warning.empty() ? note : r.warning + "; " + note;
    }
    return r;
}

bool IsPuaeState(const std::vector<uint8_t>& blob)
{
    return blob.size() >= 4 && blob[0] == 'A' && blob[1] == 'S' && blob[2] == 'F' && blob[3] == ' ';
}

bool IsPuaeCoreVersion(const std::string& coreVersion) { return coreVersion.rfind("1.", 0) == 0; }

// Not "the PuAE core": CoreWords would make that "the core" in an MCP reply.
const char* const kPuaeStateRefusal =
    " was saved by PuAE, the emulator core Peekaboo used before WinUAE: the WinUAE core "
    "can't load it";

StateOpResult LoadEmulatorState(AmigaEmulator& emu, EmulatorStateStore& store,
                                const std::string& name, const std::string& document)
{
    if (auto err = CheckPreconditions(emu, name); !err.empty())
        return Fail(std::move(err));

    EmulatorStateStore::StateInfo info;
    auto data = store.Load(name, info);
    if (!data)
        return Fail("no snapshot named '" + name + "'");

    // A snapshot is only meaningful for the core build and disk it was taken on; refusing
    // here gives a readable error instead of an unexplainably broken machine.
    const std::string coreVersion = emu.GetCoreVersion();
    if (!IsPuaeCoreVersion(coreVersion) &&
        (IsPuaeCoreVersion(info.coreVersion) || IsPuaeState(*data)))
        return Fail("snapshot '" + name + "'" + kPuaeStateRefusal);
    if (!info.coreVersion.empty() && !coreVersion.empty() && info.coreVersion != coreVersion)
        return Fail("snapshot was taken on core " + info.coreVersion + ", this is " + coreVersion);
    if (!info.document.empty() && !document.empty() && info.document != document)
        return Fail("snapshot was taken with '" + info.document + "' mounted, this is '" +
                    document + "'");

    BuildMachineBeforeRestore(emu);
    if (!emu.LoadState(*data))
        return Fail("core rejected the snapshot (size mismatch or incompatible state)");

    StateOpResult r;
    r.ok = true;
    r.info = info;
    r.info.bytes = data->size();
    return r;
}

std::string UssSnapshotName(const std::filesystem::path& file)
{
    const auto stem = file.stem().u8string();
    std::string name;
    for (char8_t c : stem) {
        const char ch = static_cast<char>(c);
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
        name.push_back(ok ? ch : '_');
        if (name.size() == 64)
            break;
    }
    while (!name.empty() && name.front() == '.')
        name.erase(name.begin());
    return EmulatorStateStore::IsValidName(name) ? name : std::string("imported");
}

UssImportResult ImportUssState(AmigaEmulator& emu, EmulatorStateStore& store,
                               const std::filesystem::path& file, const std::string& name)
{
    UssImportResult r;
    if (auto err = CheckPreconditions(emu, name); !err.empty()) {
        r.error = std::move(err);
        return r;
    }
    const std::string fileName = PathToUtf8(file);
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        r.error = "cannot read " + fileName;
        return r;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    std::string error;
    const auto info = ParseUssState(data, error);
    if (!info) {
        r.error = error;
        return r;
    }
    r.uss = *info;
    // An older UAE wrote the state's text in its ANSI code page: the notes show what is not UTF-8
    // read as Latin-1, so they are UTF-8 whatever the state holds.
    const auto shown = [](const std::string& text) {
        return IsUtf8(text) ? text : Latin1ToUtf8(text);
    };
    if (!info->emulator.empty())
        r.notes.push_back(
            fmt::format("written by {} {}", shown(info->emulator), shown(info->version)));

    // The state's paths are the saving PC's. One that is not UTF-8 is one that is not on this PC
    // (EMU-10).
    const auto onThisPc = [](const std::string& path) {
        std::error_code ec;
        const auto local = PathFromUtf8(path);
        return local && std::filesystem::is_regular_file(*local, ec);
    };
    // The core takes a ROM path that exists; otherwise the same ROM by CRC from this ROM folder
    // goes in its place.
    std::optional<std::vector<RomIdentity>> roms;
    const auto romDir = PathFromUtf8(emu.GetSystemDirectory()).value_or(std::filesystem::path{});
    const auto resolve = [&](const UssRom& rom) -> std::string {
        const std::string label = !rom.name.empty() ? shown(rom.name)
                                  : rom.type == 0   ? std::string("Kickstart")
                                                    : std::string("extended ROM");
        if (!rom.path.empty() && onThisPc(rom.path)) {
            r.notes.push_back(fmt::format("{} (CRC {:08X}): {}", label, rom.crc32, rom.path));
            return {};
        }
        if (!roms)
            roms = KickstartRoms::Scan(emu, romDir);
        for (const auto& id : *roms) {
            if (rom.crc32 != 0 && id.crc32 == rom.crc32) {
                const std::string local = PathToUtf8(id.path);
                r.notes.push_back(fmt::format("{} (CRC {:08X}): {}, from the ROM folder", label,
                                              rom.crc32, local));
                return local;
            }
        }
        r.notes.push_back(fmt::format("{} (CRC {:08X}) is not in the ROM folder: the machine "
                                      "keeps the ROM it has",
                                      label, rom.crc32));
        return {};
    };
    data = RewriteUssRomPaths(data, *info, resolve);

    for (size_t d = 0; d < info->disks.size(); ++d) {
        const std::string& disk = info->disks[d];
        if (disk.empty())
            continue;
        if (onThisPc(disk))
            r.notes.push_back(fmt::format("DF{}: {}", d, disk));
        else
            r.notes.push_back(fmt::format("DF{}: {} is not on this PC: the drive is empty, and a "
                                          "program that loads from it will not find it",
                                          d, shown(disk)));
    }
    if (info->hasFilesystems)
        r.notes.push_back("the state mounts directories or hardfiles of the PC that saved it");

    BuildMachineBeforeRestore(emu);
    if (!emu.LoadState(data)) {
        r.error = "the core could not restore this state";
        return r;
    }

    // Kept like any snapshot: recorded as this core's, so load_state takes it back.
    std::string saveError;
    if (!store.Save(name, data, emu.GetTotalFrameCount(), emu.GetCoreVersion(), std::string{}, true,
                    saveError))
        r.warning = "restored, but not kept as a snapshot: " + saveError;
    r.ok = true;
    if (auto kept = store.Info(name))
        r.info = *kept;
    return r;
}

} // namespace adm::core

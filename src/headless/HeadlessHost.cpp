#include "HeadlessHost.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "core/Logger.h"
#include "core/SystemFiles.h"

namespace adm::headless {

HeadlessHost::HeadlessHost()
{
    // Nobody is listening. With no device the machine is paced by the wall clock alone, and
    // starting it cannot fail or stall on a sound system that is not there.
    m_machine.Emulator().SetAudioDeviceEnabled(false);
    m_machine.Emulator().SetMuted(true);
    m_machine.Run().isUserMuted = []() { return true; }; // turbo ending must not unmute it
    // A saved state is recorded against the one document, and restored only onto it.
    m_machine.SetDocumentPathSource([this]() { return m_documentPath; });
}

bool HeadlessHost::SelectModel(const std::string& id)
{
    // Ids are spelled "A500" / "A1200OG" in the table; matched without regard to case, so
    // --model a500 does the obvious thing.
    auto upper = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return text;
    };
    auto& emulator = m_machine.Emulator();
    for (const auto& info : adm::GetAllAmigaModels()) {
        if (upper(id) != upper(info.id))
            continue;
        // EmulatorView::SetModel: a running machine is restarted as the new one.
        const bool restart = m_machine.IsRunning();
        emulator.ClearUaeConfig();
        const bool configured = emulator.SelectModelPreset(info.model);
        if (restart) {
            if (!configured) {
                adm::core::Logger::Warn(
                    "Emulator: in-place configuration power cycle failed; reloading the core");
                m_machine.Stop();
            }
            if (!Start())
                adm::core::Logger::Error(
                    "Emulator: failed to restart with the selected default model");
        }
        return true;
    }
    return false;
}

bool HeadlessHost::LoadDocument(const std::string& path, std::string& outError)
{
    const std::filesystem::path file = std::filesystem::u8path(path);
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        outError = "cannot open " + path;
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(stream)),
                              std::istreambuf_iterator<char>());
    if (data.empty()) {
        outError = path + " is empty";
        return false;
    }

    // The extension routes the core's loader (.adf, .adz, .dms, .ipf, .scp ...), as it does for
    // AmigaEmulator::LoadADF everywhere else.
    std::string ext = file.extension().string();
    ext = ext.empty() ? "adf" : ext.substr(1);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::error_code ec;
    const auto absolute = std::filesystem::absolute(file, ec);
    m_documentPath = ec ? path : absolute.string();
    m_documentData = std::move(data);
    m_documentExt = std::move(ext);
    return true;
}

void HeadlessHost::CloseDocument()
{
    static const char* const kFloppies[] = {"adf", "adz", "dms", "ipf", "scp", "fdi", "raw"};
    const bool floppy = std::any_of(std::begin(kFloppies), std::end(kFloppies),
                                    [this](const char* e) { return m_documentExt == e; });
    if (floppy && m_machine.IsRunning())
        m_machine.Emulator().EjectDisk(0u);
    m_documentPath.clear();
    m_documentData.clear();
    m_documentExt.clear();
}

bool HeadlessHost::Start()
{
    std::string error;
    if (!m_machine.EnsureCoreLoaded(error))
        return false; // the machine has logged why

    // A preset whose Kickstart is not in the ROM folder still boots - on the core's free AROS
    // replacement. The application says so above the picture (MissingKickstartNotice); here
    // the log has to.
    auto& emulator = m_machine.Emulator();
    const std::string modelId = adm::GetAmigaModelInfo(emulator.GetCurrentModel()).id;
    const auto romDir = std::filesystem::u8path(emulator.GetSystemDirectory());
    for (const auto& rom : adm::core::PresetRomNames(modelId)) {
        if (!adm::core::FindPresetRom(romDir, rom, {})) {
            adm::core::Logger::Warn("Emulator: No {} in the ROM folder {}: this {} is running "
                                    "AROS, the free Kickstart.",
                                    rom, romDir.string(), modelId);
            break;
        }
    }

    core::BootRequest request;
    if (!m_documentData.empty()) {
        request.kind = core::BootRequest::Kind::Disk;
        request.bytes = m_documentData;
        request.ext = m_documentExt;
    }
    if (!m_machine.Boot(request, error)) {
        // The callers - the console's and the tools' "run" - have nowhere to show why.
        adm::core::Logger::Error("Emulator: not started{}{}", error.empty() ? "" : ": ", error);
        return false;
    }
    return true;
}

bool HeadlessHost::Step()
{
    m_machine.BeginHostFrame();
    // FrameTimeline's arming policy for the core's vpos-0 state capture, which with the MCP
    // server up comes to "always": an agent can call save_state at any moment, and a
    // restorable state only exists at a frame boundary the core has already gone past.
    if (m_machine.IsRunning())
        m_machine.Emulator().SetStateCaptureEnabled(true);
    return m_machine.Step();
}

} // namespace adm::headless

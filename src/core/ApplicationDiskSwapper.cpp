// The disk swapper - the disks each floppy drive steps through for a multi-disk program - and
// files dropped on the window. The lists themselves are DiskSwapper's; this is where they meet
// documents and drives.

#include "Application.h"

#include <algorithm>
#include <filesystem>

#include <fmt/format.h>
#include <imgui.h>
#include "FileDialogs.h"

#include "../ui/FileDrop.h"
#include "../ui/views/EmulatorView.h"
#include "../ui/views/FloppyDrivesView.h"
#include "Logger.h"

namespace adm::core {

namespace {

std::string FileName(const std::string& path)
{
    const std::u8string u = std::filesystem::u8path(path).filename().u8string();
    return std::string(u.begin(), u.end());
}

bool IsFile(const std::string& path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::u8path(path), ec) && !ec;
}

} // namespace

DiskDocument* Application::FindDocumentByPath(const std::string& path)
{
    const auto want = std::filesystem::u8path(path);
    for (auto& doc : m_documents) {
        if (doc->currentFilePath.empty())
            continue;
        if (doc->currentFilePath == path)
            return doc.get();
        std::error_code ec;
        if (std::filesystem::equivalent(std::filesystem::u8path(doc->currentFilePath), want, ec) &&
            !ec)
            return doc.get();
    }
    return nullptr;
}

bool Application::InsertFloppyPath(int drive, const std::string& path, std::string& error)
{
    if (drive < 0 || drive > 3 || !m_emulatorView) {
        error = "there is no such drive";
        return false;
    }
    const auto& state = m_emulatorView->GetDriveState(drive);
    if (state.isBridged) {
        error = fmt::format("DF{} is a live physical drive - detach it before inserting an image",
                            drive);
        return false;
    }
    if (drive > 0 && !state.enabled) {
        error = fmt::format("DF{} is switched off - enable it in the Floppy Drives window", drive);
        return false;
    }
    if (!IsFile(path)) {
        error = "no such file: " + path;
        return false;
    }

    DiskDocument* doc = FindDocumentByPath(path);
    if (!doc) {
        // The tab it opens in does not become the active one: a disk change in the middle of a
        // game should not move what the rest of the window shows.
        DiskDocument* const active = m_activeDocument;
        if (!LoadAdfInternal(path)) {
            error = "could not open " + path;
            return false;
        }
        doc = FindDocumentByPath(path);
        if (active && active != m_activeDocument && FindDocumentById(active->id) == active)
            SwitchActiveDocument(active);
        if (!doc) {
            error = "could not open " + path;
            return false;
        }
    }
    if (doc->IsHardfile()) {
        error = FileName(path) + " is a hard-disk image - mount it on a hard drive instead";
        return false;
    }
    for (int d = 0; d < 4; ++d) {
        if (d != drive && m_emulatorView->GetDriveState(d).documentId == doc->id) {
            error = fmt::format("{} is in DF{} - eject it there first", FileName(path), d);
            return false;
        }
    }
    MountDocumentToDrive(drive, doc->id);
    if (m_emulatorView->GetDriveState(drive).documentId != doc->id) {
        error = fmt::format("DF{} did not take {}", drive, FileName(path));
        return false;
    }
    m_diskSwapper.NoteInserted(drive, path);
    return true;
}

void Application::FlashInsertedDisk(int drive, const std::string& path)
{
    const auto& list = m_diskSwapper.Get(drive);
    std::string text;
    if (list.current >= 0 && list.current < static_cast<int>(list.disks.size()))
        text = fmt::format("DF{}: disk {} of {} - {}", drive, list.current + 1, list.disks.size(),
                           FileName(path));
    else
        text = fmt::format("DF{}: {}", drive, FileName(path));
    Logger::Info("{}", text);
    if (m_emulatorView)
        m_emulatorView->FlashMessage(text);
}

bool Application::SwapToDisk(int drive, int index, std::string& error)
{
    const auto& list = m_diskSwapper.Get(drive);
    if (index < 0 || index >= static_cast<int>(list.disks.size())) {
        error = list.disks.empty() ? fmt::format("DF{} has no disk swapper list", drive)
                                   : fmt::format("DF{}'s list has {} disks, not {}", drive,
                                                 list.disks.size(), index + 1);
        return false;
    }
    const std::string path = list.disks[static_cast<size_t>(index)];
    if (!InsertFloppyPath(drive, path, error))
        return false;
    m_diskSwapper.SetCurrent(drive, index);
    FlashInsertedDisk(drive, path);
    return true;
}

void Application::SwapStep(int delta)
{
    const int drive = m_diskSwapper.DefaultDrive();
    if (drive < 0) {
        if (m_emulatorView)
            m_emulatorView->FlashMessage("No disk swapper list - drop several disks on a drive");
        return;
    }
    std::string error;
    if (!SwapToDisk(drive, m_diskSwapper.IndexAfter(drive, delta).value_or(0), error)) {
        Logger::Warn("Disk swapper: {}", error);
        if (m_emulatorView)
            m_emulatorView->FlashMessage(fmt::format("DF{}: {}", drive, error), 4.0);
    }
}

bool Application::SetSwapList(int drive, const std::vector<std::string>& paths, bool append,
                              std::string& error)
{
    if (drive < 0 || drive >= DiskSwapper::kDrives) {
        error = "there is no such drive";
        return false;
    }
    std::string playlistError;
    std::vector<std::string> disks = DiskSwapper::ExpandPlaylists(paths, &playlistError);
    if (disks.empty()) {
        error = playlistError.empty() ? std::string("no disks given") : playlistError;
        return false;
    }
    for (const auto& disk : disks) {
        if (!IsFile(disk)) {
            error = "no such file: " + disk;
            return false;
        }
    }

    int current = -1;
    if (append) {
        const auto& old = m_diskSwapper.Get(drive);
        disks.insert(disks.begin(), old.disks.begin(), old.disks.end());
        current = old.current;
    }
    m_diskSwapper.Set(drive, disks, current);
    // The disk already in the drive stays current when it is one of them.
    if (m_emulatorView) {
        if (const DiskDocument* doc =
                FindDocumentById(m_emulatorView->GetDriveState(drive).documentId))
            m_diskSwapper.NoteInserted(drive, doc->currentFilePath);
    }

    // Open every disk now: a swap in the middle of a game then only has to insert it.
    DiskDocument* const active = m_activeDocument;
    for (const auto& disk : disks)
        if (!FindDocumentByPath(disk))
            LoadAdfInternal(disk);
    if (active && active != m_activeDocument && FindDocumentById(active->id) == active)
        SwitchActiveDocument(active);

    if (!playlistError.empty())
        Logger::Warn("Disk swapper: {}", playlistError);
    Logger::Info("Disk swapper: DF{} has {} disk(s)", drive, disks.size());
    return true;
}

bool Application::DropOnDrive(int drive, const std::vector<std::string>& paths)
{
    if (paths.empty())
        return false;
    std::string error;
    const auto disks = DiskSwapper::ExpandPlaylists(paths, &error);
    const bool playlist = std::any_of(paths.begin(), paths.end(), DiskSwapper::IsPlaylist);
    bool ok = false;
    if (disks.size() > 1 || playlist) {
        error.clear();
        ok = SetSwapList(drive, paths, /*append*/ false, error) && SwapToDisk(drive, 0, error);
        if (ok)
            InsertDiskSetInFittedDrives(drive);
    } else if (disks.size() == 1) {
        ok = InsertFloppyPath(drive, disks.front(), error);
        if (ok)
            FlashInsertedDisk(drive, disks.front());
    }
    if (!ok) {
        Logger::Error("Drop on DF{}: {}", drive, error);
        m_errorMessage = fmt::format("Could not insert into DF{}: {}", drive, error);
        m_showErrorModal = true;
    }
    return ok;
}

void Application::InsertDiskSetInFittedDrives(int drive)
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (!emu || emu->ResolveCoreVariable("puae_floppy_multidrive") != "enabled")
        return;
    const std::vector<std::string> disks = m_diskSwapper.Get(drive).disks;
    size_t next = 1;
    for (int other = drive + 1; other < DiskSwapper::kDrives && next < disks.size(); ++other) {
        const auto& state = m_emulatorView->GetDriveState(other);
        if (!state.enabled || state.isBridged)
            continue; // not fitted, or a live drive with its own disk
        std::string error;
        if (InsertFloppyPath(other, disks[next], error))
            Logger::Info("Multi-drive: DF{} has {}", other, disks[next]);
        else
            Logger::Warn("Multi-drive: DF{}: {}", other, error);
        ++next;
    }
}

void Application::HandleUnclaimedFileDrop()
{
    if (!ui::file_drop::Pending())
        return;
    for (const auto& path : ui::file_drop::Take()) {
        std::error_code ec;
        if (DiskSwapper::IsPlaylist(path))
            DropOnDrive(0, {path});
        else if (std::filesystem::is_directory(std::filesystem::u8path(path), ec) && !ec)
            OpenHostDirectoryDocument(path);
        else
            LoadAdf(path);
    }
}

void Application::OnSwapAction(int drive, ui::FloppyDrivesView::SwapAction action, int index)
{
    using Action = ui::FloppyDrivesView::SwapAction;
    std::string error;
    bool ok = true;
    switch (action) {
        case Action::Insert:
            ok = SwapToDisk(drive, index, error);
            break;
        case Action::Previous:
        case Action::Next: {
            const auto next = m_diskSwapper.IndexAfter(drive, action == Action::Next ? 1 : -1);
            ok = next.has_value() && SwapToDisk(drive, *next, error);
            break;
        }
        case Action::Remove: {
            auto list = m_diskSwapper.Get(drive);
            if (index < 0 || index >= static_cast<int>(list.disks.size()))
                break;
            list.disks.erase(list.disks.begin() + index);
            const int current = list.current == index  ? -1
                                : list.current > index ? list.current - 1
                                                       : list.current;
            m_diskSwapper.Set(drive, std::move(list.disks), current);
            break;
        }
        case Action::Add: {
            const nfdpathset_t* set = nullptr;
            nfdfilteritem_t filters[1] = {
                {"Amiga disk image or playlist", "adf,adz,dms,ipf,scp,fdi,zip,7z,m3u,m3u8"}};
            const nfdresult_t result = core::NfdOpenDialogMultiple(&set, filters, 1, nullptr);
            // The dialog blocks and can swallow key-up events.
            ImGui::GetIO().ClearInputKeys();
            if (result != NFD_OKAY || !set)
                break;
            std::vector<std::string> paths;
            nfdpathsetsize_t count = 0;
            NFD_PathSet_GetCount(set, &count);
            for (nfdpathsetsize_t i = 0; i < count; ++i) {
                nfdchar_t* path = nullptr;
                if (NFD_PathSet_GetPath(set, i, &path) == NFD_OKAY && path) {
                    paths.emplace_back(path);
                    NFD_PathSet_FreePath(path);
                }
            }
            NFD_PathSet_Free(set);
            if (!paths.empty())
                ok = SetSwapList(drive, paths, /*append*/ true, error);
            break;
        }
        case Action::Clear:
            m_diskSwapper.Clear(drive);
            break;
    }
    if (!ok && !error.empty()) {
        Logger::Error("Disk swapper: {}", error);
        m_errorMessage = "Disk swapper: " + error;
        m_showErrorModal = true;
    }
}

} // namespace adm::core

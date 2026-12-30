#pragma once

#include <nfd.h>

#include <iterator>
#include <string>

#include "Logger.h"

namespace adm::core {

// Every native file dialog goes through these, never through NFD_* directly.
//
// NFD_Init fails on Linux without a D-Bus session bus (over SSH, under a bare window manager,
// in a container), and NFD's portal backend then hands libdbus a null connection on the next
// dialog - and on NFD_Quit - which aborts the process. So a failed init used to end the app at
// startup. With these it starts anyway: each dialog answers NFD_ERROR without calling into NFD,
// and NfdError() says why. On a desktop, where the init succeeds, they are NFD's calls.

namespace nfd_detail {
inline bool g_available = false;
inline std::string g_initError;

inline nfdresult_t Unavailable()
{
    Logger::Warn("File dialogs: unavailable, {}", g_initError);
    return NFD_ERROR;
}
} // namespace nfd_detail

// NFD_Init. False when there are no dialogs; the app carries on without them.
inline bool NfdInit()
{
    nfd_detail::g_available = NFD_Init() == NFD_OKAY;
    if (!nfd_detail::g_available) {
        const char* why = NFD_GetError();
        nfd_detail::g_initError =
            std::string(why && *why ? why : "NFD_Init failed") +
            " (on Linux this needs a D-Bus session bus: start Peekaboo with dbus-run-session)";
    }
    return nfd_detail::g_available;
}

inline void NfdQuit()
{
    if (nfd_detail::g_available)
        NFD_Quit();
    nfd_detail::g_available = false;
}

inline bool NfdAvailable() { return nfd_detail::g_available; }

// What went wrong with the last dialog that answered NFD_ERROR. Never null.
inline const char* NfdError()
{
    if (!nfd_detail::g_available)
        return nfd_detail::g_initError.c_str();
    const char* error = NFD_GetError();
    return error ? error : "unknown error";
}

inline nfdresult_t NfdOpenDialog(nfdchar_t** outPath, const nfdfilteritem_t* filterList,
                                 nfdfiltersize_t filterCount, const nfdchar_t* defaultPath)
{
    return nfd_detail::g_available ? NFD_OpenDialog(outPath, filterList, filterCount, defaultPath)
                                   : nfd_detail::Unavailable();
}

inline nfdresult_t NfdOpenDialogMultiple(const nfdpathset_t** outPaths,
                                         const nfdfilteritem_t* filterList,
                                         nfdfiltersize_t filterCount, const nfdchar_t* defaultPath)
{
    return nfd_detail::g_available
               ? NFD_OpenDialogMultiple(outPaths, filterList, filterCount, defaultPath)
               : nfd_detail::Unavailable();
}

inline nfdresult_t NfdSaveDialog(nfdchar_t** outPath, const nfdfilteritem_t* filterList,
                                 nfdfiltersize_t filterCount, const nfdchar_t* defaultPath,
                                 const nfdchar_t* defaultName)
{
    return nfd_detail::g_available
               ? NFD_SaveDialog(outPath, filterList, filterCount, defaultPath, defaultName)
               : nfd_detail::Unavailable();
}

inline nfdresult_t NfdPickFolder(nfdchar_t** outPath, const nfdchar_t* defaultPath)
{
    return nfd_detail::g_available ? NFD_PickFolder(outPath, defaultPath)
                                   : nfd_detail::Unavailable();
}

// What File > Open (the menu and the toolbar button) loads, one filter per kind;
// Application::LoadAdfImpl is what routes each. The first is all of them, and it is the one
// selected when the dialog opens. NFD adds "All files" after the last (Windows, GTK and the
// portal alike) for anything named otherwise: a hunk executable often has no extension at all.
// The first must stay the union of the rest, which FileDialogsTest checks.
inline constexpr nfdfilteritem_t kOpenDocumentFilters[] = {
    {"All supported files", "adf,adz,dms,ipf,scp,fdi,raw,gz,zip,7z,hdf,hdz,lha,lzh,lzx,slave,cue,"
                            "ccd,mds,nrg,chd,iso,exe,m3u,m3u8,peek,uss"},
    {"Disk images", "adf,adz,dms,ipf,scp,fdi,raw,gz,zip,7z"},
    {"Hard drive images", "hdf,hdz"},
    {"WHDLoad", "lha,lzh,lzx,slave"},
    {"CD images", "cue,ccd,mds,nrg,chd,iso,7z"},
    {"Amiga executables", "exe"},
    {"Disk playlists", "m3u,m3u8"},
    {"Peekaboo sessions", "peek"},
    {"UAE save states", "uss"},
};
inline constexpr nfdfiltersize_t kOpenDocumentFilterCount =
    static_cast<nfdfiltersize_t>(std::size(kOpenDocumentFilters));

} // namespace adm::core

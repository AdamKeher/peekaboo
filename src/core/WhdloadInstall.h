#pragma once

#include "WhdloadLaunch.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace adm::core {

// The WHDLoad: volume a WHDLoad launch boots, installed by the host from Peekaboo's own data:
// whdload/ beside the program, the bytes PuAE compiles into its core (whdload/NOTICE.md says
// where they come from; scripts/unpack_whdload_payload.py makes the folder). The install is
// PuAE's adm_whdload_prepare, ported: the same folders (<save>/WHDLoad, <save>/WHDSaves,
// <system>/WHDLoad.prefs), files and bytes, the same WHDLoad.prefs edits, Kickstart and theme
// copies, and an existing install left alone. A native core has no payload of its own (F29), so
// the host installs it there; PuAE keeps its own export until the cutover.
class WhdloadInstall
{
public:
    struct Result
    {
        std::filesystem::path whdloadDirectory; // <save>/WHDLoad
        std::filesystem::path savesDirectory;   // <save>/WHDSaves
    };

    // whdload/ in the working directory (main() makes that the program's folder), else
    // ../whdload, as the other data folders are looked for. Empty when neither holds a payload.
    static std::filesystem::path FindPayloadDirectory();
    // A folder with MANIFEST.txt, WHDLoad.prefs and WHDLoad_files/.
    static bool IsPayloadDirectory(const std::filesystem::path& directory);

    // PuAE's whdload_prepare_prefs edit of a WHDLoad.prefs text, line by line: ButtonWait and
    // NoWriteCache commented in or out, ConfigDelay / SplashDelay from the prefs mode, WriteDelay
    // 0, and QuitKey=$2b set (added if missing) when the write cache is on. `changed` is PuAE's
    // flag, which decides whether the file is rewritten (and a backup made). It is computed as
    // PuAE computes it, over whole 256-byte line buffers; lines past 255 bytes split as they do
    // there, and the result is cut at 4095 bytes.
    static std::string EditPrefs(std::string_view prefs, const WhdloadSettings& settings,
                                 bool* changed = nullptr);

    // adm_whdload_prepare: creates <system>/WHDLoad.prefs from the payload when it is missing and
    // edits it; when <save>/WHDLoad/C is missing, installs the payload's files there (any file
    // already there is left); copies the Kickstarts slaves load (whdload_kscopy's names, the
    // Amiga Forever ones and the TOSEC ones), rom.key and WHDLoad.key when missing, and
    // WHDLoad.prefs into WHDLoad/S when it differs; sets the theme; makes WHDSaves. True when
    // WHDLoad, WHDLoad/C and WHDSaves exist; `out` is filled either way, `outError` says why not.
    static bool Install(const std::filesystem::path& payloadDirectory,
                        const std::filesystem::path& systemDirectory,
                        const std::filesystem::path& saveDirectory, const WhdloadSettings& settings,
                        Result& out, std::string& outError);
};

} // namespace adm::core

#!/usr/bin/env bash
# Makes the macOS (Apple Silicon) download from the Windows public package of the same version.
#
# Everything in a package except the program is platform-independent - the data folders, the
# workspaces, the sanitised preferences, the TOSEC database, the extras - and is put together on
# Windows by scripts/package_peekaboo.ps1 -Public from a real build's settings. So this takes that
# zip, removes its six Windows files (peekaboo.exe, peekaboo-headless.exe, the three MinGW
# runtime DLLs and emulation/peekaboo_core.dll), puts the macOS peekaboo, peekaboo-headless and
# emulation/peekaboo_core.dylib in their place and writes a macOS README. The two downloads hold
# the same data.
#
#   scripts/package_macos.sh [--any-version] <windows -public.zip> <peekaboo> <peekaboo_core.dylib> <out dir>
#
# peekaboo-headless is taken from beside <peekaboo>: cmake builds both into the same folder.
#
# --any-version allows a Windows package of another version (a test build against the last
# release's package); the zip is then named ...-test. Prints the path of the zip it wrote.
set -euo pipefail

any_version=0
if [[ "${1:-}" == "--any-version" ]]; then any_version=1; shift; fi
if [[ $# -ne 4 ]]; then
    echo "usage: $0 [--any-version] <windows -public.zip> <peekaboo> <peekaboo_core.dylib> <out dir>" >&2
    exit 2
fi
win_zip=$1; exe=$2; core=$3; out_dir=$4

die() { echo "package_macos.sh: $*" >&2; exit 1; }

[[ "$OSTYPE" == darwin* ]] || die "run this on macOS"
headless="$(dirname "$exe")/peekaboo-headless"
for f in "$win_zip" "$exe" "$headless" "$core"; do [[ -f "$f" ]] || die "missing $f"; done

repo=$(cd "$(dirname "$0")/.." && pwd)
version=$(sed -nE 's/^project\(peekaboo VERSION ([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "$repo/CMakeLists.txt")
[[ -n "$version" ]] || die "no project() version in CMakeLists.txt"

win_name=$(basename "$win_zip" .zip)
[[ "$win_name" == Peekaboo-*-public ]] || die "$win_name is not a public package"
if [[ "$win_name" != "Peekaboo-$version-"* ]]; then
    [[ $any_version -eq 1 ]] || die "$win_name is not a $version package (--any-version for a test build)"
fi

# Every binary arm64, and nothing loaded from outside macOS itself: a Homebrew or vcpkg dylib
# would be on the build machine only.
for f in "$exe" "$headless" "$core"; do
    lipo -archs "$f" | grep -qw arm64 || die "$f is not arm64 ($(lipo -archs "$f"))"
    foreign=$(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/|/usr/local/)|vcpkg' || true)
    [[ -z "$foreign" ]] || die "$(basename "$f") loads libraries a Mac will not have:"$'\n'"$foreign"
done

pkg="Peekaboo-$version-macos-arm64"
[[ $any_version -eq 1 && "$win_name" != "Peekaboo-$version-"* ]] && pkg="$pkg-test"
mkdir -p "$out_dir"
out_dir=$(cd "$out_dir" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

ditto -x -k "$win_zip" "$work"
[[ -d "$work/$win_name" ]] || die "$(basename "$win_zip") does not hold a $win_name/ folder"
stage="$work/$pkg"
mv "$work/$win_name" "$stage"

# The Windows programs out, the macOS ones in. (A package from before 0.9.5 has no
# peekaboo-headless.exe; one from before 0.9.6 has PuAE's core, puae_libretro.dll, which a ci/
# run's base package, the latest release's, can still be.)
rm -f "$stage/peekaboo.exe" "$stage/peekaboo-headless.exe" \
      "$stage/libgcc_s_seh-1.dll" "$stage/libstdc++-6.dll" \
      "$stage/libwinpthread-1.dll" "$stage/emulation/peekaboo_core.dll" \
      "$stage/emulation/puae_libretro.dll"
# xfd-native and prowiz: the Windows builds out; the macOS ones cmake put beside the macOS
# peekaboo in its own tools/ (cmake/RipToolsBundle.cmake) in. Without those, no tools/ at all.
rm -f "$stage/tools/xfdnative.exe" "$stage/tools/prowiz.exe"
mac_tools="$(dirname "$exe")/tools"
if [[ -x "$mac_tools/xfdnative" || -x "$mac_tools/prowiz" ]]; then
    mkdir -p "$stage/tools"   # a package from before the tools were bundled has none
    for t in xfdnative prowiz; do
        if [[ -x "$mac_tools/$t" ]]; then
            cp "$mac_tools/$t" "$stage/tools/$t"
            chmod 755 "$stage/tools/$t"
        fi
    done
else
    rm -rf "$stage/tools"
fi
left=$(cd "$stage" && find . -type f \( -iname '*.exe' -o -iname '*.dll' \) | sort)
[[ -z "$left" ]] || die "Windows files the script does not know about:"$'\n'"$left"
# A package from before 0.9.6 has no whdload/ (PuAE carried those files inside its core): a test
# build (--any-version) on one, a ci/ run's on the latest release, takes the checkout's.
if [[ ! -d "$stage/whdload" && $any_version -eq 1 ]]; then
    cp -R "$repo/whdload" "$stage/whdload"
fi
# The WHDLoad files the host installs for a WHDLoad launch (whdload/NOTICE.md) come with the
# Windows package's data folders.
[[ -f "$stage/whdload/MANIFEST.txt" && -d "$stage/whdload/WHDLoad_files/C" ]] ||
    die "$win_name has no whdload/ folder"
cp "$exe" "$stage/peekaboo"
cp "$headless" "$stage/peekaboo-headless"
chmod 755 "$stage/peekaboo" "$stage/peekaboo-headless"
cp "$core" "$stage/emulation/peekaboo_core.dylib"

cat > "$stage/README.txt" <<EOF
Peekaboo ($pkg)
$(printf '=%.0s' $(seq 1 $((${#pkg} + 11))))

macOS 14 or later on Apple Silicon (arm64). No installer - unzip it anywhere you can write to
(Peekaboo saves its settings, workspaces and ROM scan results next to the program) and run it
from Terminal:

    cd $pkg
    xattr -dr com.apple.quarantine .
    ./peekaboo

Peekaboo is not signed or notarised by Apple, so macOS refuses to run a downloaded copy until the
download mark is taken off; the xattr line does that for the whole folder, once.
Needs OpenGL 3.3, which every Apple Silicon Mac has.

Website: https://demoscene.au/peekaboo
Source and new releases: https://github.com/AdamKeher/peekaboo

What is in here
---------------
  peekaboo            The program
  peekaboo-headless   The emulator and its MCP tools with no window, for agents and scripts:
                      ./peekaboo-headless --mcp-token <token> prints the port it listens on.
                      See "Headless" in the README on GitHub.
  emulation/          The emulator core, Peekaboo's WinUAE fork (Kickstart ROMs are not included - see below)
  whdload/            The WHDLoad files a WHDLoad launch installs (whdload/NOTICE.md)
  extras/             Claude MCP bridge, VS Code "compile & run" extension, Chrome extension
  THIRD_PARTY_NOTICES.md   What Peekaboo is built on, and the licences

Kickstart ROMs and Workbench
----------------------------
Kickstart ROMs and Workbench disks are copyrighted, so they are not in this download. Use your
own: Amiga Forever, AmigaOS 3.2, or ROMs and disks dumped from your own Amiga. On the first start
the setup wizard looks for them (FS-UAE's ROM folder, or any folder you pick), identifies them by
their contents and copies the ROMs into emulation/.
Run it again from Help > Setup Wizard, or use Emulator > Preferences > System Files.

First steps
-----------
  * System files: the setup wizard on the first start, or Help > Setup Wizard.
  * Machine / ROM: Emulator > Preferences. The ROM folder defaults to emulation/ next to the program.
  * Floppy: File > Open an ADF, then run it. The TOSEC browser finds and downloads software.

Claude / MCP
------------
The MCP server is on (127.0.0.1:7475). A new token is generated on first start - see
Preferences > Claude / MCP Server, and extras/mcp/README.md for the Claude Desktop bridge.
EOF

zip="$out_dir/$pkg.zip"
rm -f "$zip"
(cd "$work" && ditto -c -k --keepParent "$pkg" "$zip")
echo "$zip"

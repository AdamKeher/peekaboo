#!/usr/bin/env bash
# Makes the Linux (x86-64) download from the Windows public package of the same version, as
# scripts/package_macos.sh makes the macOS one.
#
# Everything in a package except the programs is platform-independent - the data folders, the
# workspaces, the sanitised preferences, the TOSEC database, the extras - and is put together on
# Windows by scripts/package_peekaboo.ps1 -Public. So this takes that zip and removes its Windows
# programs: peekaboo.exe, peekaboo-headless.exe, the three MinGW runtime DLLs,
# emulation/peekaboo_core.dll and the
# Windows xfd-native and prowiz. In their place it puts the Linux peekaboo, peekaboo-headless,
# emulation/peekaboo_core.so and tools/, and writes a Linux README. The downloads hold the same
# data.
#
#   scripts/package_linux.sh [--any-version] <windows -public.zip> <programs dir> <out dir>
#
# <programs dir> holds what `scripts/build_linux_release.sh collect` archives: peekaboo,
# peekaboo-headless, emulation/peekaboo_core.so and, when the tools were bundled, tools/.
# Before packaging, the programs are checked against the oldest Linux a release supports
# (Ubuntu 22.04: glibc 2.35, GCC 12's libstdc++). They must load nothing a Linux desktop does
# not have.
#
# --any-version allows a Windows package of another version (a test build against the last
# release's package); the archive is then named ...-test. Prints the path of the archive it wrote.
set -euo pipefail

any_version=0
if [[ "${1:-}" == "--any-version" ]]; then any_version=1; shift; fi
if [[ $# -ne 3 ]]; then
    echo "usage: $0 [--any-version] <windows -public.zip> <programs dir> <out dir>" >&2
    exit 2
fi
win_zip=$1; programs=$2; out_dir=$3

die() { echo "package_linux.sh: $*" >&2; exit 1; }

for tool in unzip tar readelf; do
    command -v "$tool" >/dev/null || die "$tool is needed (readelf is in binutils)"
done
[[ -f "$win_zip" ]] || die "missing $win_zip"
programs=$(cd "$programs" && pwd)
for f in peekaboo peekaboo-headless emulation/peekaboo_core.so; do
    [[ -f "$programs/$f" ]] || die "$programs has no $f"
done

repo=$(cd "$(dirname "$0")/.." && pwd)
version=$(sed -nE 's/^project\(peekaboo VERSION ([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "$repo/CMakeLists.txt")
[[ -n "$version" ]] || die "no project() version in CMakeLists.txt"

win_name=$(basename "$win_zip" .zip)
[[ "$win_name" == Peekaboo-*-public ]] || die "$win_name is not a public package"
if [[ "$win_name" != "Peekaboo-$version-"* ]]; then
    [[ $any_version -eq 1 ]] || die "$win_name is not a $version package (--any-version for a test build)"
fi

# --- The programs: x86-64 ELF, built for the oldest supported Linux, loading only what a desktop
# has. A library from vcpkg or the build machine would be on the build machine only, and a symbol
# version newer than the floor would stop the program on an older system before main().
glibc_floor=2.35       # Ubuntu 22.04
glibcxx_floor=3.4.30   # GCC 12's libstdc++, Ubuntu 22.04's C++ runtime
cxxabi_floor=1.3.13
system_libs=(
    # glibc and the compiler runtime
    ld-linux-x86-64.so.2 libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 librt.so.1
    libstdc++.so.6 libgcc_s.so.1
    # OpenGL, X11, Wayland: the window (GLFW) and its drawing
    libGL.so.1 libOpenGL.so.0 libGLX.so.0 libEGL.so.1 libX11.so.6 libX11-xcb.so.1 libxcb.so.1
    libXext.so.6 libXrandr.so.2 libXinerama.so.1 libXcursor.so.1 libXi.so.6 libxkbcommon.so.0
    libwayland-client.so.0 libwayland-cursor.so.0 libwayland-egl.so.1
    # the file dialogs, through the desktop's portal
    libdbus-1.so.3
)

declare -A allowed
for lib in "${system_libs[@]}"; do allowed[$lib]=1; done

newest() { sort -uV | tail -n 1; }
not_after() { [[ -z "$1" || "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -n 1)" == "$2" ]]; }

check_elf() {
    local f=$1 name
    name=${f#"$programs"/}
    readelf -h "$f" 2>/dev/null | grep -q 'Machine:.*X86-64' || die "$name is not an x86-64 ELF"
    local lib
    while read -r lib; do
        [[ -n "${allowed[$lib]:-}" ]] || die "$name loads $lib, which a Linux desktop may not have"
    done < <(readelf -d "$f" | sed -nE 's/.*\(NEEDED\).*\[(.*)\].*/\1/p')
    local needs glibc glibcxx cxxabi
    needs=$(readelf -V -W "$f" | sed -nE 's/.*Name: ([A-Z]+_[0-9.]+).*/\1/p')
    glibc=$(sed -nE 's/^GLIBC_([0-9.]+)$/\1/p' <<<"$needs" | newest)
    glibcxx=$(sed -nE 's/^GLIBCXX_([0-9.]+)$/\1/p' <<<"$needs" | newest)
    cxxabi=$(sed -nE 's/^CXXABI_([0-9.]+)$/\1/p' <<<"$needs" | newest)
    not_after "$glibc" "$glibc_floor" || die "$name needs glibc $glibc, newer than $glibc_floor"
    not_after "$glibcxx" "$glibcxx_floor" ||
        die "$name needs libstdc++ GLIBCXX_$glibcxx, newer than $glibcxx_floor (GCC 12)"
    not_after "$cxxabi" "$cxxabi_floor" || die "$name needs CXXABI_$cxxabi, newer than $cxxabi_floor"
    echo "  $name: glibc ${glibc:-none}, libstdc++ ${glibcxx:-none}" >&2
}

echo "Checking the programs against Ubuntu 22.04 (glibc $glibc_floor):" >&2
check_elf "$programs/peekaboo"
check_elf "$programs/peekaboo-headless"
check_elf "$programs/emulation/peekaboo_core.so"
for t in xfdnative prowiz; do
    if [[ -f "$programs/tools/$t" ]]; then check_elf "$programs/tools/$t"; fi
done

# --- The package.
pkg="Peekaboo-$version-linux-x86_64"
[[ $any_version -eq 1 && "$win_name" != "Peekaboo-$version-"* ]] && pkg="$pkg-test"
mkdir -p "$out_dir"
out_dir=$(cd "$out_dir" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

unzip -q "$win_zip" -d "$work"
[[ -d "$work/$win_name" ]] || die "$(basename "$win_zip") does not hold a $win_name/ folder"
stage="$work/$pkg"
mv "$work/$win_name" "$stage"

# The Windows programs out. (A package from before 0.9.5 has no peekaboo-headless.exe; one from
# before 0.9.6 has PuAE's core, puae_libretro.dll, which a ci/ run's base package, the latest
# release's, can still be.)
rm -f "$stage/peekaboo.exe" "$stage/peekaboo-headless.exe" \
      "$stage/libgcc_s_seh-1.dll" "$stage/libstdc++-6.dll" \
      "$stage/libwinpthread-1.dll" "$stage/emulation/peekaboo_core.dll" \
      "$stage/emulation/puae_libretro.dll" \
      "$stage/tools/xfdnative.exe" "$stage/tools/prowiz.exe"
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

# A zip made on Windows carries no Unix modes: everything readable, the programs executable.
find "$stage" -type d -exec chmod 755 {} +
find "$stage" -type f -exec chmod 644 {} +

# The Linux programs in.
install -m 755 "$programs/peekaboo" "$stage/peekaboo"
install -m 755 "$programs/peekaboo-headless" "$stage/peekaboo-headless"
install -m 644 "$programs/emulation/peekaboo_core.so" "$stage/emulation/peekaboo_core.so"
# xfd-native and prowiz: the Linux builds cmake put in the build's tools/
# (cmake/RipToolsBundle.cmake), with their licences. Without those, no tools/ at all.
if [[ -f "$programs/tools/xfdnative" || -f "$programs/tools/prowiz" ]]; then
    mkdir -p "$stage/tools"
    for t in xfdnative prowiz; do
        if [[ -f "$programs/tools/$t" ]]; then
            install -m 755 "$programs/tools/$t" "$stage/tools/$t"
        fi
    done
    if [[ -d "$programs/tools/licenses" ]]; then
        rm -rf "$stage/tools/licenses"
        cp -R "$programs/tools/licenses" "$stage/tools/licenses"
        find "$stage/tools/licenses" -type d -exec chmod 755 {} +
        find "$stage/tools/licenses" -type f -exec chmod 644 {} +
    fi
else
    rm -rf "$stage/tools"
fi

tools_line=""
[[ ! -d "$stage/tools" ]] ||
    tools_line="  tools/              xfd-native and prowiz: crunched files, decrunching, music rips"$'\n'

cat > "$stage/README.txt" <<EOF
Peekaboo ($pkg)
$(printf '=%.0s' $(seq 1 $((${#pkg} + 11))))

Linux on x86-64 with glibc 2.35 or newer: Ubuntu 22.04 or later, Debian 12 or later, Fedora 36
or later, and the distributions built on them. Needs OpenGL 3.3 and an X11 or Wayland desktop.
No installer - unpack it anywhere you can write to (Peekaboo saves its settings, workspaces and
ROM scan results next to the program) and run it:

    tar -xzf $pkg.tar.gz
    cd $pkg
    ./peekaboo

The file dialogs use the desktop's file chooser portal (xdg-desktop-portal), which GNOME, KDE
and most desktops have. They need the session's D-Bus, which every desktop session has. Started
outside one (over SSH, say), Peekaboo runs, but its file dialogs report an error; this gives
them a bus: dbus-run-session ./peekaboo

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
${tools_line}  extras/             Claude MCP bridge, VS Code "compile & run" extension, Chrome extension
  THIRD_PARTY_NOTICES.md   What Peekaboo is built on, and the licences

Kickstart ROMs and Workbench
----------------------------
Kickstart ROMs and Workbench disks are copyrighted, so they are not in this download. Use your
own: Amiga Forever, AmigaOS 3.2, or ROMs and disks dumped from your own Amiga. On the first start
the setup wizard looks for them (FS-UAE's Kickstarts folder, or any folder you pick), identifies
them by their contents and copies the ROMs into emulation/.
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
chmod 644 "$stage/README.txt"

tgz="$out_dir/$pkg.tar.gz"
rm -f "$tgz"
tar --owner=0 --group=0 --numeric-owner -czf "$tgz" -C "$work" "$pkg"
echo "$tgz"

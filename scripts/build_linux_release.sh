#!/usr/bin/env bash
# Builds and checks Peekaboo's Linux release on Ubuntu 22.04, as .github/workflows/linux-release.yml
# does. Any ubuntu:22.04 container can reproduce a CI failure: run the same stages there.
#
# Ubuntu 22.04 is the oldest Linux a release supports. The programs are linked against its glibc
# (2.35) and its C++ runtime (GCC 12's libstdc++), so they run on that and anything newer:
# Ubuntu 22.04+, Debian 12+, Fedora 36+, and the distributions built on them. A build made on a
# newer system would quietly raise that floor, which is why releases are built in a 22.04
# container.
#
#   scripts/build_linux_release.sh deps            as root: compilers, tools and -dev packages
#   scripts/build_linux_release.sh build           the core, peekaboo and peekaboo-headless
#                                                  (release preset), then the headless preset
#                                                  (no GUI) and its tests
#   scripts/build_linux_release.sh collect <tgz>   the built programs, for package_linux.sh
#   scripts/build_linux_release.sh runtime-deps    as root, on a stock system: what the packaged
#                                                  programs load, plus Xvfb and curl to test them
#   scripts/build_linux_release.sh smoke <package dir> <headless_mcp_test>
#                                                  runs an unpacked package: peekaboo-headless
#                                                  through its end-to-end test, peekaboo under
#                                                  Xvfb through its MCP server
set -euo pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "build_linux_release.sh: $*" >&2; exit 1; }

# CMake 3.25 or newer is needed by the presets; 22.04 ships 3.22.
cmake_version=3.31.6
cmake_sha256=5a1133ff103c71eb5120e2cc3de922733e7d8a26a98ae716397e8676adb367bf

build_packages=(
    # compilers and tools: GCC 12 is the newest compiler whose C++ runtime 22.04 has
    build-essential gcc-12 g++-12 git curl ca-certificates zip unzip tar xz-utils pkg-config
    ninja-build python3 autoconf automake libtool autoconf-archive
    # GLFW (X11 and Wayland), OpenGL, the file dialogs' D-Bus portal
    xorg-dev libgl-dev libglu1-mesa-dev libxkbcommon-dev libwayland-dev wayland-protocols
    libgtk-3-dev libdbus-1-dev
)

# What the packaged programs need to run, and to be run here: OpenGL through Mesa, the X11
# libraries GLFW opens, D-Bus and a session bus (as every desktop has); Xvfb for a display, curl
# to talk to the MCP server.
runtime_packages=(
    libgl1 libgl1-mesa-dri libglx-mesa0 libegl1 libx11-6 libx11-xcb1 libxrandr2 libxinerama1
    libxcursor1 libxi6 libxext6 libxkbcommon0 libwayland-client0 libwayland-cursor0
    libwayland-egl1 libdbus-1-3 dbus xvfb xauth curl ca-certificates
)

require_root() { [[ $(id -u) -eq 0 ]] || die "$1 installs packages: run it as root"; }

apt_install() {
    export DEBIAN_FRONTEND=noninteractive
    apt-get update
    apt-get install -y --no-install-recommends "$@"
}

warn_if_not_jammy() {
    # shellcheck disable=SC1091
    . /etc/os-release
    if [[ "${ID:-}" != ubuntu || "${VERSION_ID:-}" != 22.04 ]]; then
        echo "warning: this is ${PRETTY_NAME:-an unknown system}, not Ubuntu 22.04; a release" \
             "built here needs that system's libraries or newer" >&2
    fi
}

deps() {
    require_root deps
    warn_if_not_jammy
    apt_install "${build_packages[@]}"
    if ! cmake --version 2>/dev/null | grep -q "version $cmake_version"; then
        local tgz=/tmp/cmake-$cmake_version.tar.gz
        curl -fsSL -o "$tgz" "https://github.com/Kitware/CMake/releases/download/v$cmake_version/cmake-$cmake_version-linux-x86_64.tar.gz"
        echo "$cmake_sha256  $tgz" | sha256sum -c -
        rm -rf /opt/cmake && mkdir -p /opt/cmake
        tar -xzf "$tgz" -C /opt/cmake --strip-components=1
        ln -sf /opt/cmake/bin/cmake /opt/cmake/bin/ctest /opt/cmake/bin/cpack /usr/local/bin/
        rm -f "$tgz"
    fi
    cmake --version | head -1
    gcc-12 --version | head -1
}

build() {
    cd "$repo"
    warn_if_not_jammy
    # GCC 12 for everything: the core, every vcpkg dependency and Peekaboo itself.
    export CC="${CC:-gcc-12}" CXX="${CXX:-g++-12}"
    command -v "$CC" >/dev/null || die "$CC not found (the deps stage installs it)"
    command -v "$CXX" >/dev/null || die "$CXX not found (the deps stage installs it)"
    if [[ ! -x vcpkg/vcpkg ]]; then
        [[ -d vcpkg/.git ]] || git clone https://github.com/microsoft/vcpkg.git vcpkg
        ./vcpkg/bootstrap-vcpkg.sh -disableMetrics
    fi

    # The build makes the core (Peekaboo's WinUAE fork at CMakeLists.txt's pin, or the clone
    # at external/winuae; PEEKABOO_WINUAE_GIT_REPOSITORY fetches from elsewhere).
    # Exocet's bundle is Windows-only, as in the macOS build.
    cmake --preset release -DADM_EXOCET_BUNDLE=OFF
    cmake --build build/release --target peekaboo peekaboo-headless headless_mcp_test

    # The headless preset: no GLFW, OpenGL, Dear ImGui or file dialogs (ADM_BUILD_GUI=OFF). It is
    # how peekaboo-headless is built on machines with no display, and nothing else builds it.
    cmake --preset headless
    cmake --build build/headless
    ctest --test-dir build/headless -L headless --output-on-failure
}

collect() {
    local out=${1:?collect needs the archive to write}
    cd "$repo/build/release"
    local files=(peekaboo peekaboo-headless headless_mcp_test emulation/peekaboo_core.so)
    [[ -d tools ]] && files+=(tools)
    for f in "${files[@]}"; do [[ -e "$f" ]] || die "build/release/$f is missing"; done
    # One archive: an Actions artifact does not keep the executable bits.
    tar -czf "$out" "${files[@]}"
    echo "$out"
}

runtime_deps() {
    require_root runtime-deps
    apt_install "${runtime_packages[@]}"
}

smoke() {
    local dir=${1:?smoke needs the unpacked package} test=${2:?smoke needs headless_mcp_test}
    dir=$(cd "$dir" && pwd)
    for f in peekaboo peekaboo-headless emulation/peekaboo_core.so; do
        [[ -f "$dir/$f" ]] || die "$dir has no $f"
    done

    echo "== peekaboo-headless: the end-to-end test"
    "$test" "$dir/peekaboo-headless"

    echo "== peekaboo: started under Xvfb, driven through its MCP server"
    local work port=27475 token=smoke-test display=:87
    work=$(mktemp -d)
    Xvfb "$display" -screen 0 1280x800x24 -nolisten tcp >"$work/xvfb.log" 2>&1 &
    local xvfb=$! socket=/tmp/.X11-unix/X${display#:}
    for _ in $(seq 1 20); do
        [[ -S "$socket" ]] && break
        kill -0 "$xvfb" 2>/dev/null || break
        sleep 0.5
    done
    if [[ ! -S "$socket" ]]; then
        cat "$work/xvfb.log" >&2
        kill "$xvfb" 2>/dev/null || true
        die "Xvfb did not start"
    fi
    # Xvfb's display only: GLFW prefers Wayland when it finds a compositor, through
    # WAYLAND_DISPLAY or the default socket in XDG_RUNTIME_DIR. The file dialogs need a D-Bus
    # session bus, as a desktop session has: dbus-run-session gives the program one. setsid puts
    # the lot in one process group, to be stopped together.
    env -u WAYLAND_DISPLAY -u XDG_RUNTIME_DIR DISPLAY="$display" LIBGL_ALWAYS_SOFTWARE=1 \
        setsid dbus-run-session -- "$dir/peekaboo" --hidden --silent \
        --profile "$work/profile" --mcp-port "$port" --mcp-token "$token" \
        >"$work/peekaboo.log" 2>&1 &
    local app=$!
    stop_all() {
        kill -TERM -- "-$app" 2>/dev/null || true
        for _ in $(seq 1 20); do kill -0 "$app" 2>/dev/null || break; sleep 0.5; done
        kill -KILL -- "-$app" 2>/dev/null || true
        kill "$xvfb" 2>/dev/null || true
    }
    fail() {
        echo "FAIL  $*" >&2
        echo "--- the last of peekaboo's log:" >&2
        tail -n 60 "$work/peekaboo.log" >&2 || true
        stop_all
        exit 1
    }
    tool() {
        local args=${2:-'{}'}
        curl -fsS -m 300 -H "X-Peekaboo-Token: $token" -H 'Content-Type: application/json' \
            -d "{\"name\":\"$1\",\"args\":$args}" "http://127.0.0.1:$port/tool"
    }

    local tools=""
    for _ in $(seq 1 120); do
        kill -0 "$app" 2>/dev/null || fail "peekaboo exited during start-up"
        tools=$(curl -fsS -m 5 -H "X-Peekaboo-Token: $token" "http://127.0.0.1:$port/tools" \
                2>/dev/null) && break
        sleep 1
    done
    [[ -n "$tools" ]] || fail "the MCP server did not answer within 120 s"
    local count
    # One inputSchema per tool. ("name" also matches the arguments called name, and their
    # required lists: 221 for 204 tools in 0.9.4.)
    count=$(grep -o '"inputSchema"' <<<"$tools" | wc -l)
    [[ $count -gt 100 ]] || fail "the manifest lists $count tools"
    echo "PASS  the MCP server answers: $count tools"

    local reply
    reply=$(tool start) || fail "start: no reply"
    grep -q '"running":true' <<<"$reply" || fail "start: $reply"
    echo "PASS  start: the machine runs"
    reply=$(tool run_until_frame '{"frame":100,"wait":true,"turbo":true}') ||
        fail "run_until_frame: no reply"
    grep -q '"reached":true' <<<"$reply" || fail "run_until_frame: $reply"
    echo "PASS  run_until_frame reaches frame 100"
    reply=$(tool read_memory '{"addr":"0","len":8}') || fail "read_memory: no reply"
    grep -q '"hex"' <<<"$reply" || fail "read_memory: $reply"
    echo "PASS  read_memory"

    stop_all
    rm -rf "$work"
    echo "all smoke checks passed"
}

stage=${1:-}
shift || true
case "$stage" in
    deps) deps ;;
    build) build ;;
    collect) collect "$@" ;;
    runtime-deps) runtime_deps ;;
    smoke) smoke "$@" ;;
    *) die "usage: $0 deps | build | collect <tgz> | runtime-deps | smoke <package dir> <headless_mcp_test>" ;;
esac

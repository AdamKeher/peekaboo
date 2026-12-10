# Peekaboo overlay: the system's D-Bus instead of vcpkg's.
#
# nativefiledialog-extended depends on dbus on Linux (it talks to the desktop portal for its file
# dialogs). vcpkg's own dbus port defaults to its systemd feature, and a dependent port cannot
# turn that off, so the stock port builds dbus, libsystemd, libmount, libcap, libxcrypt and gperf
# from source - several of them autotools projects that need autoconf, automake, libtool and
# autopoint from the system anyway. Every Linux desktop this application can run on already has
# libdbus-1; its development package is one line to install and is all the dialog library needs.
#
# So this port builds nothing. It checks that the system package is there and hands its
# pkg-config file to vcpkg's tree, which is where the dialog library's build looks.
find_program(SYSTEM_PKG_CONFIG NAMES pkg-config pkgconf PATHS /usr/bin /usr/local/bin NO_DEFAULT_PATH)
if(NOT SYSTEM_PKG_CONFIG)
    message(FATAL_ERROR "pkg-config was not found in /usr/bin or /usr/local/bin; it is needed to locate the system's D-Bus.")
endif()

execute_process(
    COMMAND "${SYSTEM_PKG_CONFIG}" --variable=pcfiledir dbus-1
    OUTPUT_VARIABLE DBUS_PC_DIR
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE DBUS_PC_RESULT
)
if(NOT DBUS_PC_RESULT EQUAL 0 OR NOT EXISTS "${DBUS_PC_DIR}/dbus-1.pc")
    message(FATAL_ERROR
        "The system's D-Bus development files were not found (pkg-config has no dbus-1).\n"
        "On Debian and Ubuntu:  sudo apt install libdbus-1-dev\n"
        "On Fedora:             sudo dnf install dbus-devel\n"
        "On Arch:               sudo pacman -S dbus")
endif()

file(INSTALL "${DBUS_PC_DIR}/dbus-1.pc" DESTINATION "${CURRENT_PACKAGES_DIR}/lib/pkgconfig")
if(NOT VCPKG_BUILD_TYPE)
    file(INSTALL "${DBUS_PC_DIR}/dbus-1.pc" DESTINATION "${CURRENT_PACKAGES_DIR}/debug/lib/pkgconfig")
endif()
file(WRITE "${CURRENT_PACKAGES_DIR}/share/${PORT}/copyright"
    "This port installs no D-Bus code: it points at the copy on the system, which carries its own licence (AFL-2.1 OR GPL-2.0-or-later).\n")

set(VCPKG_POLICY_EMPTY_INCLUDE_FOLDER enabled)
set(VCPKG_POLICY_SKIP_ABSOLUTE_PATHS_CHECK enabled)

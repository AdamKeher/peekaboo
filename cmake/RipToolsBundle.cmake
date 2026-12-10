# xfd-native and prowiz, shipped beside the executable in tools/.
#
# They are separate programs Peekaboo runs and reads JSON from (src/core/RipTools.h), never linked
# in: a newer release dropped into tools/, or named in Preferences > General, is picked up without
# rebuilding Peekaboo. What a Peekaboo release ships is pinned here - a version and the SHA-256 of
# each release archive, from that release's SHA256SUMS - so bumping it is a change to this file.
#
#   ADM_RIPTOOLS_BUNDLE                  download the pinned releases (on in the release presets)
#   ADM_XFDNATIVE_EXE / ADM_PROWIZ_EXE   or copy a local build: the path of its executable
#
# A pin left empty skips that download with a note, so a release before the tool's own release
# still builds; Peekaboo then finds the tool through Preferences or PATH.

option(ADM_RIPTOOLS_BUNDLE "Ship the pinned xfd-native and prowiz releases in tools/" OFF)
set(ADM_XFDNATIVE_EXE "" CACHE FILEPATH "Copy this xfdnative executable into tools/")
set(ADM_PROWIZ_EXE "" CACHE FILEPATH "Copy this prowiz executable into tools/")

set(RIPTOOLS_XFD_VERSION 0.5.0)
set(RIPTOOLS_PROWIZ_VERSION 2.2.0)

# SHA-256 of each archive. xfd-native names its Windows package windows-x64, prowiz windows-x86_64.
set(_xfd_sha_windows 82de2da8e0893438d74635b960a0200c0abf7b42f40a5d937c5d5618061d6a58)
set(_xfd_sha_linux_x86_64 2cbd928abeee9812c5958345b4ab4ad8bab5959e7427b07446652084d1769d77)
set(_xfd_sha_linux_arm64 898ad490bdba8eb21c67dae9e11fdf7d40b8c2ade579f504b68b3e3098a8d246)
set(_xfd_sha_macos 6a8a15302f68e383b5c5ba5fde003e45cf43c09c294830538163853251ac460f)
set(_pw_sha_windows 068579454dd1928a3c548f3ba262490c001812f427fc411ca1a8a0abe24a8598)
set(_pw_sha_linux_x86_64 01246aef3cbe594e1f6a35bba408e663066b18b308645ad9e865d768dde3fa0e)
set(_pw_sha_linux_arm64 38ac65f342f4899b19f525c7f0bb8deae73f760d7badc9ff7d80f0b4d80f7efb)
set(_pw_sha_macos 55a71f50f4021377252d54657db69ac47e19298d0c8d225e977a31911bcc245e)

set(_rt_tools ${CMAKE_BINARY_DIR}/tools)

# Copies a local build of one tool into tools/
function(_riptools_copy exe name)
    if(NOT exe)
        return()
    endif()
    if(NOT EXISTS ${exe})
        message(FATAL_ERROR "RipTools: ${exe} does not exist")
    endif()
    file(MAKE_DIRECTORY ${_rt_tools})
    file(COPY_FILE ${exe} ${_rt_tools}/${name}${CMAKE_EXECUTABLE_SUFFIX} ONLY_IF_DIFFERENT)
    message(STATUS "RipTools: ${name} copied from ${exe}")
endfunction()

# Downloads one tool's pinned release archive, checks it and unpacks its executable into tools/,
# with the licence and readme in tools/licenses/<repo>/
function(_riptools_fetch repo exe version package sha)
    set(_stamp ${_rt_tools}/.${repo}-${version})
    if(EXISTS ${_stamp})
        return()
    endif()
    if(NOT sha)
        message(STATUS "RipTools: ${repo} ${version} is not pinned for this platform - not bundled")
        return()
    endif()
    if(WIN32)
        set(_archive ${package}.zip)
    else()
        set(_archive ${package}.tar.gz)
    endif()
    set(_dl ${CMAKE_BINARY_DIR}/_deps/riptools)
    message(STATUS "RipTools: fetching ${repo} ${version}")
    file(DOWNLOAD https://github.com/AdamKeher/${repo}/releases/download/v${version}/${_archive}
         ${_dl}/${_archive} EXPECTED_HASH SHA256=${sha} STATUS _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "RipTools: could not download ${_archive}: ${_st}")
    endif()
    file(REMOVE_RECURSE ${_dl}/${package})
    file(ARCHIVE_EXTRACT INPUT ${_dl}/${_archive} DESTINATION ${_dl})
    file(MAKE_DIRECTORY ${_rt_tools}/licenses/${repo})
    file(COPY_FILE ${_dl}/${package}/${exe}${CMAKE_EXECUTABLE_SUFFIX}
         ${_rt_tools}/${exe}${CMAKE_EXECUTABLE_SUFFIX})
    file(GLOB _docs ${_dl}/${package}/README* ${_dl}/${package}/LICENSE* ${_dl}/${package}/COPYING*
         ${_dl}/${package}/THIRD_PARTY*)
    file(COPY ${_docs} DESTINATION ${_rt_tools}/licenses/${repo})
    if(EXISTS ${_dl}/${package}/LICENSES)
        file(COPY ${_dl}/${package}/LICENSES DESTINATION ${_rt_tools}/licenses/${repo})
    endif()
    file(GLOB _old ${_rt_tools}/.${repo}-*)
    if(_old)
        file(REMOVE ${_old})
    endif()
    file(WRITE ${_stamp} "${_archive}\n")
endfunction()

if(ADM_RIPTOOLS_BUNDLE)
    if(WIN32)
        set(_xfd_pkg windows-x64)
        set(_pw_pkg windows-x86_64)
        set(_xfd_sha ${_xfd_sha_windows})
        set(_pw_sha ${_pw_sha_windows})
    elseif(APPLE)
        set(_xfd_pkg macos-universal)
        set(_pw_pkg macos-universal)
        set(_xfd_sha ${_xfd_sha_macos})
        set(_pw_sha ${_pw_sha_macos})
    else()
        if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
            set(_arch arm64)
        else()
            set(_arch x86_64)
        endif()
        set(_xfd_pkg linux-${_arch})
        set(_pw_pkg linux-${_arch})
        set(_xfd_sha ${_xfd_sha_linux_${_arch}})
        set(_pw_sha ${_pw_sha_linux_${_arch}})
    endif()
    if(NOT ADM_XFDNATIVE_EXE)
        _riptools_fetch(xfd-native xfdnative ${RIPTOOLS_XFD_VERSION}
                        xfd-native-${RIPTOOLS_XFD_VERSION}-${_xfd_pkg} "${_xfd_sha}")
    endif()
    if(NOT ADM_PROWIZ_EXE)
        _riptools_fetch(prowiz prowiz ${RIPTOOLS_PROWIZ_VERSION}
                        prowiz-${RIPTOOLS_PROWIZ_VERSION}-${_pw_pkg} "${_pw_sha}")
    endif()
endif()

_riptools_copy("${ADM_XFDNATIVE_EXE}" xfdnative)
_riptools_copy("${ADM_PROWIZ_EXE}" prowiz)

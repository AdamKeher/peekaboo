# libFuzzer build of the file-reader fuzz targets: `cmake --preset fuzz` on Linux with clang
# (fuzz/README.md). Reached from the top-level CMakeLists.txt when PEEKABOO_FUZZ is ON, which
# returns straight after, so nothing else of Peekaboo is configured.
#
# Only the readers are compiled - the source list below, the closure of what the targets
# include - with the two fetched C libraries under them. fmt and nlohmann_json are fetched too;
# zlib and libzip come from the system (zlib1g-dev, libzip-dev). No vcpkg.

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "PEEKABOO_FUZZ needs clang (libFuzzer): configure with the `fuzz` preset")
endif()
# clang 14 does not emit some of GCC 12's constexpr std::basic_string members, so std::u8string
# fails to link against the libstdc++ it finds; and its libc++ has no std::span from a range.
if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15)
    message(FATAL_ERROR "PEEKABOO_FUZZ needs clang 15 or newer, not ${CMAKE_CXX_COMPILER_VERSION}: "
                        "-DCMAKE_C_COMPILER=clang-15 -DCMAKE_CXX_COMPILER=clang++-15 (fuzz/README.md)")
endif()

include(${CMAKE_SOURCE_DIR}/fuzz/targets.cmake)

# build/fuzz/fuzz_<target>, where scripts/fuzz.sh and the README look.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

# Coverage instrumentation and ASan for everything, the fetched C libraries included, so a bug
# in adflib or xdms reached through our entry points is caught too. UBSan (fatal) only for our
# own code, below: the C libraries' own shifts and casts would stop every run otherwise.
set(_fuzz_instrument -fsanitize=fuzzer-no-link,address -fno-omit-frame-pointer -g -O1)
add_compile_options(${_fuzz_instrument})
add_link_options(-fsanitize=address)

set(FETCHCONTENT_UPDATES_DISCONNECTED ON)
include(${CMAKE_SOURCE_DIR}/cmake/AdfDeps.cmake)

FetchContent_Declare(
  fmt
  GIT_REPOSITORY https://github.com/fmtlib/fmt.git
  GIT_TAG        12.1.0
)
FetchContent_MakeAvailable(fmt)

FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

find_package(ZLIB REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBZIP REQUIRED IMPORTED_TARGET libzip)
find_package(Threads REQUIRED)

add_library(peekaboo_fuzz_readers STATIC
    ${CMAKE_SOURCE_DIR}/src/core/AdfWrapper.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AmigaMfmDecoder.cpp
    ${CMAKE_SOURCE_DIR}/src/core/BlockAnalyzer.cpp
    ${CMAKE_SOURCE_DIR}/src/core/BlockReader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/CdMedia.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DebugFrame.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DebugInline.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DebugLines.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DebugSymbols.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DebugVariables.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DiskSwapper.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DmsConverter.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DmsParser.cpp
    ${CMAKE_SOURCE_DIR}/src/core/DwarfReader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/ElfHunkMap.cpp
    ${CMAKE_SOURCE_DIR}/src/core/ExtAdfConverter.cpp
    ${CMAKE_SOURCE_DIR}/src/core/FdiConverter.cpp
    ${CMAKE_SOURCE_DIR}/src/core/FileOperations.cpp
    ${CMAKE_SOURCE_DIR}/src/core/FrameDigest.cpp
    ${CMAKE_SOURCE_DIR}/src/core/FrameHistory.cpp
    ${CMAKE_SOURCE_DIR}/src/core/FrameInputCodec.cpp
    ${CMAKE_SOURCE_DIR}/src/core/GreaseweazelReader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/GzipUtils.cpp
    ${CMAKE_SOURCE_DIR}/src/core/HardfileInspector.cpp
    ${CMAKE_SOURCE_DIR}/src/core/HostDirectoryDocument.cpp
    ${CMAKE_SOURCE_DIR}/src/core/HostMountService.cpp
    ${CMAKE_SOURCE_DIR}/src/core/HunkDebugInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/core/HunkParser.cpp
    ${CMAKE_SOURCE_DIR}/src/core/Logger.cpp
    ${CMAKE_SOURCE_DIR}/src/core/MemoryDevice.cpp
    ${CMAKE_SOURCE_DIR}/src/core/RipTools.cpp
    ${CMAKE_SOURCE_DIR}/src/core/ScenarioFile.cpp
    ${CMAKE_SOURCE_DIR}/src/core/ScpConverter.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SegListResolver.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SessionSerializer.cpp
    ${CMAKE_SOURCE_DIR}/src/core/StackUnwinder.cpp
    ${CMAKE_SOURCE_DIR}/src/core/Subprocess.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SymbolAttach.cpp
    ${CMAKE_SOURCE_DIR}/src/core/UaeSavestate.cpp
    ${CMAKE_SOURCE_DIR}/src/core/UssState.cpp
)
# Constants.h includes the version header the main build generates from project().
configure_file(${CMAKE_SOURCE_DIR}/src/core/PeekabooVersion.h.in
               ${CMAKE_BINARY_DIR}/generated_version/PeekabooVersion.h @ONLY)
target_include_directories(peekaboo_fuzz_readers PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/generated_version)
target_compile_features(peekaboo_fuzz_readers PUBLIC cxx_std_20)
target_compile_definitions(peekaboo_fuzz_readers PUBLIC ADM_NO_GL)
target_compile_options(peekaboo_fuzz_readers PRIVATE
    -fsanitize=undefined -fno-sanitize-recover=undefined)
target_link_libraries(peekaboo_fuzz_readers PUBLIC
    adf xdms_lib fmt::fmt nlohmann_json::nlohmann_json ZLIB::ZLIB PkgConfig::LIBZIP
    Threads::Threads ${CMAKE_DL_LIBS})

# FdiConverter hands flux and "sectors described" FDI tracks to the core's fdi2raw once that is
# vendored in external/fdi2raw (as the main build's `fdi2raw` library): built the same way here.
if(EXISTS ${CMAKE_SOURCE_DIR}/external/fdi2raw/fdi2raw.c)
    add_library(fdi2raw STATIC
        ${CMAKE_SOURCE_DIR}/external/fdi2raw/fdi2raw.c
        ${CMAKE_SOURCE_DIR}/external/fdi2raw/fdi2raw_mem.c)
    target_include_directories(fdi2raw
        PUBLIC ${CMAKE_SOURCE_DIR}/external/fdi2raw
        PRIVATE ${CMAKE_SOURCE_DIR}/external/fdi2raw/compat)
    target_link_libraries(peekaboo_fuzz_readers PUBLIC fdi2raw)
endif()

# One executable per target, and beside them fuzz_inputs/<target>.txt: the seed paths
# scripts/fuzz.sh hands it (its corpus directory, then the extra fixture files targets.cmake
# names), so the script needs no list of its own.
foreach(_fuzz_target IN LISTS PEEKABOO_FUZZ_TARGETS)
    set(_fuzz_inputs "${CMAKE_SOURCE_DIR}/fuzz/corpus/${_fuzz_target}")
    foreach(_extra IN LISTS PEEKABOO_FUZZ_EXTRA_${_fuzz_target})
        if(EXISTS "${CMAKE_SOURCE_DIR}/${_extra}")
            list(APPEND _fuzz_inputs "${CMAKE_SOURCE_DIR}/${_extra}")
        endif()
    endforeach()
    list(JOIN _fuzz_inputs "\n" _fuzz_inputs_text)
    file(WRITE "${CMAKE_BINARY_DIR}/fuzz_inputs/${_fuzz_target}.txt" "${_fuzz_inputs_text}\n")

    add_executable(fuzz_${_fuzz_target} ${CMAKE_SOURCE_DIR}/fuzz/targets/${_fuzz_target}.cpp)
    target_compile_definitions(fuzz_${_fuzz_target} PRIVATE PEEKABOO_LIBFUZZER)
    target_compile_options(fuzz_${_fuzz_target} PRIVATE
        -fsanitize=undefined -fno-sanitize-recover=undefined)
    target_link_options(fuzz_${_fuzz_target} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(fuzz_${_fuzz_target} PRIVATE peekaboo_fuzz_readers)
endforeach()

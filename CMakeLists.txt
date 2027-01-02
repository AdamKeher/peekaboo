cmake_minimum_required(VERSION 3.25)

# Keep vcpkg's port builds on the same compiler this project links with.
#
# The x64-mingw-* triplets declare `VCPKG_ENV_PASSTHROUGH PATH` and locate gcc/g++ through PATH,
# while CMake uses the compiler recorded in the cache. A second MinGW installation earlier in
# PATH therefore builds the dependencies with a *different* libstdc++ than we link against —
# which stays silent until the two libstdc++ versions disagree on an ABI detail. GCC 16 replaced
# libstdc++'s std::call_once thread-local variables (__once_call / __once_callable) with accessor
# functions, so ports built by GCC 16 fail to link against GCC 15 with:
#   undefined reference to `std::__get_once_call()' / `std::__get_once_callable()'
#
# Putting our compiler's directory first in the PATH that vcpkg inherits removes the ambiguity.
# CMAKE_CXX_COMPILER comes from the cache, so this applies from the first re-configure onwards
# (a fresh configure has no compiler yet and falls back to plain PATH order, as before).
if(WIN32 AND CMAKE_CXX_COMPILER)
    get_filename_component(_adm_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    if(IS_DIRECTORY "${_adm_compiler_dir}")
        file(TO_NATIVE_PATH "${_adm_compiler_dir}" _adm_compiler_dir_native)
        set(ENV{PATH} "${_adm_compiler_dir_native};$ENV{PATH}")
    endif()
    unset(_adm_compiler_dir)
    unset(_adm_compiler_dir_native)
endif()

# Auto-detect MinGW and set the correct vcpkg triplet before project() loads the toolchain.
# Without this, vcpkg defaults to x64-windows (MSVC) on Windows which is incompatible with MinGW.
if(NOT DEFINED VCPKG_TARGET_TRIPLET)
    if(DEFINED ENV{MSYSTEM} OR CMAKE_C_COMPILER MATCHES "[Mm]in[Gg][Ww]")
        set(VCPKG_TARGET_TRIPLET "x64-mingw-static" CACHE STRING "")
        set(VCPKG_HOST_TRIPLET "x64-mingw-static" CACHE STRING "")
    elseif("$ENV{OS}" STREQUAL "Windows_NT" AND NOT MSVC)
        # Outside MSYS2 (e.g. IDE or cmd.exe): probe for MinGW gcc on PATH
        find_program(_GCC_PROBE gcc PATHS "C:/ProgramData/mingw64/mingw64/bin" ENV PATH)
        if(_GCC_PROBE AND NOT _GCC_PROBE MATCHES "[Cc]ygwin")
            set(VCPKG_TARGET_TRIPLET "x64-mingw-static" CACHE STRING "")
            set(VCPKG_HOST_TRIPLET "x64-mingw-static" CACHE STRING "")
        endif()
        unset(_GCC_PROBE CACHE)
    endif()
endif()

# The GUI application needs a window system and OpenGL: GLFW, glad, Dear ImGui and a native file
# dialog. OFF builds adm_core without them, and only the executables that link nothing else -
# peekaboo-headless and the emulator harnesses - for a machine with no display and no GL headers.
#
# Declared before project(), which is where the vcpkg toolchain reads the manifest: the GUI
# libraries (and gtest, whose unit_tests link Dear ImGui) are vcpkg.json's default features, and a
# headless configure must not ask vcpkg to build them.
option(ADM_BUILD_GUI "Build the GUI application (needs GLFW, OpenGL and Dear ImGui)" ON)
if(NOT ADM_BUILD_GUI)
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
endif()

project(peekaboo VERSION 0.9.7 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The libFuzzer build of the file-reader fuzz targets (Linux + clang; see fuzz/README.md). It
# builds only the readers and their fetched C libraries, with ASan + UBSan, and none of the app,
# so its preset (`fuzz`) uses no vcpkg toolchain. Every other build replays the same targets
# over their corpora as ctests (fuzz_replay, below).
option(PEEKABOO_FUZZ "Build the libFuzzer fuzz targets instead of Peekaboo (clang only)" OFF)
if(PEEKABOO_FUZZ)
    add_subdirectory(fuzz)
    return()
endif()

# --- Dependencies (via vcpkg) ---
if(ADM_BUILD_GUI)
    find_package(imgui CONFIG REQUIRED)
    find_package(glfw3 CONFIG REQUIRED)
    find_package(glad CONFIG REQUIRED)
    find_package(nfd CONFIG REQUIRED)
    find_package(md4c CONFIG REQUIRED)
endif()
find_package(tinyxml2 CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Crc32c CONFIG REQUIRED)
find_package(libzip CONFIG REQUIRED)
find_package(cpr CONFIG REQUIRED)
# zlib for the ZMBV capture codec. Already installed with libzip; declared so the capture code does
# not depend on libzip keeping it.
find_package(ZLIB REQUIRED)

# --- Local Dependencies ---
# adflib (managed by FetchContent)
include(FetchContent)

# Exocet's kits: a bundled Python with the pinned lz4, and salvador (release presets)
include(${CMAKE_SOURCE_DIR}/cmake/ExocetBundle.cmake)
# xfd-native and prowiz in tools/: packers, decrunching and music rips (release presets)
include(${CMAKE_SOURCE_DIR}/cmake/RipToolsBundle.cmake)
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)
# adflib and xdms (xdms_lib), shared with the fuzz build
include(${CMAKE_SOURCE_DIR}/cmake/AdfDeps.cmake)

# cpp-httplib (header-only HTTP server for local Peekaboo API)
FetchContent_Declare(
  httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
  GIT_TAG        v0.18.1
)
set(HTTPLIB_REQUIRE_OPENSSL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(httplib)

# libdisk (from keirf/disk-utilities) — identifies named Amiga copy-protection
# track formats. We feed it the per-track MFM extracted via capsimg using its
# soft (in-memory) stream, then probe the format handlers. Optional: it is a
# large body of third-party C; disable if it fails to build on a platform.
option(ADM_ENABLE_LIBDISK "Build libdisk for IPF copy-protection identification" ON)
if(ADM_ENABLE_LIBDISK)
    FetchContent_Declare(
      disk_utilities
      GIT_REPOSITORY https://github.com/keirf/disk-utilities.git
      GIT_TAG        5e690f3aa248c4d66d2b233ba3e6f7147fbd0311
    )
    FetchContent_MakeAvailable(disk_utilities)

    # disk-utilities ships a Makefile, not CMake, so build the libdisk subset
    # here. Compile every format/container/stream unit (they cross-reference via
    # X-macro tables) but swap the proprietary CAPS stream for its stub: we do
    # our own capsimg decode and feed libdisk an in-memory soft stream.
    file(GLOB_RECURSE LIBDISK_FORMAT  "${disk_utilities_SOURCE_DIR}/libdisk/format/*.c")
    file(GLOB          LIBDISK_CONT   "${disk_utilities_SOURCE_DIR}/libdisk/container/*.c")
    file(GLOB          LIBDISK_STREAM "${disk_utilities_SOURCE_DIR}/libdisk/stream/*.c")
    list(FILTER LIBDISK_STREAM EXCLUDE REGEX "/caps\\.c$")

    add_library(libdisk STATIC
        ${disk_utilities_SOURCE_DIR}/libdisk/disk.c
        ${disk_utilities_SOURCE_DIR}/libdisk/util.c
        ${LIBDISK_FORMAT}
        ${LIBDISK_CONT}
        ${LIBDISK_STREAM}
    )
    target_include_directories(libdisk PUBLIC
        "${disk_utilities_SOURCE_DIR}/libdisk/include")
    # libdisk has its own crc32() (distinct from zlib's); rename it so it doesn't
    # clash at link time with the zlib pulled in by libzip. libdisk needs no zlib.
    target_compile_definitions(libdisk PRIVATE
        -D_GNU_SOURCE -D_CRT_SECURE_NO_WARNINGS -Dcrc32=adm_ld_crc32)
endif()

# RECOIL - Retro Computer Image Library (single-file C library for Amiga image formats)
add_library(recoil STATIC external/recoil/recoil.c)
target_include_directories(recoil PUBLIC external/recoil)
target_compile_definitions(recoil PRIVATE -D_CRT_SECURE_NO_WARNINGS)

# fdi2raw - the core's FDI track decoder, vendored so the browser reads flux and
# "sectors described" tracks the way the emulated drive does (external/fdi2raw/README.md)
add_library(fdi2raw STATIC external/fdi2raw/fdi2raw.c external/fdi2raw/fdi2raw_mem.c)
target_include_directories(fdi2raw PUBLIC external/fdi2raw PRIVATE external/fdi2raw/compat)
target_compile_definitions(fdi2raw PRIVATE -D_CRT_SECURE_NO_WARNINGS)
# Third-party code, kept as upstream wrote it
target_compile_options(fdi2raw PRIVATE $<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-w>)

# stb_image - single header image decoder (PNG/JPG) + writer (PNG)
add_library(stb_image STATIC external/stb/stb_image_impl.cpp external/stb/stb_image_write_impl.cpp)
target_include_directories(stb_image PUBLIC external/stb)

# nanosvg - single header SVG parser and rasterizer
add_library(nanosvg STATIC external/nanosvg/nanosvg_impl.cpp)
target_include_directories(nanosvg PUBLIC external/nanosvg)

# miniaudio - single header audio library
add_library(miniaudio INTERFACE)
target_include_directories(miniaudio INTERFACE external/miniaudio)

# libopenmpt - tracker music decoder
find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENMPT REQUIRED IMPORTED_TARGET libopenmpt)

# Default to VS-style folders for source groups
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# --- Core Library ---
# Split core logic into a library so it can be linked by both the app and tests
add_library(adm_core STATIC
    src/core/AdfWrapper.cpp
    src/core/AdfWrapper.h
    src/core/BlockAnalyzer.cpp
    src/core/BlockAnalyzer.h
    src/core/BlockReader.cpp
    src/core/BlockReader.h
    src/core/FileOperations.cpp
    src/core/FileOperations.h
    src/core/ZipUtils.cpp
    src/core/ZipUtils.h
    src/core/SessionSerializer.cpp
    src/core/SessionSerializer.h
    src/core/AmigaEmulator.cpp
    src/core/KickstartRoms.cpp
    src/core/SystemFiles.cpp
    src/core/SystemFiles.h
    src/core/AviRecorder.cpp
    src/core/AviRecorder.h
    src/core/ZmbvEncoder.cpp
    src/core/ZmbvEncoder.h
    src/core/CaptureFrame.cpp
    src/core/CaptureFrame.h
    src/core/FfmpegRecorder.cpp
    src/core/FfmpegRecorder.h
    src/core/VideoCaptureSink.cpp
    src/core/VideoCaptureSink.h
    src/core/AmigaEmulator.h
    src/core/coreapi/CoreApi.h
    src/core/coreapi/KeyCodes.cpp
    src/core/coreapi/KeyCodes.h
    src/core/coreapi/CoreLoader.cpp
    src/core/coreapi/NativeMachine.cpp
    src/core/coreapi/peekaboo_core.h
    src/core/EmulatorOptions.cpp
    src/core/EmulatorOptions.h
    src/core/HostExecutableLauncher.cpp
    src/core/HostExecutableLauncher.h
    src/core/HostMountService.cpp
    src/core/HostMountService.h
    src/core/HardfileInspector.cpp
    src/core/HardfileInspector.h
    src/core/WhdloadLaunch.cpp
    src/core/WhdloadInstall.cpp
    src/core/CdMedia.cpp
    src/core/CdMedia.h
    src/core/CoreWords.cpp
    src/core/CoreWords.h
    src/core/Cd32Fmv.cpp
    src/core/Cd32Fmv.h
    src/core/MachineConfig.cpp
    src/core/MachineConfig.h
    src/core/CpuExtState.cpp
    src/core/CpuExtState.h
    src/core/HostPorts.cpp
    src/core/HostPorts.h
    src/core/WhdloadLaunch.h
    src/core/WhdloadInstall.h
    src/core/HostDirectoryDocument.cpp
    src/core/HostDirectoryDocument.h
    src/core/BitplaneDecoder.cpp
    src/core/BitplaneDecoder.h
    src/core/PaletteUsage.cpp
    src/core/PaletteUsage.h
    src/core/GifRecorder.cpp
    src/core/GifRecorder.h
    src/core/ClipboardImage.cpp
    src/core/ClipboardImage.h
    src/core/Disassembler.cpp
    src/core/Disassembler.h
    src/core/CrassProfile.cpp
    src/core/CrassProfile.h
    src/core/CrassMemMap.cpp
    src/core/CrassMemMap.h
    src/core/ExocetActivity.cpp
    src/core/ExocetActivity.h
    src/core/ExocetBlock.cpp
    src/core/ExocetBlock.h
    src/core/ExocetDiskMap.cpp
    src/core/ExocetDiskMap.h
    src/core/ExocetEval.cpp
    src/core/ExocetEval.h
    src/core/ExocetKit.cpp
    src/core/ExocetKit.h
    src/core/ExocetSession.cpp
    src/core/ExocetSession.h
    src/core/ExocetPack.cpp
    src/core/ExocetPack.h
    src/core/ExocetQuery.cpp
    src/core/ExocetQuery.h
    src/core/DebugSymbols.cpp
    src/core/DebugSymbols.h
    src/core/DebugLines.cpp
    src/core/DebugLines.h
    src/core/DebugInline.cpp
    src/core/DebugInline.h
    src/core/DebugVariables.cpp
    src/core/DebugVariables.h
    src/core/DwarfReader.cpp
    src/core/DwarfReader.h
    src/core/SourceStepper.cpp
    src/core/SourceStepper.h
    src/core/CodeLocation.cpp
    src/core/CodeLocation.h
    src/core/GuestDebug.cpp
    src/core/CheckpointProfile.cpp
    src/core/CheckpointProfile.h
    src/core/DiskSwapper.cpp
    src/core/DiskSwapper.h
    src/core/FrameTiming.cpp
    src/core/MemoryHeatmap.cpp
    src/core/ChipChecks.cpp
    src/core/SmcReport.cpp
    src/core/CpuWaits.cpp
    src/core/FrameTiming.h
    src/core/GuestDebug.h
    src/core/SourceDebugHooks.h
    src/core/DebugFrame.cpp
    src/core/DebugFrame.h
    src/core/StackUnwinder.cpp
    src/core/StackUnwinder.h
    src/core/SourceDebugContext.cpp
    src/core/SourceDebugContext.h
    src/core/ElfHunkMap.cpp
    src/core/SymbolAttach.cpp
    src/core/LineCoverage.cpp
    src/core/TimeTravel.cpp
    src/core/McpAgentTools.cpp
    src/core/GdbPacketHandler.cpp
    src/core/DapRequestHandler.cpp
    src/core/DapRequestHandler.h
    src/core/DapTargetOps.h
    src/core/SegListResolver.cpp
    src/core/SegListResolver.h
    src/core/ProgramSymbols.cpp
    src/core/ProgramSymbols.h
    src/core/CpuProfiler.cpp
    src/core/CpuProfiler.h
    src/core/FunctionProfiler.cpp
    src/core/FunctionProfiler.h
    src/core/CallStackProfiler.cpp
    src/core/CallStackProfiler.h
    src/core/AsmHighlighter.cpp
    src/core/AsmHighlighter.h
    src/core/CSourceHighlighter.cpp
    src/core/CSourceHighlighter.h
    src/core/EditorLauncher.cpp
    src/core/EditorLauncher.h
    src/core/SourceFileCache.cpp
    src/core/SourceFileCache.h
    src/core/MemoryAnnotations.cpp
    src/core/MemoryLocks.cpp
    src/core/TrainerFile.cpp
    src/core/AnchorResolver.cpp
    src/core/MemoryAnnotations.h
    src/core/LibraryCallAnnotator.cpp
    src/core/LibraryCallAnnotator.h
    src/core/ArConsoleTypes.h
    src/core/ArMemoryAccess.cpp
    src/core/ArMemoryAccess.h
    src/core/EmulatorMemoryAccess.h
    src/core/ArCommandExocet.cpp
    src/core/ArCommandRipTools.cpp
    src/core/ArCommandInterpreter.cpp
    src/core/ArCommandInterpreter.h
    src/core/ArHostWiring.cpp
    src/core/ArHostWiring.h
    src/core/Assembler.h
    src/core/UaeAssembler.cpp
    src/core/UaeAssembler.h
    src/core/DmsConverter.cpp
    src/core/DmsConverter.h
    src/core/DmsParser.cpp
    src/core/DmsParser.h
    src/core/CapsImageLoader.cpp
    src/core/CapsImageLoader.h
    src/core/AmigaMfmDecoder.cpp
    src/core/AmigaMfmDecoder.h
    src/core/DiskProfiler.cpp
    src/core/RegWriteProfiler.cpp
    src/core/RegWriteProfiler.h
    src/core/LogSnapshots.cpp
    src/core/LogSnapshots.h
    src/core/MachineLogs.cpp
    src/core/MachineLogs.h
    src/core/ReverseSession.cpp
    src/core/ReverseSession.h
    src/core/GuestDebugService.cpp
    src/core/GuestDebugService.h
    src/core/PaulaState.cpp
    src/core/PaulaState.h
    src/core/SourceDebugEngine.cpp
    src/core/SourceDebugEngine.h
    src/core/CompiledProgram.cpp
    src/core/CompiledProgram.h
    src/core/ProgramDebugHooks.cpp
    src/core/ProgramDebugHooks.h
    src/core/TraceProfile.cpp
    src/core/TraceProfile.h
    src/core/MountedDisk.cpp
    src/core/MountedDisk.h
    src/core/RegisterNameTable.cpp
    src/core/RegisterNameTable.h
    src/core/BlitOpPresets.h
    src/core/LinePalette.cpp
    src/core/LinePalette.h
    src/core/DiskProfiler.h
    src/core/DiskLogSnapshot.h
    src/core/IpfConverter.cpp
    src/core/IpfConverter.h
    src/core/ExtAdfConverter.cpp
    src/core/ExtAdfConverter.h
    src/core/FdiConverter.cpp
    src/core/FdiConverter.h
    src/core/BlankDisk.cpp
    src/core/BlankDisk.h
    src/core/GzipUtils.cpp
    src/core/GzipUtils.h
    src/core/FloppyArchive.cpp
    src/core/FloppyArchive.h
    src/core/ScpConverter.cpp
    src/core/ScpConverter.h
    src/core/IpfTypes.h
    src/core/LibdiskClassifier.cpp
    src/core/LibdiskClassifier.h
    src/core/DataTypeManager.cpp
    src/core/DataTypeManager.h
    src/core/DefinitionManager.cpp
    src/core/DefinitionManager.h
    src/core/MemoryDevice.cpp
    src/core/MemoryDevice.h
    src/core/Constants.h
    src/core/Logger.cpp
    src/core/Logger.h
    src/core/ImageLoader.cpp
    src/core/ImageLoader.h
    src/core/AudioEngine.cpp
    src/core/CopperDisassembler.cpp
    src/core/CopperRaster.cpp
    src/core/CopperRaster.h
    src/core/RasterFrameMap.h
    src/core/AudioEngine.h
    src/core/AudioModule.cpp
    src/core/AudioModule.h
    src/core/AudioRecorder.cpp
    src/core/AudioRecorder.h
    src/core/AudioCushion.h
    src/core/WasapiPushOutput.cpp
    src/core/WasapiPushOutput.h
    src/core/HunkParser.cpp
    src/core/HunkParser.h
    src/core/ProgramImage.cpp
    src/core/ProgramImage.h
    src/core/DmaSlotCount.cpp
    src/core/DmaSlotCount.h
    src/core/VcdWriter.cpp
    src/core/VcdWriter.h
    src/core/WaveformCapture.cpp
    src/core/WaveformCapture.h
    src/core/PcmciaTypes.h
    src/core/WaveformTypes.h
    src/core/McpWaveformTools.cpp
    src/core/McpWaveformTools.h
    src/core/CdTrace.cpp
    src/core/CdTrace.h
    src/core/CpuConformance.cpp
    src/core/CpuConformance.h
    src/core/IlbmCodec.cpp
    src/core/IlbmCodec.h
    src/core/FaultInjection.cpp
    src/core/FaultInjection.h
    src/core/McpFaultTools.cpp
    src/core/McpFaultTools.h
    src/core/McpCdTraceTools.cpp
    src/core/McpCdTraceTools.h
    src/core/RegisterReplay.h
    src/core/IndexFrame.cpp
    src/core/IndexFrame.h
    src/core/DisplayPlanes.cpp
    src/core/DisplayPlanes.h
    src/core/DiskValidator.cpp
    src/core/DiskValidator.h
    src/core/BrainFile.cpp
    src/core/BrainFile.h
    src/core/BootBlockLibrary.cpp
    src/core/BootBlockLibrary.h
    src/core/DiskIdentifier.cpp
    src/core/DiskIdentifier.h
    src/core/GreaseweazelWriter.cpp
    src/core/GreaseweazelWriter.h
    src/core/GreaseweazelReader.cpp
    src/core/GreaseweazelReader.h
    src/core/DiskCompare.cpp
    src/core/DiskCompare.h
    src/core/Subprocess.cpp
    src/core/Subprocess.h
    src/core/RipTools.cpp
    src/core/RipTools.h
    src/core/RipHost.h
    src/core/RipToolsService.cpp
    src/core/RipToolsService.h
    src/core/DocumentPackers.cpp
    src/core/DocumentPackers.h
    src/core/SafeReader.h
    src/core/BigEndian.h
    src/core/JsonRead.h
    src/core/FloppyBridgeLimits.h
    src/core/SecureRandom.cpp
    src/core/SecureRandom.h
    src/core/PeekabooEvents.h
    src/core/BlitProfiler.cpp
    src/core/BartmanDraw.cpp
    src/core/BlitSources.cpp
    src/core/BlitProfiler.h
    src/core/DocumentTransfer.cpp
    src/core/DocumentTransfer.h
    src/core/PeekabooHttpServer.cpp
    src/core/PeekabooHttpServer.h
    src/core/GdbServer.cpp
    src/core/GdbServer.h
    src/core/DapServer.cpp
    src/core/DapServer.h
    src/core/McpServer.cpp
    src/core/McpServer.h
    src/core/MD5.cpp
    src/core/MD5.h
    src/core/TosecManager.cpp
    src/core/TosecManager.h
    src/core/DownloadManager.cpp
    src/core/DownloadManager.h
    src/core/UpdateChecker.cpp
    src/core/UpdateChecker.h
    src/core/DiskSearcher.cpp
    src/core/DiskSearcher.h
    src/core/MemorySearcher.cpp
    src/core/MemorySearcher.h
    src/core/DiskFileIndex.cpp
    src/core/DiskFileIndex.h
    src/core/ExecIntrospect.cpp
    src/core/ExecIntrospect.h
    src/core/MemorySnapshotStore.cpp
    src/core/MemorySnapshotStore.h
    src/core/AddressDescriber.cpp
    src/core/AddressDescriber.h
    src/core/LibraryCallTracer.cpp
    src/core/LibraryCallTracer.h
    src/core/ResidentScanner.cpp
    src/core/ResidentScanner.h
    src/core/CpuTraceHistory.cpp
    src/core/CpuTraceHistory.h
    src/core/ByteStream.h
    src/core/FrameDigest.cpp
    src/core/FrameDigest.h
    src/core/FrameColourCount.cpp
    src/core/FrameColourCount.h
    src/core/FrameInput.h
    src/core/FrameInputCodec.cpp
    src/core/FrameInputCodec.h
    src/core/FrameHistory.cpp
    src/core/FrameHistory.h
    src/core/ScenarioFile.cpp
    src/core/ScenarioFile.h
    src/core/ScenarioRequest.h
    src/core/ScenarioRunner.cpp
    src/core/ScenarioRunner.h
    src/core/FrameThumbnails.cpp
    src/core/FrameThumbnails.h
    src/core/FrameTimeline.cpp
    src/core/FrameTimeline.h
    src/core/LoopPacer.cpp
    src/core/LoopPacer.h
    src/core/BootBlockPreview.cpp
    src/core/BootBlockPreview.h
    src/core/M68kEffectiveAddress.cpp
    src/core/M68kEffectiveAddress.h
    src/core/UaeSavestate.cpp
    src/core/UaeSavestate.h
    src/core/EmulatorStateOps.cpp
    src/core/EmulatorStateOps.h
    src/core/BreakpointModel.cpp
    src/core/BreakpointModel.h
    src/core/DosBreakpoints.cpp
    src/core/DosBreakpoints.h
    src/core/Catches.cpp
    src/core/Catches.h
    src/core/GuruDecode.cpp
    src/core/GuruDecode.h
    src/core/PictureCompare.cpp
    src/core/PictureCompare.h
    src/core/PerfGate.cpp
    src/core/PerfGate.h
    src/core/ProfileExport.cpp
    src/core/ProfileExport.h
    src/core/HunkDebugInfo.cpp
    src/core/HunkDebugInfo.h
    src/core/Machine.cpp
    src/core/Machine.h
    src/core/MachineListener.h
    src/core/DebugSession.cpp
    src/core/DebugSession.h
    src/core/MachineRunControl.cpp
    src/core/MachineRunControl.h
    src/core/McpReTools.cpp
    src/core/McpRipTools.cpp
    src/core/McpReTools.h
    src/core/McpRipTools.h
    src/core/McpUiTools.cpp
    src/core/McpUiTools.h
    src/core/McpPortDeviceTools.cpp
    src/core/McpPortDeviceTools.h
    src/core/UiLayoutSnapshot.h
    src/core/McpToolHandler.cpp
    src/core/McpToolHandler.h
    src/core/RetroKeyNames.cpp
    src/core/RetroKeyNames.h
    src/core/InputConfig.cpp
    src/core/InputConfig.h
    src/core/PortDeviceInput.cpp
    src/core/PortDeviceInput.h
    src/core/AmigaKeyboardLayout.cpp
    src/core/AmigaKeyboardLayout.h
    src/core/Latin1Text.cpp
    src/core/Latin1Text.h
    src/core/EmulatorStateStore.cpp
    src/core/EmulatorStateStore.h
    src/core/UssState.cpp
    src/core/UssState.h
    src/core/FrameProfile.cpp
    src/core/FrameProfile.h
    src/core/SizeProfile.cpp
    src/core/SizeProfile.h
    src/core/McpProfileTools.cpp
    src/core/McpProfileTools.h
    src/core/PaulaStems.cpp
    src/core/PaulaStems.h
    src/core/ApngWriter.cpp
    src/core/ApngWriter.h
    src/core/WatchpointTypes.h
    src/core/McpConsoleTools.cpp
    src/core/McpConsoleTools.h
    src/core/KprintfBreakpoints.cpp
    src/core/KprintfBreakpoints.h
    src/core/debug/SnapshotBuilders.cpp
    src/core/debug/SnapshotBuilders.h
    src/core/validation/ElfSymbolResolver.cpp
    src/core/validation/ElfSymbolResolver.h
    src/core/validation/AmigaValidationMachine.cpp
    src/core/validation/AmigaValidationMachine.h
    src/core/validation/PtvProtocol.cpp
    src/core/validation/PtvProtocol.h
    src/core/validation/SemanticComparator.cpp
    src/core/validation/SemanticComparator.h
    src/core/validation/ValidationSuite.cpp
    src/core/validation/ValidationSuite.h
)
# The parts of adm_core that only the GUI application uses, and that need its libraries to
# compile: the application-window capture reads the GL framebuffer, the file operations open
# native file dialogs. Without them (ADM_NO_GL) AmigaEmulator.cpp leaves out its texture upload
# and its GLFW gamepads, and a screenshot comes from a copy of the frame kept in memory.
set(ADM_CORE_GUI_LIBS "")
if(ADM_BUILD_GUI)
    target_sources(adm_core PRIVATE
        src/core/FileOperationService.cpp
        src/core/FileOperationService.h
        src/core/AppCapture.cpp
        src/core/AppCapture.h
    )
    set(ADM_CORE_GUI_LIBS glad::glad glfw)
else()
    target_compile_definitions(adm_core PUBLIC ADM_NO_GL)
endif()
# Note: adflib target is defined in external/adflib/CMakeLists.txt (likely 'adflib' or 'ADFlib')
# We verified external/adflib/CMakeLists.txt defines project(adflib).
# Usually verification of source cmake is required, but standard is 'adflib'.
target_link_libraries(adm_core PUBLIC ZLIB::ZLIB adf fmt::fmt nlohmann_json::nlohmann_json xdms_lib recoil fdi2raw stb_image miniaudio PkgConfig::OPENMPT Crc32c::crc32c cpr::cpr tinyxml2::tinyxml2 ${ADM_CORE_GUI_LIBS} httplib::httplib ${CMAKE_DL_LIBS})
if(WIN32)
    # SecureRandom.cpp uses BCryptGenRandom for the OS CSPRNG.
    target_link_libraries(adm_core PUBLIC bcrypt winmm ole32)
endif()

# Layering guard: nothing compiled into adm_core may include the ui layer. This cycle existed
# (PeekabooHttpServer.h pulled a view header) and was broken deliberately; fail the configure
# rather than let it grow back. Files that legitimately span both layers (Application) live in
# adm_app instead.
get_target_property(_adm_core_sources adm_core SOURCES)
foreach(_src ${_adm_core_sources})
    if(_src MATCHES "\\.(cpp|h)$" AND EXISTS "${CMAKE_SOURCE_DIR}/${_src}")
        file(STRINGS "${CMAKE_SOURCE_DIR}/${_src}" _ui_includes REGEX "#include \"\\.\\./ui/")
        if(_ui_includes)
            message(FATAL_ERROR "adm_core source ${_src} includes the ui layer:\n${_ui_includes}\n"
                                "Invert the dependency (Ops struct / core-owned type) or move "
                                "the file into adm_app.")
        endif()
    endif()
endforeach()
target_include_directories(adm_core PUBLIC external/TinySHA1)
target_include_directories(adm_core PRIVATE external/gif)
# capsimg (SPS/CAPS) public headers — used header-only; the plugin is dlopen'd at runtime.
target_include_directories(adm_core PUBLIC external/capsimg)
target_include_directories(adm_core PUBLIC src)

# src/Secrets.h is gitignored and machine-local (screenscraper.fr credentials). A fresh clone
# used to fail to compile DiskIdentifier.cpp; fall back to committed empty defaults instead —
# the local file, when present, still wins because the src include dir is searched first.
if(NOT EXISTS ${CMAKE_SOURCE_DIR}/src/Secrets.h)
    message(STATUS "src/Secrets.h not found — building with empty screenscraper credentials "
                   "(disk identification lookups disabled; see src/Secrets.h.example)")
    configure_file(${CMAKE_SOURCE_DIR}/src/Secrets.h.example
                   ${CMAKE_BINARY_DIR}/generated_secrets/Secrets.h COPYONLY)
    target_include_directories(adm_core PUBLIC ${CMAKE_BINARY_DIR}/generated_secrets)
endif()

# The version is project()'s, in one place: the title bar, About, the console's VERSION and the
# exe's version resource read it from the generated PeekabooVersion.h, and
# scripts/package_peekaboo.ps1 names its zip from the exe's resource.
configure_file(${CMAKE_SOURCE_DIR}/src/core/PeekabooVersion.h.in
               ${CMAKE_BINARY_DIR}/generated_version/PeekabooVersion.h @ONLY)
target_include_directories(adm_core PUBLIC ${CMAKE_BINARY_DIR}/generated_version)

if(ADM_ENABLE_LIBDISK)
    target_link_libraries(adm_core PUBLIC libdisk)
    target_compile_definitions(adm_core PUBLIC ADM_HAVE_LIBDISK)
endif()
target_compile_features(adm_core PUBLIC cxx_std_20)


# --- Main Application ---
set(APP_SOURCES
    src/core/Application.cpp
    src/core/ApplicationDebugServers.cpp
    src/core/ApplicationRipTools.cpp
    src/core/ApplicationSourceDebug.cpp
    src/core/ApplicationGuestDebug.cpp
    src/core/ApplicationDiskSwapper.cpp
    src/core/Application.h
    src/ui/MainLayout.h
    src/ui/MainLayout.cpp
    src/ui/MenuIcons.h
    src/ui/MenuIcons.cpp
    src/ui/DriveChips.h
    src/ui/DriveChips.cpp
    src/ui/FileDrop.h
    src/ui/FileDrop.cpp
    src/ui/HostKeyNames.h
    src/ui/HostKeyNames.cpp
    src/ui/HostClipboard.h
    src/ui/HostClipboard.cpp
    src/ui/RemoteSession.h
    src/ui/RemoteSession.cpp
    src/ui/PanelManager.h
    src/ui/PanelManager.cpp
    src/ui/ColorManager.h
    src/ui/ColorManager.cpp
    src/ui/ArColorPalette.h
    src/ui/ArColorPalette.cpp
    src/ui/AddressLink.h
    src/ui/AddressLink.cpp
    src/ui/BlitDestPreview.h
    src/ui/BlitDestPreview.cpp
    src/ui/FramePreview.h
    src/ui/FramePreview.cpp
    src/ui/FontManager.h
    src/ui/FontManager.cpp
    src/ui/FontRoles.h
    src/ui/FontRoles.cpp
    src/ui/utils/DefinitionLoader.h
    src/ui/utils/DefinitionLoader.cpp
    src/ui/views/BlockDetailsView.h
    src/ui/views/BlockDetailsView.cpp
    src/ui/views/FileListView.h
    src/ui/views/FileListView.cpp
    src/ui/views/EmulatorView.h
    src/ui/views/EmulatorView.cpp
    src/ui/views/DebuggerView.h
    src/ui/views/DebuggerView.cpp
    src/ui/views/DebuggerCPUView.h
    src/ui/views/DebuggerCPUView.cpp
    src/ui/views/DebuggerCustomView.h
    src/ui/views/DebuggerCustomView.cpp
    src/ui/views/DebuggerDisassemblyView.h
    src/ui/views/DebuggerDisassemblyView.cpp
    src/ui/views/DebuggerCopperView.h
    src/ui/views/DebuggerCopperView.cpp
    src/ui/views/DebuggerMemoryView.h
    src/ui/views/DebuggerMemoryView.cpp
    src/ui/views/DebuggerDisplayView.h
    src/ui/views/DebuggerDisplayView.cpp
    src/ui/views/DebuggerSpritesView.h
    src/ui/views/DebuggerSpritesView.cpp
    src/ui/views/DebuggerBitplanesView.h
    src/ui/views/DebuggerBitplanesView.cpp
    src/ui/views/DebuggerBartmanView.h
    src/ui/views/DebuggerBartmanView.cpp
    src/ui/views/DebuggerCIAView.h
    src/ui/views/DebuggerCIAView.cpp
    src/ui/views/DebuggerAudioView.h
    src/ui/views/DebuggerAudioView.cpp
    src/ui/views/AudioChannelsView.h
    src/ui/views/AudioChannelsView.cpp
    src/ui/views/DebuggerCallStackView.h
    src/ui/views/DebuggerCallStackView.cpp
    src/ui/views/DebuggerSymbolsView.h
    src/ui/views/DebuggerSymbolsView.cpp
    src/ui/views/DebuggerCheckpointsView.h
    src/ui/views/DebuggerCheckpointsView.cpp
    src/ui/views/DebuggerTrainerView.h
    src/ui/views/DebuggerTrainerView.cpp
    src/ui/views/SpritesView.h
    src/ui/views/SpritesView.cpp
    src/ui/views/BlitterVisOverlay.h
    src/ui/views/BlitterVisOverlay.cpp
    src/ui/views/CopperRasterOverlay.h
    src/ui/views/CopperRasterOverlay.cpp
    src/ui/views/BitplanesView.h
    src/ui/views/BitplanesView.cpp
    src/ui/views/BitplaneDisplayView.h
    src/ui/views/BitplaneDisplayView.cpp
    src/ui/views/MemoryMapView.h
    src/ui/views/MemoryMapView.cpp
    src/core/RegLogSnapshot.h
    src/ui/views/RegisterOpsView.h
    src/ui/views/RegisterOpsView.cpp
    src/ui/views/SaveStatesView.cpp
    src/ui/views/AmigaKeyboardView.cpp
    src/ui/views/PreferencesInputTab.cpp
    src/core/BitplaneLayout.h
    src/core/AmigaScreenMap.h
    src/core/BlitScreenMapper.h
    src/core/BlitMemoryMapper.h
    src/ui/views/BlitterView.h
    src/ui/views/BlitterView.cpp
    src/ui/views/DiskIoView.h
    src/ui/views/DiskIoView.cpp
    src/ui/views/ExocetMemoryView.cpp
    src/ui/views/ExocetMemoryView.h
    src/ui/views/ExocetControlView.cpp
    src/ui/views/ExocetControlView.h
    src/ui/views/ExocetSong.cpp
    src/ui/views/ExocetSong.h
    src/ui/views/ExocetTimeline.cpp
    src/ui/views/ExocetTimeline.h
    src/ui/ExocetVideoComposer.cpp
    src/ui/ExocetVideoComposer.h
    src/ui/ExocetVideoLayers.h
    src/ui/DisplayGeometryOverlay.cpp
    src/ui/DisplayGeometryOverlay.h
    src/ui/views/ExocetDiskMapView.cpp
    src/ui/views/ExocetDiskMapView.h
    src/ui/views/ExocetMusicView.cpp
    src/ui/views/ExocetMusicView.h
    src/ui/views/ExocetUi.h
    src/ui/views/ExocetView.cpp
    src/ui/views/BlitterMintermView.h
    src/ui/views/BlitterMintermView.cpp
    src/ui/views/ChipChecksView.cpp
    src/ui/views/WaveformView.cpp
    src/ui/views/FaultInjectionView.cpp
    src/ui/views/CdTraceView.cpp
    src/ui/views/DmaStatsView.cpp
    src/ui/views/CpuWaitsView.cpp
    src/ui/views/RipScanView.cpp
    src/ui/views/RipScanView.h
    src/ui/views/DebuggerFrameScrubberView.h
    src/ui/views/DebuggerFrameScrubberView.cpp
    src/ui/views/ARConsoleTerminal.h
    src/ui/views/ARConsoleTerminal.cpp
    src/ui/views/ARConsoleView.h
    src/ui/views/ARConsoleView.cpp
    src/ui/views/BreakpointsView.h
    src/ui/views/BreakpointsView.cpp
    src/ui/views/MemoryAnnotationsView.h
    src/ui/views/MemoryAnnotationsView.cpp
    src/ui/views/BlockEditorView.h
    src/ui/views/BlockEditorView.cpp
    src/ui/views/BlockEditorBase.h
    src/ui/views/BlockEditorBase.cpp
    src/ui/views/BlockGridViewBase.h
    src/ui/views/BlockGridViewBase.cpp
    src/ui/views/BlockMapView.h
    src/ui/views/BlockMapView.cpp
    src/ui/views/NDOSView.h
    src/ui/views/NDOSView.cpp
    src/ui/views/BitmapView.h
    src/ui/views/BitmapView.cpp
    src/ui/views/ChangeMapView.h
    src/ui/views/ChangeMapView.cpp
    src/ui/views/FileViewer.h
    src/ui/views/FileViewer.cpp
    src/ui/views/DmsView.h
    src/ui/views/DmsView.cpp
    src/ui/views/TrackView.h
    src/ui/views/TrackView.cpp
    src/ui/views/ImageViewer.h
    src/ui/views/ImageViewer.cpp
    src/ui/views/AudioPlayer.h
    src/ui/views/AudioPlayer.cpp
    src/ui/views/HunkViewer.h
    src/ui/views/HunkViewer.cpp
    src/ui/views/ValidationView.h
    src/ui/views/ValidationView.cpp
    src/ui/views/BootBlockView.h
    src/ui/views/BootBlockView.cpp
    src/ui/views/AboutView.h
    src/ui/views/AboutView.cpp
    src/ui/views/UpdateView.h
    src/ui/views/UpdateView.cpp
    src/ui/views/PreferencesView.h
    src/ui/views/PreferencesView.cpp
    src/ui/views/SystemFilesFinder.h
    src/ui/views/SystemFilesFinder.cpp
    src/ui/views/OnboardingView.h
    src/ui/views/OnboardingView.cpp
    src/ui/views/IdentifyView.h
    src/ui/views/IdentifyView.cpp
    src/ui/views/IdentifyResultPanel.h
    src/ui/views/IdentifyResultPanel.cpp
    src/ui/views/TosecBrowserView.h
    src/ui/views/TosecBrowserView.cpp
    src/ui/views/FloppyDiskView.h
    src/ui/views/FloppyDiskView.cpp
    src/ui/views/FloppyDrivesView.cpp
    src/ui/views/LogView.h
    src/ui/views/LogView.cpp
    src/ui/views/PanelView.h
    src/ui/views/PanelView.cpp
    src/ui/TextureManager.h
    src/ui/TextureManager.cpp
    src/ui/WorkspaceTransitionManager.h
    src/ui/WorkspaceTransitionManager.cpp
    src/ui/EmulatorFilter.h
    src/ui/EmulatorFilter.cpp
    src/ui/UiIntrospect.h
    src/ui/UiIntrospect.cpp
    src/ui/UiInputInjector.h
    src/ui/UiInputInjector.cpp
    src/ui/BlitOverlayController.h
    src/ui/BlitOverlayController.cpp
    src/ui/CopperRasterController.h
    src/ui/CopperRasterController.cpp
    src/ui/UnsavedChangesDialog.h
    src/ui/UnsavedChangesDialog.cpp
    src/ui/ViewerLauncher.h
    src/ui/ViewerLauncher.cpp
    src/ui/WorkspaceLayout.h
    src/ui/WorkspaceLayout.cpp
    src/ui/WorkspacePicture.h
    src/ui/WorkspacePicture.cpp
    src/ui/OrphanDockIds.h
    src/ui/OrphanDockIds.cpp
    src/ui/TableLayout.h
    src/ui/TableLayout.cpp
    src/vendor/imgui_hex/imgui_hex.cpp
    src/vendor/imgui_text_edit/TextEditor.cpp
    src/ui/views/AdvancedFindView.cpp
    external/imgui_md/imgui_md.cpp
    src/ui/views/McpActivityView.h
    src/ui/views/McpActivityView.cpp
)

if(ADM_BUILD_GUI)
    # Application + the whole ui layer as a static library: APP_SOURCES used to live only inside
    # the executable, which left ~7,800 lines of the most central logic (Application.cpp alone)
    # with no linkable test surface. unit_tests may now link adm_app when a test needs it.
    add_library(adm_app STATIC
        ${APP_SOURCES}
    )

    target_include_directories(adm_app PUBLIC
        src/vendor/imgui_hex
        src/vendor/imgui_text_edit
        external/imgui_md
    )

    target_link_libraries(adm_app PUBLIC
        imgui::imgui
        glfw
        glad::glad
        adm_core
        nfd::nfd
        nlohmann_json::nlohmann_json
        libzip::zip
        stb_image
        nanosvg
        md4c::md4c
        httplib::httplib
    )

    set(EXE_SOURCES src/main.cpp)
    if(WIN32)
        list(APPEND EXE_SOURCES src/peekaboo.rc)
        # windres leaves Ninja no depfile, so the #include of the generated header is not tracked:
        # a version bump left the exe's version resource (and the package's zip name) on the old one.
        set_source_files_properties(src/peekaboo.rc PROPERTIES
            OBJECT_DEPENDS ${CMAKE_BINARY_DIR}/generated_version/PeekabooVersion.h)
    endif()

    add_executable(peekaboo
        ${EXE_SOURCES}
    )

    target_link_libraries(peekaboo PRIVATE adm_app)

    if(APPLE)
        target_link_libraries(peekaboo PRIVATE "-framework Cocoa")
    endif()
endif()

# Strict warning flags for better code quality — one INTERFACE target linked by every
# first-party target (the test executables used to compile with default warnings, including
# the two server sources they rebuild from APP_SOURCES).
add_library(adm_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(adm_warnings INTERFACE -Wall -Wextra -Wpedantic)
endif()
if(MSVC)
    target_compile_options(adm_warnings INTERFACE /W4)
endif()
target_link_libraries(adm_core PRIVATE adm_warnings)
if(ADM_BUILD_GUI)
    target_link_libraries(adm_app PRIVATE adm_warnings)
    target_link_libraries(peekaboo PRIVATE adm_warnings)
endif()

if(ADM_BUILD_GUI)
    # Copy assets to build directory
    add_custom_command(TARGET peekaboo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/assets
            $<TARGET_FILE_DIR:peekaboo>/assets
        COMMENT "Copying assets to build directory"
    )

    # Copy datatypes to build directory
    add_custom_command(TARGET peekaboo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/datatypes
            $<TARGET_FILE_DIR:peekaboo>/datatypes
        COMMENT "Copying datatypes to build directory"
    )

    # Copy images to build directory
    add_custom_command(TARGET peekaboo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/images
            $<TARGET_FILE_DIR:peekaboo>/images
        COMMENT "Copying images to build directory"
    )

    # Copy emulation files (ROMs) to build directory
    add_custom_command(TARGET peekaboo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/emulation
            $<TARGET_FILE_DIR:peekaboo>/emulation
        COMMENT "Copying emulation files to build directory"
    )
endif()

# --- The emulator core: Peekaboo's WinUAE fork ---
# One fork commit, named here only.
# The core is built in its own CMake tree (ExternalProject): Release whatever the host's build
# type, with the host's compilers and vcpkg's installed tree, and nothing of its CMake (CPack, its
# options, its writes to the build dir) in the host's.
set(PEEKABOO_WINUAE_PIN 47df404c6119c525c7a96978a2f889e6d0a250f3)
if(DEFINED ENV{PEEKABOO_WINUAE_GIT_REPOSITORY})
    set(_winuae_url_default "$ENV{PEEKABOO_WINUAE_GIT_REPOSITORY}")
else()
    set(_winuae_url_default "https://github.com/AdamKeher/peekaboo-winuae.git")
endif()
set(PEEKABOO_WINUAE_GIT_REPOSITORY "${_winuae_url_default}" CACHE STRING
    "Where the WinUAE fork is cloned from: a URL, or a local clone's path")
set(PEEKABOO_CORE_BUILD_TYPE "Release" CACHE STRING
    "The core's own build type, whatever the host's (the speed references are Release, -O3)")
set(PEEKABOO_WINUAE_LZMA_SDK_DIR "" CACHE PATH
    "A folder holding the 7-Zip/LZMA SDK 16.04 the core needs; empty: the core's configure fetches it")

# The development clone external/winuae (gitignored) is used whenever it is there. A cache entry
# FETCHCONTENT_SOURCE_DIR_WINUAE overrides it: another path, or "" to fetch the pin.
if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_WINUAE
   AND EXISTS "${CMAKE_SOURCE_DIR}/external/winuae/peekaboo/CMakeLists.txt")
    set(FETCHCONTENT_SOURCE_DIR_WINUAE "${CMAKE_SOURCE_DIR}/external/winuae")
endif()

FetchContent_Declare(winuae
    GIT_REPOSITORY "${PEEKABOO_WINUAE_GIT_REPOSITORY}"
    GIT_TAG        ${PEEKABOO_WINUAE_PIN}   # a SHA, so no GIT_SHALLOW
    GIT_SUBMODULES ""
    GIT_PROGRESS   ON                       # about 110 MB the first time
    # Populate only (there is no CMakeLists.txt there): the core is configured on its own below.
    SOURCE_SUBDIR  _populate_only
)
# FETCHCONTENT_UPDATES_DISCONNECTED (above) makes every update disconnected, and a disconnected
# update can't reach a commit the existing _deps/winuae-src hasn't fetched: a new pin would fail
# configure in an existing build dir.
set(FETCHCONTENT_UPDATES_DISCONNECTED OFF)
FetchContent_MakeAvailable(winuae)
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)

if(FETCHCONTENT_SOURCE_DIR_WINUAE)
    find_package(Git QUIET)
    set(_winuae_head "")
    if(GIT_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${winuae_SOURCE_DIR}" rev-parse HEAD
                        OUTPUT_VARIABLE _winuae_head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    if(NOT _winuae_head STREQUAL PEEKABOO_WINUAE_PIN)
        message(WARNING "The core is built from ${winuae_SOURCE_DIR} at '${_winuae_head}', not "
                        "the pin ${PEEKABOO_WINUAE_PIN} (CMakeLists.txt). Commit and push the "
                        "fork, then move the pin.")
    endif()
endif()

# The core is built against the host's API header; the fork keeps a copy for building on its own
# (its CI). They must agree (line endings aside: either checkout may be CRLF).
file(READ "${CMAKE_SOURCE_DIR}/src/core/coreapi/peekaboo_core.h" _api_host)
file(READ "${winuae_SOURCE_DIR}/peekaboo/include/peekaboo_core.h" _api_fork)
string(REPLACE "\r\n" "\n" _api_host "${_api_host}")
string(REPLACE "\r\n" "\n" _api_fork "${_api_fork}")
if(NOT _api_host STREQUAL _api_fork)
    message(WARNING "src/core/coreapi/peekaboo_core.h and the fork's peekaboo/include copy differ")
endif()

include(ExternalProject)
set(PEEKABOO_CORE_FILE "peekaboo_core${CMAKE_SHARED_LIBRARY_SUFFIX}") # the fork sets PREFIX ""
set(PEEKABOO_CORE_BINARY_DIR "${CMAKE_BINARY_DIR}/peekaboo_core")
set(PEEKABOO_CORE_BUILT "${PEEKABOO_CORE_BINARY_DIR}/${PEEKABOO_CORE_FILE}")
set(PEEKABOO_CORE_OUTPUT "${CMAKE_BINARY_DIR}/emulation/${PEEKABOO_CORE_FILE}")
set(PEEKABOO_PKC_RUN "${PEEKABOO_CORE_BINARY_DIR}/pkc_run${CMAKE_EXECUTABLE_SUFFIX}")
set(_core_cache_args
    -DCMAKE_BUILD_TYPE:STRING=${PEEKABOO_CORE_BUILD_TYPE}
    -DCMAKE_C_COMPILER:FILEPATH=${CMAKE_C_COMPILER}
    -DCMAKE_CXX_COMPILER:FILEPATH=${CMAKE_CXX_COMPILER}
    -DCMAKE_MAKE_PROGRAM:FILEPATH=${CMAKE_MAKE_PROGRAM}
    # vcpkg's tree from the host's manifest (zlib, libpng, libflac, pkgconf), read only.
    -DCMAKE_TOOLCHAIN_FILE:FILEPATH=${CMAKE_TOOLCHAIN_FILE}
    -DVCPKG_MANIFEST_MODE:BOOL=OFF
    -DVCPKG_INSTALLED_DIR:PATH=${VCPKG_INSTALLED_DIR}
    -DVCPKG_TARGET_TRIPLET:STRING=${VCPKG_TARGET_TRIPLET}
    -DVCPKG_HOST_TRIPLET:STRING=${VCPKG_HOST_TRIPLET}
    -DPKG_CONFIG_EXECUTABLE:FILEPATH=${PKG_CONFIG_EXECUTABLE}
    -DPEEKABOO_CORE_API_DIR:PATH=${CMAKE_SOURCE_DIR}/src/core/coreapi
    -DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=ON
)
if(PEEKABOO_WINUAE_LZMA_SDK_DIR)
    list(APPEND _core_cache_args -DWINUAE_LZMA_SDK_DIR:PATH=${PEEKABOO_WINUAE_LZMA_SDK_DIR})
endif()
if(APPLE)
    list(APPEND _core_cache_args
        -DCMAKE_OSX_DEPLOYMENT_TARGET:STRING=${CMAKE_OSX_DEPLOYMENT_TARGET}
        -DCMAKE_OSX_ARCHITECTURES:STRING=${CMAKE_OSX_ARCHITECTURES})
endif()
ExternalProject_Add(peekaboo_core_build
    SOURCE_DIR       "${winuae_SOURCE_DIR}"
    SOURCE_SUBDIR    peekaboo
    BINARY_DIR       "${PEEKABOO_CORE_BINARY_DIR}"
    DOWNLOAD_COMMAND ""                    # FetchContent populated it at configure
    UPDATE_COMMAND   ""
    CMAKE_CACHE_ARGS ${_core_cache_args}
    CONFIGURE_HANDLED_BY_BUILD ON          # the inner ninja re-runs its own cmake when needed
    BUILD_COMMAND    "${CMAKE_COMMAND}" --build <BINARY_DIR> --target peekaboo_core pkc_run
    BUILD_ALWAYS     ON                    # the inner ninja decides what changed in the fork
    BUILD_BYPRODUCTS "${PEEKABOO_CORE_BUILT}" "${PEEKABOO_PKC_RUN}"
    INSTALL_COMMAND  ""
    USES_TERMINAL_BUILD ON
)
# Deployed where --core and the native tests look: <build>/emulation.
add_custom_command(
    OUTPUT  "${PEEKABOO_CORE_OUTPUT}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/emulation"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PEEKABOO_CORE_BUILT}" "${PEEKABOO_CORE_OUTPUT}"
    DEPENDS peekaboo_core_build "${PEEKABOO_CORE_BUILT}"
    COMMENT "Deploying the WinUAE core (emulation/${PEEKABOO_CORE_FILE})"
    VERBATIM)
add_custom_target(deploy_peekaboo_core ALL DEPENDS "${PEEKABOO_CORE_OUTPUT}")

if(ADM_BUILD_GUI)
    add_dependencies(peekaboo deploy_peekaboo_core)
endif()

# --- Headless executable ---
# The emulator and the MCP tool server with no window: nothing but adm_core, so it builds with
# ADM_BUILD_GUI off, on a machine with no display. See src/headless/main.cpp.
add_executable(peekaboo-headless
    src/headless/main.cpp
    src/headless/HeadlessConsole.cpp
    src/headless/HeadlessConsole.h
    src/headless/HeadlessHost.cpp
    src/headless/HeadlessHost.h
)
target_link_libraries(peekaboo-headless PRIVATE adm_core adm_warnings)
add_dependencies(peekaboo-headless deploy_peekaboo_core)
# It runs from its own directory, as peekaboo does, and reads assets/ (register and library
# tables) and emulation/ (the core and the Kickstart ROMs) there. peekaboo's POST_BUILD steps
# above put both in the same directory when the GUI is built; without it they are copied here.
if(NOT ADM_BUILD_GUI)
    add_custom_command(TARGET peekaboo-headless POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/assets
            $<TARGET_FILE_DIR:peekaboo-headless>/assets
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/emulation
            $<TARGET_FILE_DIR:peekaboo-headless>/emulation
        COMMENT "Copying assets and emulation files to build directory"
    )
endif()
add_custom_command(TARGET peekaboo-headless POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/whdload
        $<TARGET_FILE_DIR:peekaboo-headless>/whdload
    COMMENT "Copying the WHDLoad payload beside peekaboo-headless"
)

if(ADM_BUILD_GUI)
    # Copy TOSEC data to build directory.
    # Named files rather than the whole folder: tosec/ also holds the build-time inputs
    # (the source DATs, the Turran FTP index, the pre-2026 backup under archive/), which
    # together run to several hundred MB and are not needed at runtime.
    set(TOSEC_RUNTIME_FILES
        tosec.json
        categories.json
        hacked.json
        modified.json
    )
    # Driven by a custom target rather than POST_BUILD so that regenerating tosec.json
    # (scripts in tosec/) redeploys it on the next build. A POST_BUILD step only runs
    # when the target relinks, which a data-only change does not trigger — the stale
    # database would be picked up silently.
    set(_tosec_deployed "")
    foreach(_tosec_file IN LISTS TOSEC_RUNTIME_FILES)
        if(EXISTS ${CMAKE_SOURCE_DIR}/tosec/${_tosec_file})
            set(_tosec_dst $<TARGET_FILE_DIR:peekaboo>/tosec/${_tosec_file})
            add_custom_command(
                OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/tosec_stamp/${_tosec_file}.stamp
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${CMAKE_SOURCE_DIR}/tosec/${_tosec_file} ${_tosec_dst}
                COMMAND ${CMAKE_COMMAND} -E touch
                    ${CMAKE_CURRENT_BINARY_DIR}/tosec_stamp/${_tosec_file}.stamp
                DEPENDS ${CMAKE_SOURCE_DIR}/tosec/${_tosec_file}
                COMMENT "Copying tosec/${_tosec_file} to build directory"
                VERBATIM
            )
            list(APPEND _tosec_deployed ${CMAKE_CURRENT_BINARY_DIR}/tosec_stamp/${_tosec_file}.stamp)
        endif()
    endforeach()
    add_custom_target(deploy_tosec_data DEPENDS ${_tosec_deployed})
    add_dependencies(peekaboo deploy_tosec_data)

    # Copy boot block library + brainfile to build directory (the brainfile.json
    # database lives alongside the .bin library and is resolved from this folder).
    add_custom_command(TARGET peekaboo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/bootblocks
            $<TARGET_FILE_DIR:peekaboo>/bootblocks
        COMMENT "Copying boot blocks to build directory"
    )

    # The WHDLoad payload the host installs for a WHDLoad launch on a native core (whdload/NOTICE.md).
    add_custom_command(TARGET peekaboo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/whdload
            $<TARGET_FILE_DIR:peekaboo>/whdload
        COMMENT "Copying the WHDLoad payload to build directory"
    )

    # On MinGW, copy runtime DLLs next to the executable so it can run outside of
    # the MSYS2 shell (e.g. from an IDE run button). Git for Windows ships its own
    # incompatible copies of these DLLs which would otherwise be found first.
    if(MINGW)
        get_filename_component(_MINGW_BIN_DIR ${CMAKE_CXX_COMPILER} DIRECTORY)
        foreach(_dll libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll)
            add_custom_command(TARGET peekaboo POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_MINGW_BIN_DIR}/${_dll}"
                    $<TARGET_FILE_DIR:peekaboo>
                COMMENT "Copying ${_dll}"
            )
        endforeach()
    endif()
endif()

# --- Testing ---
enable_testing()

# unit_tests link Dear ImGui, so they are built with the GUI only. The emulator harnesses below
# link nothing but adm_core and are built either way.
if(ADM_BUILD_GUI)
find_package(GTest CONFIG REQUIRED)

add_executable(unit_tests 
    tests/main_test.cpp 
    tests/AdfWrapperTest.cpp
    tests/UpdateCheckerTest.cpp
    tests/RipToolsTest.cpp
    tests/AdfPartitionTest.cpp
    tests/DefinitionManagerTest.cpp
    tests/BrokenChainTest.cpp
    tests/ZipSupportTest.cpp
    tests/DmsParserTest.cpp
    tests/AmigaMfmDecoderTest.cpp
    tests/DiskProfilerTest.cpp
    tests/RegWriteProfilerTest.cpp
    tests/LinePaletteTest.cpp
    tests/ArMemoryAccessTest.cpp
    tests/ExtAdfConverterTest.cpp
    tests/FloppyFormatsTest.cpp
    tests/ScpConverterTest.cpp
    tests/LibdiskClassifierTest.cpp
    tests/SafeReaderTest.cpp
    tests/DiskCompareTest.cpp
    tests/SecureRandomTest.cpp
    tests/DiskIdentifierTest.cpp
    tests/DisassemblerTest.cpp
    tests/AsmHighlighterTest.cpp
    tests/CSourceHighlighterTest.cpp
    tests/EditorLauncherTest.cpp
    tests/SourceFileCacheTest.cpp
    tests/ArCommandInterpreterTest.cpp
    tests/LibraryCallAnnotatorTest.cpp
    tests/BlitScreenMapperTest.cpp
    tests/BlitDestImageTest.cpp
    tests/BartmanDrawTest.cpp
    tests/BlitSourcesTest.cpp
    tests/BlitterVisOverlayTest.cpp
    tests/MemoryLocksTest.cpp
    tests/TrainerFileTest.cpp
    tests/BitplaneDecoderTest.cpp
    tests/PaletteUsageTest.cpp
    tests/PathUtf8Test.cpp
    tests/AudioRecorderTest.cpp
    tests/AudioCushionTest.cpp
    tests/PaulaSnapshotTest.cpp
    tests/BlitMemoryMapperTest.cpp
    tests/BlitProfilerTest.cpp
    tests/M68kCyclesTest.cpp
    tests/McpToolHandlerTest.cpp
    tests/BreakpointCommandTest.cpp
    tests/WatchConditionTest.cpp
    tests/KprintfBreakpointsTest.cpp
    tests/DebugSymbolsTest.cpp
    tests/ProgramSymbolsTest.cpp
    tests/ElfHunkMapTest.cpp
    tests/LineCoverageTest.cpp
    tests/TimeTravelTest.cpp
    tests/McpAgentToolsTest.cpp
    tests/GdbPacketHandlerTest.cpp
    tests/GdbServerTest.cpp
    tests/DapRequestHandlerTest.cpp
    tests/DapServerTest.cpp
    tests/SegListResolverTest.cpp
    tests/FunctionProfilerTest.cpp
    tests/DebugLinesTest.cpp
    tests/CallStackProfilerTest.cpp
    tests/DebugInlineTest.cpp
    tests/DebugVariablesTest.cpp
    tests/SourceStepperTest.cpp
    tests/CodeLocationTest.cpp
    tests/GuestDebugTest.cpp
    tests/CheckpointProfileTest.cpp
    tests/FrameTimingTest.cpp
    tests/MemoryHeatmapTest.cpp
    tests/ChipChecksTest.cpp
    tests/SmcReportTest.cpp
    tests/CpuWaitsTest.cpp
    tests/DebugFrameTest.cpp
    tests/StackUnwinderTest.cpp
    tests/LoggerTest.cpp
    tests/PeekabooHttpServerTest.cpp
    tests/McpServerCorsTest.cpp
    tests/McpServerClientTest.cpp
    tests/HostExecutableLauncherTest.cpp
    tests/ProgramImageTest.cpp
    tests/DmaSlotCountTest.cpp
    tests/WaveformCaptureTest.cpp
    tests/RegisterReplayTest.cpp
    tests/IndexFrameTest.cpp
    tests/DisplayPlanesTest.cpp
    tests/HardfileInspectorTest.cpp
    tests/FileDialogsTest.cpp
    tests/WhdloadLaunchTest.cpp
    tests/WhdloadInstallTest.cpp
    tests/CdMediaTest.cpp
    tests/CoreWordsTest.cpp
    tests/CoreDebuggerBasicsTest.cpp
    tests/Cd32FmvTest.cpp
    tests/MachineConfigTest.cpp
    tests/CpuExtStateTest.cpp
    tests/HostPortsTest.cpp
    tests/HostPortsLiveTest.cpp
    tests/HostMountActivityLiveTest.cpp
    tests/PictureAspectLiveTest.cpp
    tests/BridgeDriveAttachTest.cpp
    tests/DiskTrackReadLiveTest.cpp
    tests/AssembleLiveTest.cpp
    tests/FaultTablesLiveTest.cpp
    tests/RegisterWriteLiveTest.cpp
    tests/ReverseCoreApiLiveTest.cpp
    tests/ServicesLiveTest.cpp
    tests/CoreLoaderTest.cpp
    tests/FakeMidiInput.cpp
    tests/NativeCoreTest.cpp
    tests/NativeReverseTest.cpp
    tests/AmigaModelConfigurationTest.cpp
    tests/ExceptionBreakTest.cpp
    tests/ReverseExecution020Test.cpp
    tests/FaultInjectionTest.cpp
    tests/CdTraceTest.cpp
    tests/CpuConformanceTest.cpp
    tests/IlbmCodecTest.cpp
    tests/CeBlitterPollTest.cpp
    tests/BlitVisParityTest.cpp
    tests/FdiBootTest.cpp
    tests/BreakpointLifecycleTest.cpp
    tests/MachineRunControlTest.cpp
    tests/MachineTest.cpp
    tests/MachineCoordinatorsTest.cpp
    tests/RamDigestDeterminismTest.cpp
    tests/SymbolAttachTest.cpp
    tests/EndFrameTest.cpp
    tests/InputConfigTest.cpp
    tests/InputRoutingTest.cpp
    tests/PortDeviceInputTest.cpp
    tests/CoreApiKeyCodesTest.cpp
    tests/PortDeviceRegistersTest.cpp
    tests/ClipboardSharingTest.cpp
    tests/PcmciaHotInsertTest.cpp
    tests/RtgHardwareBoardTest.cpp
    tests/FreezerCartridgeTest.cpp
    tests/KeyInjectionTest.cpp
    tests/KickstartRomsTest.cpp
    tests/SystemFilesTest.cpp
    tests/KickstartExtRomTest.cpp
    tests/RtgBoardTest.cpp
    tests/DisplayGeometryTest.cpp
    tests/AviRecorderTest.cpp
    tests/ZmbvEncoderTest.cpp
    tests/FfmpegRecorderTest.cpp
    tests/AviCaptureTest.cpp
    tests/CopyFileToGuestTest.cpp
    tests/HostDirectoryDocumentTest.cpp
    tests/SessionSerializerTest.cpp
    tests/ValidationFrameworkTest.cpp
    tests/ExecIntrospectTest.cpp
    tests/DocumentPackersTest.cpp
    tests/DosBreakpointsTest.cpp
    tests/GuruDecodeTest.cpp
    tests/PictureCompareTest.cpp
    tests/PerfGateTest.cpp
    tests/ProfileExportTest.cpp
    tests/HunkDebugInfoTest.cpp
    tests/DiskSwapperTest.cpp
    tests/McpReToolsTest.cpp
    tests/McpUiToolsTest.cpp
    tests/MemorySnapshotStoreTest.cpp
    tests/AddressDescriberTest.cpp
    tests/LibraryCallTracerTest.cpp
    tests/ResidentScannerTest.cpp
    tests/CpuTraceHistoryTest.cpp
    tests/FrameHistoryTest.cpp
    tests/ScenarioFileTest.cpp
    tests/FrameDigestTest.cpp
    tests/FrameThumbnailsTest.cpp
    tests/M68kEffectiveAddressTest.cpp
    tests/UaeSavestateTest.cpp
    tests/DiskFileIndexTest.cpp
    tests/DiskSearcherTest.cpp
    tests/EmulatorStateStoreTest.cpp
    tests/UssStateTest.cpp
    tests/FrameProfileTest.cpp
    tests/SizeProfileTest.cpp
    tests/BatchMediaTest.cpp
    tests/RetroKeyNamesTest.cpp
    tests/EmulatorWarmResetTest.cpp
    tests/CopperRasterTest.cpp
    tests/FloppySoundTest.cpp
    tests/FontPrefsTest.cpp
    tests/TableLayoutTest.cpp
    tests/ScreenProfileTest.cpp
    tests/EmulatorOptionsTest.cpp
    tests/CrassProfileTest.cpp
    tests/CrassMemMapTest.cpp
    tests/ExocetBlockTest.cpp
    tests/ExocetActivityTest.cpp
    tests/ExocetEvalTest.cpp
    tests/ExocetKitTest.cpp
    tests/ExocetPackTest.cpp
    tests/ExocetDiskMapTest.cpp
    tests/ExocetQueryTest.cpp
    tests/ExocetViewKeysTest.cpp
    tests/JsonReadTest.cpp
    tests/WorkspaceWindowStatesTest.cpp
    tests/WorkspacePictureTest.cpp
    tests/SubprocessTest.cpp
    tests/OrphanDockIdsTest.cpp
    # Under test, not a whole-ui dependency: TableLayout's ini text handling is pure string
    # work, so the one source is compiled in directly rather than linking all of adm_app.
    # OrphanDockIds and WorkspacePicture the same (they need only ImGui, which the tests link).
    src/ui/TableLayout.cpp
    src/ui/OrphanDockIds.cpp
    src/ui/WorkspacePicture.cpp
)

# The native tests (tests/Native*.cpp and the fork's cases elsewhere) take the core
# PEEKABOO_TEST_WINUAE_CORE names; unset, main_test.cpp points it at the one built here.
add_dependencies(unit_tests deploy_peekaboo_core)
target_compile_definitions(unit_tests PRIVATE
    PEEKABOO_TEST_DEFAULT_WINUAE_CORE="${PEEKABOO_CORE_OUTPUT}")
target_link_libraries(unit_tests PRIVATE
    GTest::gtest
    GTest::gtest_main
    adm_core
    adm_warnings
    libzip::zip
    httplib::httplib
    imgui::imgui
    nfd::nfd # FileDialogsTest: core/FileDialogs.h calls NFD inline
)

include(GoogleTest)
# Use PRE_TEST discovery on MinGW to avoid DLL resolution issues at build time
# (Git for Windows can shadow MinGW runtime DLLs when CMake spawns cmd.exe)
if(MINGW)
    gtest_discover_tests(unit_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(unit_tests)
endif()
endif() # ADM_BUILD_GUI

add_executable(emulator_validation_tests
    tests/emulator_validation/ValidationMain.cpp
)
target_link_libraries(emulator_validation_tests PRIVATE adm_core adm_warnings)
add_dependencies(emulator_validation_tests deploy_peekaboo_core)

# Scenario record/replay and the emulator smoke harness. Headless:
# both digest taps live in the host-side libretro callbacks, so it needs no GL context and
# nothing from the audio device. It still opens one - LoadADF() calls InitAudio() - so the
# harness mutes the machine; see the note in SmokeMain.cpp.
add_executable(peekaboo_smoke
    tests/smoke/SmokeMain.cpp
)
target_link_libraries(peekaboo_smoke PRIVATE adm_core adm_warnings)
add_dependencies(peekaboo_smoke deploy_peekaboo_core)

add_test(NAME emulator_validation_harness_phases_1_5
    COMMAND emulator_validation_tests
        --manifest ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/expected.json
        --profile a500-pal
        --min-phase 1
        --max-phase 5
        --artifacts ${CMAKE_BINARY_DIR}/validation-artifacts/a500-pal
)
set_tests_properties(emulator_validation_harness_phases_1_5 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    LABELS "emulator-smoke;emulator-pal"
)

# Needs the built validation program (peekaboo_validation.exe is a build product, not in the
# repo), so it is registered only where it is there - a fresh checkout has none.
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/peekaboo_validation.exe")
    add_test(NAME emulator_validation_real_phase1
        COMMAND emulator_validation_tests
            --manifest ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/expected.json
            --profile a500-pal
            --min-phase 1
            --max-phase 1
            --repetitions 3
            --artifacts ${CMAKE_BINARY_DIR}/validation-artifacts/real-phase1
            --real
            --core ${PEEKABOO_CORE_OUTPUT}
            --system-dir ${CMAKE_SOURCE_DIR}/emulation
            --target ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/peekaboo_validation.exe
            --elf ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/peekaboo_validation.elf
            --frame-budget 900
    )
    set_tests_properties(emulator_validation_real_phase1 PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        LABELS "emulator-real;emulator-pal;emulator-phase1"
        TIMEOUT 120
    )
endif()

add_test(NAME emulator_validation_ntsc
    COMMAND emulator_validation_tests
        --manifest ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/expected.json
        --profile a500-ntsc
        --min-phase 2
        --max-phase 2
        --artifacts ${CMAKE_BINARY_DIR}/validation-artifacts/a500-ntsc
)
set_tests_properties(emulator_validation_ntsc PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    LABELS "emulator-smoke;emulator-ntsc"
)

add_test(NAME emulator_validation_visual
    COMMAND emulator_validation_tests
        --manifest ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/expected.json
        --profile a500-pal
        --min-phase 4
        --max-phase 4
        --artifacts ${CMAKE_BINARY_DIR}/validation-artifacts/visual
)
set_tests_properties(emulator_validation_visual PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    LABELS "emulator-visual"
)

# Scenario smoke test: cold-boot the validation ADF for 900 frames and check every frame's
# video and audio digest, plus nine RAM digests, against the blessed goldens. ~3.3 s.
#
# This one needs the real core, so it carries the emulator-real label CI excludes with
# ctest -LE emulator-real.
#
# A failure here after a core rebuild is the harness working, not the harness broken: it
# means the machine's output changed. Look at the artifacts, decide whether the change was
# intended, and re-bless with
#   peekaboo_smoke bless tests/smoke/fixtures/boot-a500-pal.pkscn --ram-interval 100 #       --keyframe-interval 300 --adf tests/amiga_validation/fixtures/peekaboo_validation.adf
add_test(NAME emulator_scenario_boot_a500_pal
    COMMAND peekaboo_smoke verify
        ${CMAKE_SOURCE_DIR}/tests/smoke/fixtures/boot-a500-pal.pkscn
        --core ${PEEKABOO_CORE_OUTPUT}
        --system-dir ${CMAKE_SOURCE_DIR}/emulation
        --adf ${CMAKE_SOURCE_DIR}/tests/amiga_validation/fixtures/peekaboo_validation.adf
        --ram-interval 100
        --artifacts ${CMAKE_BINARY_DIR}/smoke-artifacts
        --quiet
)
set_tests_properties(emulator_scenario_boot_a500_pal PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    LABELS "emulator-real;emulator-scenario;emulator-pal"
    TIMEOUT 120
)

# A demo instead of a boot: Enchanted Glitch - Cosmic Orbs, 5000 frames. Covers far more
# of the machine than the boot does - 3959 distinct video digests and 4631 distinct audio
# digests out of 5000 frames, against the boot's 18 and 110 - because every frame of a
# demo is different and the music never stops. The demo is not ours to publish, so it is
# not in the repo: the test runs where tests/smoke/fixtures/local/ has it.
set(COSMICORBS_ADF ${CMAKE_SOURCE_DIR}/tests/smoke/fixtures/local/enchantedglitch-cosmicorbs.adf)
if(EXISTS "${COSMICORBS_ADF}")
    add_test(NAME emulator_scenario_cosmicorbs_a500_pal
        COMMAND peekaboo_smoke verify
            ${CMAKE_SOURCE_DIR}/tests/smoke/fixtures/cosmicorbs-a500-pal.pkscn
            --core ${PEEKABOO_CORE_OUTPUT}
            --system-dir ${CMAKE_SOURCE_DIR}/emulation
            --adf ${COSMICORBS_ADF}
            --ram-interval 250
            --artifacts ${CMAKE_BINARY_DIR}/smoke-artifacts
            --quiet
    )
    # emulator-slow as well, because 26 s is worth being able to exclude on its own.
    set_tests_properties(emulator_scenario_cosmicorbs_a500_pal PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        LABELS "emulator-real;emulator-scenario;emulator-slow;emulator-pal"
        TIMEOUT 300
    )
endif()

# The debugger target: tests/debugger_target/ boots a bare-metal program whose every cycle is
# known from its source (dbgtarget.adf, built by build.py with vasm/vlink and checked in), in a
# hidden peekaboo started with its own profile and ports, then checks what the debugger says
# about it over MCP - beam time, DMA slots, breakpoints, watchpoints, the Copper and blitter
# logs, the profiler, frame history, save states - against that source. ~15 s. It drives the
# full app (headless lacks most of those tools), so it needs a desktop session and Python 3.
# Known findings fail as XFAIL without failing the test (KNOWN in run_checks.py).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(TARGET peekaboo AND Python3_Interpreter_FOUND
   AND EXISTS "${CMAKE_SOURCE_DIR}/tests/debugger_target/fixtures/dbgtarget.adf")
    add_test(NAME debugger_target
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/debugger_target/run_checks.py
            --exe $<TARGET_FILE:peekaboo>
            --json ${CMAKE_BINARY_DIR}/debugger-target-report.json
    )
    set_tests_properties(debugger_target PROPERTIES
        LABELS "emulator-real;debugger"
        SKIP_RETURN_CODE 3
        TIMEOUT 300
    )
endif()

# The fuzz targets (fuzz/), replayed: every target over its checked-in seeds and the inputs
# fuzzing found, so a fixed crash stays fixed on every platform. libFuzzer itself runs only in
# the `fuzz` preset (PEEKABOO_FUZZ, above); this driver needs no fuzzing engine.
include(${CMAKE_SOURCE_DIR}/fuzz/targets.cmake)
add_executable(fuzz_replay fuzz/replay_main.cpp ${PEEKABOO_FUZZ_TARGET_SOURCES})
target_link_libraries(fuzz_replay PRIVATE adm_core adm_warnings libzip::zip)
foreach(_fuzz_target IN LISTS PEEKABOO_FUZZ_TARGETS)
    set(_fuzz_inputs "${CMAKE_SOURCE_DIR}/fuzz/corpus/${_fuzz_target}")
    foreach(_extra IN LISTS PEEKABOO_FUZZ_EXTRA_${_fuzz_target})
        if(EXISTS "${CMAKE_SOURCE_DIR}/${_extra}")
            list(APPEND _fuzz_inputs "${CMAKE_SOURCE_DIR}/${_extra}")
        endif()
    endforeach()
    add_test(NAME fuzz_replay_${_fuzz_target} COMMAND fuzz_replay ${_fuzz_target} ${_fuzz_inputs})
    set_tests_properties(fuzz_replay_${_fuzz_target} PROPERTIES LABELS "fuzz" TIMEOUT 120)
endforeach()
# Writes the seeds only Peekaboo's own writers can make (fuzz/README.md); built when asked for.
add_executable(fuzz_make_seeds EXCLUDE_FROM_ALL fuzz/tools/fuzz_make_seeds.cpp)
target_link_libraries(fuzz_make_seeds PRIVATE adm_core adm_warnings libzip::zip)

# peekaboo-headless end to end: launched as an agent launches it, then driven over MCP - the
# stdout contract, the token, a real machine stopping on a breakpoint and logging a watchpoint,
# the shutdown tool and exit status 0. Built in every preset, the headless one included; run
# where the core is.
add_executable(headless_mcp_test
    tests/headless/HeadlessMcpTest.cpp
)
target_link_libraries(headless_mcp_test PRIVATE adm_core adm_warnings)
add_dependencies(headless_mcp_test peekaboo-headless)
add_test(NAME headless_mcp_roundtrip
    COMMAND headless_mcp_test $<TARGET_FILE:peekaboo-headless>
)
set_tests_properties(headless_mcp_roundtrip PROPERTIES
    LABELS "emulator-real;headless"
    TIMEOUT 180
)

# The CPU conformance corpus: SingleStepTests' 68000 tests (scripts/fetch_cpu_corpus.ps1 / .sh
# clone them, pinned, into external/680x0) through the core's CPU test mode, each file's passes
# against tests/cpu/baseline.json; a file passing fewer fails it. Without the corpus it exits 3,
# which ctest reports as skipped. It runs the deployed core: the source tree's emulation/ holds
# only the Kickstart ROMs. Record the baseline again after a deliberate change with
#   build/default/peekaboo_cpu_conformance --root . --core build/default/emulation/peekaboo_core.dll --record
add_executable(peekaboo_cpu_conformance
    tests/cpu/CpuConformanceMain.cpp
)
target_link_libraries(peekaboo_cpu_conformance PRIVATE adm_core adm_warnings)
add_dependencies(peekaboo_cpu_conformance deploy_peekaboo_core)
add_test(NAME cpu_conformance
    COMMAND peekaboo_cpu_conformance
        --root ${CMAKE_SOURCE_DIR}
        --core ${PEEKABOO_CORE_OUTPUT}
        --report ${CMAKE_BINARY_DIR}/cpu-conformance-report.json
)
set_tests_properties(cpu_conformance PROPERTIES
    LABELS "conformance;emulator-real"
    SKIP_RETURN_CODE 3
    TIMEOUT 1800
)

# The performance gate: the suite in tests/perf/suite.json through peekaboo-headless --benchmark,
# five runs each, the fastest against tests/perf/baseline.json; a benchmark more than the
# baseline's threshold slower fails it. Timing belongs to the computer that recorded the
# baseline, and anything else running on it slows a run down, so the gate is not in the default
# run (CONFIGURATIONS perf) and never runs beside another test (RUN_SERIAL):
#   ctest --test-dir build/default -C perf -L perf --output-on-failure
# Slower while other programs kept the computer busy is inconclusive (exit 3): ctest reports it
# as skipped, not failed.
# Record the baseline again (after a deliberate change, or on another computer) with
#   build/default/peekaboo_perf_gate --root . --record
add_executable(peekaboo_perf_gate
    tests/perf/PerfGateMain.cpp
)
target_link_libraries(peekaboo_perf_gate PRIVATE adm_core adm_warnings)
add_dependencies(peekaboo_perf_gate peekaboo-headless)
add_test(NAME perf_gate CONFIGURATIONS perf
    COMMAND peekaboo_perf_gate
        --headless $<TARGET_FILE:peekaboo-headless>
        --root ${CMAKE_SOURCE_DIR}
        --report ${CMAKE_BINARY_DIR}/perf-gate-report.json
)
set_tests_properties(perf_gate PROPERTIES
    LABELS "perf;emulator-real"
    RUN_SERIAL TRUE
    SKIP_RETURN_CODE 3
    TIMEOUT 1200
)

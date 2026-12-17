# adflib and xdms: the two fetched C libraries the disk readers sit on. Included by the main
# build and by the fuzz build (fuzz/CMakeLists.txt), so both compile the same versions.
include(FetchContent)

# adflib (managed by FetchContent)
FetchContent_Declare(
  adflib
  GIT_REPOSITORY https://github.com/adflib/ADFlib.git
  GIT_TAG        master
)

set(ADFLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(ADFLIB_ENABLE_ADDRESS_SANITIZER OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(adflib)

# xdms (for .dms support)
FetchContent_Declare(
  xdms
  GIT_REPOSITORY https://gitlab.com/heikkiorsila/xdms.git
  GIT_TAG        master
)
FetchContent_MakeAvailable(xdms)

# xdms doesn't have a CMakeLists.txt so we define the target here manually
# We exclude xdms.c because it contains main()
file(GLOB XDMS_SOURCES "${xdms_SOURCE_DIR}/src/*.c")
list(FILTER XDMS_SOURCES EXCLUDE REGEX "xdms\\.c$")

add_library(xdms_lib STATIC ${XDMS_SOURCES})
target_include_directories(xdms_lib PUBLIC "${xdms_SOURCE_DIR}/src")
# xdms seems to need NO special flags, but let's be safe
target_compile_definitions(xdms_lib PRIVATE -D_CRT_SECURE_NO_WARNINGS)

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#include "../src/core/LaunchOptions.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

// ctest -j runs every test case as its own process, all of them in one working directory. A
// file two cases both use - memory_annotations.json, a temp file of a fixed name - is then
// written by one while the other reads it, and a case fails now and then and passes alone
// (todo.md, 25 Sep 2026). So each process gets a directory of its own for temp files (TMP/TEMP,
// which std::filesystem::temp_directory_path() reads) and for the profile files ProfilePath()
// places, and removes it on the way out. A fixture that wants the old working-directory
// profile sets GetLaunchOptions().profileDir itself.
int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);

#ifdef PEEKABOO_TEST_DEFAULT_WINUAE_CORE
    // The native tests take the core PEEKABOO_TEST_WINUAE_CORE names (set it empty to skip
    // them); unset, the one this build deployed, when it is there.
    if (!std::getenv("PEEKABOO_TEST_WINUAE_CORE") &&
        std::filesystem::is_regular_file(PEEKABOO_TEST_DEFAULT_WINUAE_CORE)) {
#ifdef _WIN32
        _putenv_s("PEEKABOO_TEST_WINUAE_CORE", PEEKABOO_TEST_DEFAULT_WINUAE_CORE);
#else
        setenv("PEEKABOO_TEST_WINUAE_CORE", PEEKABOO_TEST_DEFAULT_WINUAE_CORE, 0);
#endif
    }
#endif

    namespace fs = std::filesystem;
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    std::error_code ec;
    const fs::path systemTemp = fs::temp_directory_path(ec);
    // A core that is still loaded when main() returns writes its NVRAM file on the way out,
    // after the remove_all below, and leaves its process's directory behind. Sweep those up.
    for (const auto& entry : fs::directory_iterator(systemTemp, ec)) {
        if (entry.path().filename().string().rfind("peekaboo-tests-", 0) != 0)
            continue;
        std::error_code age;
        const auto written = fs::last_write_time(entry.path(), age);
        if (!age && fs::file_time_type::clock::now() - written > std::chrono::hours(1))
            fs::remove_all(entry.path(), age);
    }
    const fs::path base = systemTemp / ("peekaboo-tests-" + std::to_string(pid));
    fs::create_directories(base / "tmp", ec);
    fs::create_directories(base / "profile", ec);
    if (!ec) {
        const std::string tmp = (base / "tmp").string();
#ifdef _WIN32
        _putenv_s("TMP", tmp.c_str());
        _putenv_s("TEMP", tmp.c_str());
#else
        setenv("TMPDIR", tmp.c_str(), 1);
#endif
        adm::core::GetLaunchOptions().profileDir = base / "profile";
    }

    const int result = RUN_ALL_TESTS();
    fs::remove_all(base, ec);
    return result;
}

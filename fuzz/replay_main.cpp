// fuzz_replay: runs fuzz targets over files, for builds without libFuzzer.
//
//   fuzz_replay --list
//   fuzz_replay <target> <file-or-directory>...
//
// Directories are walked recursively. Every file is one input. A crash is a crash (the test
// fails); otherwise the driver prints how many inputs ran and exits 0. A named path that does
// not exist is an error, so a renamed corpus directory fails the test instead of passing empty.

#include "FuzzTarget.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace adm::fuzz {

namespace {

std::map<std::string, TargetFn>& Targets()
{
    static std::map<std::string, TargetFn> targets;
    return targets;
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

} // namespace

bool RegisterTarget(const char* name, TargetFn fn)
{
    Targets()[name] = fn;
    return true;
}

} // namespace adm::fuzz

int main(int argc, char** argv)
{
    namespace fs = std::filesystem;
    using adm::fuzz::Targets;

    if (argc == 2 && std::string(argv[1]) == "--list") {
        for (const auto& [name, fn] : Targets())
            std::printf("%s\n", name.c_str());
        return 0;
    }
    if (argc < 3) {
        std::fprintf(stderr, "usage: fuzz_replay --list | <target> <file-or-directory>...\n");
        return 2;
    }

    const auto it = Targets().find(argv[1]);
    if (it == Targets().end()) {
        std::fprintf(stderr, "fuzz_replay: no target '%s' (--list names them)\n", argv[1]);
        return 2;
    }

    std::vector<fs::path> inputs;
    for (int i = 2; i < argc; ++i) {
        const fs::path p = argv[i];
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            for (const auto& e : fs::recursive_directory_iterator(p, ec))
                if (e.is_regular_file())
                    inputs.push_back(e.path());
        } else if (fs::is_regular_file(p, ec)) {
            inputs.push_back(p);
        } else {
            std::fprintf(stderr, "fuzz_replay: '%s' does not exist\n", argv[i]);
            return 2;
        }
    }
    std::sort(inputs.begin(), inputs.end());

    size_t ran = 0;
    std::vector<uint8_t> bytes;
    for (const auto& path : inputs) {
        if (!adm::fuzz::ReadFile(path, bytes)) {
            std::fprintf(stderr, "fuzz_replay: cannot read '%s'\n", path.string().c_str());
            return 2;
        }
        std::fprintf(stderr, "fuzz_replay: %s <- %s (%zu bytes)\n", argv[1],
                     path.filename().string().c_str(), bytes.size());
        it->second(bytes.data(), bytes.size());
        ++ran;
    }
    std::printf("fuzz_replay: %s ran %zu inputs\n", argv[1], ran);
    return 0;
}

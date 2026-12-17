#pragma once

// For the readers that only take a path: the input written to a file of this process's own in
// the temp directory, reused for every input and removed at exit.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace adm::fuzz {

class TempFile
{
public:
    explicit TempFile(const std::string& extension)
    {
#if defined(_WIN32)
        const long pid = _getpid();
#else
        const long pid = static_cast<long>(getpid());
#endif
        m_path = std::filesystem::temp_directory_path() /
                 ("peekaboo_fuzz_" + std::to_string(pid) + extension);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    /// Writes the bytes; returns the path, as a string, for the reader.
    std::string Write(const uint8_t* data, size_t size)
    {
        std::ofstream out(m_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        return m_path.string();
    }

private:
    std::filesystem::path m_path;
};

} // namespace adm::fuzz

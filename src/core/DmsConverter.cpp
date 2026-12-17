#include "DmsConverter.h"
#include "Logger.h"

// xdms headers
extern "C" {
#include "cdata.h"
#include "pfile.h"
}

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define ADM_DMS_GETPID _getpid
#else
#include <unistd.h>
#define ADM_DMS_GETPID getpid
#endif

namespace adm::core {

namespace {

// A temp file of this call's own: a fixed name is shared by every Peekaboo on the machine, so
// two decompressions at once - two instances, or a fuzzer beside the app - would write and
// delete each other's files.
std::filesystem::path UniqueTempPath(const char* stem, const char* extension)
{
    static std::atomic<unsigned> counter{0};
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec)
        base = std::filesystem::current_path(ec);
    return base / (std::string(stem) + std::to_string(ADM_DMS_GETPID()) + "_" +
                   std::to_string(counter.fetch_add(1)) + extension);
}

void RemoveQuietly(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// True for an archive whose header says its tracks are encrypted (general info bit 1). xdms
// refuses those without a password, and that one refusal returns from Process_File without
// freeing its three buffers (~100 KB) or closing the input file - which then cannot be deleted
// on Windows. Peekaboo has no password to give, so such an archive never reaches xdms.
bool IsPasswordProtected(const std::string& dmsPath)
{
    std::ifstream in(dmsPath, std::ios::binary);
    uint8_t header[12] = {};
    if (!in.read(reinterpret_cast<char*>(header), sizeof(header)))
        return false;
    if (header[0] != 'D' || header[1] != 'M' || header[2] != 'S' || header[3] != '!')
        return false;
    const unsigned generalInfo = (unsigned{header[10]} << 8) | header[11];
    return (generalInfo & 2) != 0;
}

} // namespace

bool DmsConverter::ConvertToAdf(const std::string& dmsPath, const std::string& outputAdfPath)
{
    Logger::Info("Converting DMS '{}' to ADF '{}'", dmsPath, outputAdfPath);
    if (IsPasswordProtected(dmsPath)) {
        Logger::Error("DMS '{}' is password-protected; Peekaboo cannot decrypt it", dmsPath);
        return false;
    }

    std::vector<char> inFile(dmsPath.begin(), dmsPath.end());
    inFile.push_back('\0');

    std::vector<char> outFile(outputAdfPath.begin(), outputAdfPath.end());
    outFile.push_back('\0');

    USHORT ret = Process_File(inFile.data(), outFile.data(), CMD_UNPACK, OPT_QUIET, 0, 0);

    if (ret != NO_PROBLEM) {
        Logger::Error("DMS conversion failed with error code: {}", ret);
        return false;
    }

    return true;
}

std::optional<std::vector<uint8_t>> DmsConverter::ConvertToBuffer(const std::string& dmsPath)
{
    Logger::Info("Decompressing DMS '{}' to memory buffer", dmsPath);
    if (IsPasswordProtected(dmsPath)) {
        Logger::Error("DMS '{}' is password-protected; Peekaboo cannot decrypt it", dmsPath);
        return std::nullopt;
    }

    // Decompress via Process_File to a temp file, then read into buffer
    const auto tempPath = UniqueTempPath("adm_dms_out_", ".adf");
    std::string tempStr = tempPath.string();

    std::vector<char> inFile(dmsPath.begin(), dmsPath.end());
    inFile.push_back('\0');

    std::vector<char> outFile(tempStr.begin(), tempStr.end());
    outFile.push_back('\0');

    USHORT ret = Process_File(inFile.data(), outFile.data(), CMD_UNPACK, OPT_QUIET, 0, 0);

    if (ret != NO_PROBLEM) {
        Logger::Error("DMS decompression failed with error code: {}", ret);
        RemoveQuietly(tempPath);
        return std::nullopt;
    }

    // Read temp ADF into buffer
    std::ifstream file(tempPath, std::ios::binary | std::ios::ate);
    if (!file) {
        Logger::Error("Failed to read temp ADF after DMS decompression");
        RemoveQuietly(tempPath);
        return std::nullopt;
    }

    auto size = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    file.read(reinterpret_cast<char*>(buffer.data()), size);
    file.close();

    // Clean up temp file
    RemoveQuietly(tempPath);

    Logger::Info("DMS decompressed to {} byte buffer", buffer.size());
    return buffer;
}

std::optional<std::vector<uint8_t>>
DmsConverter::ConvertToBuffer(const std::vector<uint8_t>& dmsData)
{
    Logger::Info("Decompressing DMS data buffer ({} bytes) to memory buffer", dmsData.size());

    // Write DMS data to a temp file
    const auto tempInPath = UniqueTempPath("adm_dms_in_", ".dms");
    std::ofstream inFile(tempInPath, std::ios::binary);
    if (!inFile) {
        Logger::Error("Failed to create temporary input file for DMS decompression");
        return std::nullopt;
    }
    inFile.write(reinterpret_cast<const char*>(dmsData.data()), dmsData.size());
    inFile.close();

    // Call the file-based decompression
    auto result = ConvertToBuffer(tempInPath.string());

    // Clean up temp input file
    RemoveQuietly(tempInPath);

    return result;
}

} // namespace adm::core

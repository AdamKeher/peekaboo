#include "GzipUtils.h"

#include <zlib.h>

#include <algorithm>
#include <cctype>

namespace adm::core::gzip {

bool IsGzip(const std::vector<uint8_t>& data)
{
    return data.size() >= 3 && data[0] == 0x1F && data[1] == 0x8B && data[2] == 8;
}

bool Decompress(const std::vector<uint8_t>& data, size_t maxBytes, std::vector<uint8_t>& out,
                std::string& error)
{
    out.clear();
    error.clear();
    if (!IsGzip(data)) {
        error = "not a gzip stream";
        return false;
    }

    z_stream zs{};
    // 16 + MAX_WBITS: a gzip wrapper, checked (header, CRC-32 and size) by zlib itself.
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        error = "zlib could not start";
        return false;
    }

    std::vector<uint8_t> chunk(64 * 1024);
    zs.next_in = const_cast<Bytef*>(data.data());
    zs.avail_in = static_cast<uInt>(data.size());
    int rc = Z_OK;
    while (true) {
        zs.next_out = chunk.data();
        zs.avail_out = static_cast<uInt>(chunk.size());
        rc = inflate(&zs, Z_NO_FLUSH);
        const size_t produced = chunk.size() - zs.avail_out;
        if (out.size() + produced > maxBytes) {
            error = "the image inside is larger than any floppy image";
            rc = Z_DATA_ERROR;
            break;
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<long>(produced));
        if (rc == Z_STREAM_END) {
            // Another member may follow (gzip allows concatenation). Trailing zero
            // padding, which some tools leave, is not one.
            const bool more = zs.avail_in >= 3 && zs.next_in[0] == 0x1F && zs.next_in[1] == 0x8B;
            if (!more)
                break;
            if (inflateReset(&zs) != Z_OK) {
                rc = Z_DATA_ERROR;
                break;
            }
            continue;
        }
        if (rc != Z_OK) {
            // Z_BUF_ERROR with no input left: the stream stops before its end.
            if (rc == Z_BUF_ERROR && zs.avail_in == 0)
                error = "the stream is cut short";
            break;
        }
        if (zs.avail_in == 0 && produced == 0) {
            error = "the stream is cut short";
            rc = Z_DATA_ERROR;
            break;
        }
    }
    if (rc != Z_STREAM_END && error.empty())
        error = zs.msg && *zs.msg ? zs.msg : "corrupt data";
    inflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        out.clear();
        return false;
    }
    return true;
}

bool Compress(const std::vector<uint8_t>& data, std::vector<uint8_t>& out, std::string& error)
{
    out.clear();
    error.clear();
    z_stream zs{};
    if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) !=
        Z_OK) {
        error = "zlib could not start";
        return false;
    }
    out.resize(deflateBound(&zs, static_cast<uLong>(data.size())) + 32);
    zs.next_in = const_cast<Bytef*>(data.data());
    zs.avail_in = static_cast<uInt>(data.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    const int rc = deflate(&zs, Z_FINISH);
    const size_t produced = out.size() - zs.avail_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        error = "compression failed";
        out.clear();
        return false;
    }
    out.resize(produced);
    return true;
}

std::string InnerName(const std::string& name)
{
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    auto endsWith = [&](const std::string& suffix) {
        return lower.size() >= suffix.size() &&
               lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (endsWith(".adz"))
        return name.substr(0, name.size() - 4) + ".adf";
    if (endsWith(".gz"))
        return name.substr(0, name.size() - 3);
    return name;
}

} // namespace adm::core::gzip

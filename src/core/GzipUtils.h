#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace adm::core {

// In-memory gzip (RFC 1952), for disk images that come compressed: an `.adz` is a
// gzipped ADF, and `.adf.gz` is the same thing under another name. The hard-disk
// equivalent (`.hdz`) streams from its file instead - see HardfileInspector.
namespace gzip {

// The gzip magic: 1F 8B, then deflate (8).
bool IsGzip(const std::vector<uint8_t>& data);

// Inflate a whole gzip stream. Concatenated members are read one after another, as
// gunzip does. Fails (false, `error` set, `out` empty) on a damaged stream, a CRC or
// size mismatch in the trailer, or an image larger than `maxBytes`.
bool Decompress(const std::vector<uint8_t>& data, size_t maxBytes, std::vector<uint8_t>& out,
                std::string& error);

// Deflate `data` into a single-member gzip stream (best compression). Used to write
// an `.adz` back in the format it was read from.
bool Compress(const std::vector<uint8_t>& data, std::vector<uint8_t>& out, std::string& error);

// The name a gzipped image's contents go by: "Game.adz" -> "Game.adf",
// "Game.adf.gz" -> "Game.adf", anything else with ".gz" dropped. Lets the decode
// pipeline re-enter on the inner name and pick the right reader for it.
std::string InnerName(const std::string& name);

} // namespace gzip
} // namespace adm::core

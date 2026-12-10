#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "RipTools.h"

namespace adm::core {

class RipToolsService;

// One entry of the active disk, as DIR lists it.
struct ArDiskEntry
{
    std::string path; // "c/dir"
    int depth = 0;    // 0 for the root's entries
    bool isDir = false;
    int32_t size = 0;
    std::string dataType;
    std::string packer; // empty: not crunched, or not identified yet
    std::string linker;
};

struct ArDiskListing
{
    std::string volume;
    std::vector<ArDiskEntry> entries;
    bool packersKnown = false; // xfd-native has named the packers (or is not in use)
    size_t waiting = 0;        // files whose packer is still to come
};

// The packer and rip tools (xfd-native, prowiz) for DIR, XFD and RIP. Every hook may be null;
// a command that needs a missing one says so.
struct ArRipHost
{
    std::function<RipToolsService*()> service;
    std::function<bool(ArDiskListing& out, std::string& error)> listDisk;
    std::function<bool(const std::string& path, std::vector<uint8_t>& out, std::string& error)>
        readDiskFile;
    // the whole image, for RIP DISK
    std::function<bool(std::vector<uint8_t>& out, std::string& error)> readDiskImage;
    // replaces a file's bytes, keeping its name and protection bits (XFD R)
    std::function<bool(const std::string& path, const std::vector<uint8_t>& data,
                       std::string& error)>
        replaceDiskFile;
    std::function<void(const std::vector<uint8_t>& bytes, const std::string& name)> playModule;
    // fills the Music & Packers window with a RIP's findings
    std::function<void(bool memory, const std::string& what, uint32_t base,
                       const std::vector<RipFinding>& findings)>
        showRips;
};

} // namespace adm::core

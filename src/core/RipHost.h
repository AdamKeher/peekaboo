#pragma once

#include <cstdint>
#include <functional>
#include <span>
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
    // Which document this is: the application's document id, 0 where there is only ever one.
    // What ArDiskFileRef checks to know the disk a command read is still the one in front.
    uint32_t documentId = 0;
};

// A disk file as a command read it: the document that was active, the path, and a hash of the
// bytes (ContentHash). Taken when the command is parsed and checked when its job ends, so a
// write that comes a frame or a minute later lands on the file that was read, or nowhere - not on
// whichever disk is in front by then (APP-A2).
struct ArDiskFileRef
{
    uint32_t documentId = 0;
    std::string path;
    uint64_t contentHash = 0;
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
    // replaces a file's bytes, keeping its name and protection bits (XFD R). Every hook works on
    // the disk in front when it is called: work that writes later goes through
    // ReplaceDiskFileIfUnchanged, not straight here.
    std::function<bool(const std::string& path, const std::vector<uint8_t>& data,
                       std::string& error)>
        replaceDiskFile;
    std::function<void(const std::vector<uint8_t>& bytes, const std::string& name)> playModule;
    // fills the Music & Packers window with a RIP's findings
    std::function<void(bool memory, const std::string& what, uint32_t base,
                       const std::vector<RipFinding>& findings)>
        showRips;
};

// The ref of `path` on the disk in front, whose bytes were just read as `bytes`. False (with
// `error`) when there is no disk document to list.
bool RefDiskFile(const ArRipHost& host, const std::string& path, std::span<const uint8_t> bytes,
                 ArDiskFileRef& out, std::string& error);

// Replaces the file `ref` names with `data` when the disk in front is still the document it was
// read from and the file still holds the same bytes. Otherwise nothing is written and the answer
// is false, with "the disk changed" in `error`.
bool ReplaceDiskFileIfUnchanged(const ArRipHost& host, const ArDiskFileRef& ref,
                                const std::vector<uint8_t>& data, std::string& error);

} // namespace adm::core

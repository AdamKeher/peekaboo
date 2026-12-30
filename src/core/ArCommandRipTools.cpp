// DIR, XFD and RIP: the active disk's files with their packers, and the two separate programs
// Peekaboo runs for packers and music (core/RipTools.h): xfd-native and prowiz. The tools run on
// their own thread; these commands print when a job finishes, a frame or more later.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>

#include <fmt/format.h>

#include "ArCommandInterpreter.h"
#include "DocumentPackers.h"
#include "RipToolsService.h"

namespace adm::core {

namespace {

std::string Upper(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string Lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool WriteHostFile(const std::string& path, const std::vector<uint8_t>& data, std::string& error)
{
    std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
    if (out)
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    if (!out) {
        error = "cannot write " + path;
        return false;
    }
    return true;
}

// "PowerPacker 4.0 (executable)", "not crunched, linked: 4EF9 Linker"
std::string DescribePacker(const PackerResult& r)
{
    if (r.Failed())
        return r.error.empty() ? r.status : r.error;
    if (!r.Crunched())
        return r.linker.empty() ? "not crunched" : "not crunched, linked: " + r.linker;
    std::string text = r.PackerChain();
    if (!r.type.empty() || !r.protection.empty()) {
        text += " (" + r.type;
        if (!r.protection.empty())
            text += (r.type.empty() ? "" : ", ") + r.protection;
        text += ")";
    }
    return text;
}

std::string BaseName(const std::string& path)
{
    const auto slash = path.find_last_of("/:");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

bool RefDiskFile(const ArRipHost& host, const std::string& path, std::span<const uint8_t> bytes,
                 ArDiskFileRef& out, std::string& error)
{
    ArDiskListing listing;
    if (!host.listDisk || !host.listDisk(listing, error)) {
        if (error.empty())
            error = "No disk document is open";
        return false;
    }
    out.documentId = listing.documentId;
    out.path = path;
    out.contentHash = ContentHash(bytes);
    return true;
}

bool ReplaceDiskFileIfUnchanged(const ArRipHost& host, const ArDiskFileRef& ref,
                                const std::vector<uint8_t>& data, std::string& error)
{
    if (!host.replaceDiskFile) {
        error = "No disk document that can be written";
        return false;
    }
    // Both on this thread, just before the write: nothing can change the disk in between
    ArDiskListing listing;
    std::vector<uint8_t> now;
    std::string ignored;
    const bool same = host.listDisk && host.listDisk(listing, ignored) &&
                      listing.documentId == ref.documentId && host.readDiskFile &&
                      host.readDiskFile(ref.path, now, ignored) &&
                      ContentHash(now) == ref.contentHash;
    if (!same) {
        error = "The disk changed since " + ref.path + " was read: it was not replaced";
        return false;
    }
    return host.replaceDiskFile(ref.path, data, error);
}

bool ArCommandInterpreter::PostRipJob(bool needsProwiz, std::function<void(RipToolRunner&)> work,
                                      std::function<void()> done)
{
    RipToolsService* service = m_host.rip.service ? m_host.rip.service() : nullptr;
    if (!service) {
        Error("The packer tools are not available here");
        return false;
    }
    const auto status = service->GetStatus();
    const auto& tool = needsProwiz ? status.prowiz : status.xfd;
    if (!tool.Usable()) {
        Error(status.located ? RipToolsService::Describe(tool)
                             : std::string(needsProwiz ? "prowiz" : "xfd-native") +
                                   " is still being looked for - try again");
        return false;
    }
    std::weak_ptr<bool> alive = m_lifetime;
    auto jobs = m_toolJobs;
    ++*jobs;
    service->Post(std::move(work), [alive, jobs, done = std::move(done)] {
        --*jobs;
        if (alive.lock())
            done();
    });
    return true;
}

// DIR (<path>) (ALL)
void ArCommandInterpreter::CmdDir(const std::string& args)
{
    if (!m_host.rip.listDisk) {
        Error("DIR needs a disk document");
        return;
    }
    std::string path;
    bool all = false;
    for (const auto& t : Tokenize(args)) {
        if (Upper(t) == "ALL")
            all = true;
        else
            path = t;
    }
    while (!path.empty() && (path.back() == '/' || path.back() == ':'))
        path.pop_back();
    if (const auto colon = path.find(':'); colon != std::string::npos)
        path = path.substr(colon + 1); // "df0:c" or "Workbench:c" -> "c"

    ArDiskListing listing;
    std::string error;
    if (!m_host.rip.listDisk(listing, error)) {
        Error(error.empty() ? "No disk document is open" : error);
        return;
    }

    const std::string prefix = Lower(path);
    const int baseDepth =
        prefix.empty() ? 0 : static_cast<int>(std::count(prefix.begin(), prefix.end(), '/')) + 1;
    bool dirFound = prefix.empty();
    std::vector<const ArDiskEntry*> shown;
    size_t files = 0, crunched = 0;
    for (const auto& e : listing.entries) {
        const std::string lp = Lower(e.path);
        if (!prefix.empty()) {
            if (lp == prefix && e.isDir)
                dirFound = true;
            if (lp.size() <= prefix.size() || lp.compare(0, prefix.size(), prefix) != 0 ||
                lp[prefix.size()] != '/')
                continue;
        }
        if (!all && e.depth != baseDepth)
            continue;
        shown.push_back(&e);
        if (!e.isDir) {
            ++files;
            if (!e.packer.empty())
                ++crunched;
        }
    }
    if (!dirFound) {
        Error("No directory '" + path + "' on " + listing.volume);
        return;
    }

    Info(fmt::format("{}:{}", listing.volume, path));
    EmitTableHead(fmt::format("{:<32} {:>8}  {:<22} {}", "Name", "Size", "Type", "Packer"));
    for (const auto* e : shown) {
        const std::string name = all ? e->path : BaseName(e->path);
        if (e->isDir) {
            Emit(fmt::format("{:<32} {:>8}", name + "/", "(dir)"));
            continue;
        }
        std::string packer = e->packer;
        if (packer.empty() && !e->linker.empty())
            packer = "linked: " + e->linker;
        const std::string type = e->dataType.empty() ? "-" : e->dataType;
        Emit(fmt::format("{:<32} {:>8}  {:<22} {}", name, e->size, type, packer),
             e->packer.empty() ? ArColor::Default : ArColor::Highlight);
    }
    std::string summary =
        fmt::format("{} file{}, {} crunched", files, files == 1 ? "" : "s", crunched);
    if (listing.waiting)
        summary += fmt::format(" - xfd-native has {} still to name", listing.waiting);
    else if (!listing.packersKnown)
        summary += " - packers not identified (see XFD)";
    Info(summary);
}

// XFD (<path>) | D <path> (<host>) | R <path> | U <path> <dir> | M <s> <e> (<dest>) | SLAVES
void ArCommandInterpreter::CmdXfd(const std::string& args)
{
    auto tokens = Tokenize(args);
    RipToolsService* service = m_host.rip.service ? m_host.rip.service() : nullptr;

    if (tokens.empty()) {
        if (!service) {
            Error("The packer tools are not available here");
            return;
        }
        const auto status = service->GetStatus();
        if (!status.located) {
            Info("Looking for xfd-native and prowiz...");
            return;
        }
        for (const auto* tool : {&status.xfd, &status.prowiz})
            Emit(RipToolsService::Describe(*tool),
                 tool->Usable() ? ArColor::Default : ArColor::Error);
        return;
    }

    const std::string sub = Upper(tokens[0]);
    auto readFile = [this](const std::string& path, std::vector<uint8_t>& out) {
        std::string error;
        if (!m_host.rip.readDiskFile) {
            Error("XFD needs a disk document");
            return false;
        }
        if (!m_host.rip.readDiskFile(path, out, error)) {
            Error(error.empty() ? "No file '" + path + "' on the disk" : error);
            return false;
        }
        return true;
    };

    if (sub == "SLAVES") {
        const std::string filter = tokens.size() > 1 ? Lower(tokens[1]) : std::string();
        auto slaves = std::make_shared<std::vector<XfdSlave>>();
        auto error = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        PostRipJob(
            false, [=](RipToolRunner& r) { *ok = r.ListSlaves(*slaves, *error); },
            [this, slaves, error, ok, filter] {
                if (!*ok) {
                    Error("xfd-native: " + *error);
                    return;
                }
                size_t shown = 0;
                for (const auto& s : *slaves) {
                    if (!filter.empty() && Lower(s.name).find(filter) == std::string::npos)
                        continue;
                    Emit(fmt::format("{:<40} {:<10} {}", s.name, s.type, s.source));
                    ++shown;
                }
                Info(fmt::format("{} of {} packers", shown, slaves->size()));
            });
        return;
    }

    if (sub == "M") {
        if (tokens.size() < 3) {
            Error("Usage: XFD M <start> <end> (<dest>)");
            return;
        }
        const auto start = ParseNumber(tokens[1]);
        const auto end = ParseNumber(tokens[2]);
        std::optional<uint32_t> dest;
        if (tokens.size() > 3 && !(dest = ParseNumber(tokens[3]))) {
            Error("Bad destination address");
            return;
        }
        if (!start || !end || *end <= *start || *end - *start > 16u * 1024 * 1024) {
            Error("Usage: XFD M <start> <end> (<dest>) - at most 16 MB");
            return;
        }
        auto bytes = std::make_shared<std::vector<uint8_t>>(*end - *start);
        m_mem->Read(*start, bytes->data(), bytes->size());
        auto results = std::make_shared<std::vector<PackerResult>>();
        auto error = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        const uint32_t from = *start;
        Info(fmt::format("Decrunching ${:06X}-${:06X}...", *start, *end));
        PostRipJob(
            false,
            [=](RipToolRunner& r) {
                *ok = r.Decrunch({*bytes}, true, XfdAddressHeader::None, *results, *error);
            },
            [this, results, error, ok, from, dest] {
                if (!*ok || results->empty()) {
                    Error("xfd-native: " + *error);
                    return;
                }
                const auto& res = results->front();
                if (res.status != "decrunched") {
                    Emit(fmt::format("${:06X}: {}", from, DescribePacker(res)),
                         res.Failed() ? ArColor::Error : ArColor::Default);
                    return;
                }
                Emit(fmt::format("${:06X}: {} -> {} bytes", from, DescribePacker(res),
                                 res.output.size()));
                if (res.loadAddress)
                    Emit(fmt::format("  absolute: loads at ${:06X}, starts at ${:06X}",
                                     *res.loadAddress, res.jumpAddress.value_or(0)));
                if (dest) {
                    std::string werr;
                    if (!m_mem->Write(*dest, res.output.data(), res.output.size(), werr))
                        Error("Write failed: " + werr);
                    else
                        Info(fmt::format("Written at ${:06X}-${:06X}", *dest,
                                         *dest + static_cast<uint32_t>(res.output.size())));
                }
            });
        return;
    }

    if (sub == "D" || sub == "R") {
        if (tokens.size() < 2) {
            Error(sub == "D" ? "Usage: XFD D <path> (<host file>)" : "Usage: XFD R <path>");
            return;
        }
        if (sub == "R" && !m_host.rip.replaceDiskFile) {
            Error("XFD R needs a disk document that can be written");
            return;
        }
        const std::string path = tokens[1];
        const std::string hostFile = sub == "D" && tokens.size() > 2 ? tokens[2] : std::string();
        auto bytes = std::make_shared<std::vector<uint8_t>>();
        if (!readFile(path, *bytes))
            return;
        const bool inPlace = sub == "R";
        // XFD R writes when the job ends: to this disk's file as it is now, or not at all
        ArDiskFileRef ref;
        if (std::string rerr; inPlace && !RefDiskFile(m_host.rip, path, *bytes, ref, rerr)) {
            Error(rerr);
            return;
        }
        auto results = std::make_shared<std::vector<PackerResult>>();
        auto error = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        PostRipJob(
            false,
            [=](RipToolRunner& r) {
                *ok = r.Decrunch({*bytes}, true, XfdAddressHeader::None, *results, *error);
            },
            [this, results, error, ok, path, hostFile, inPlace, ref] {
                if (!*ok || results->empty()) {
                    Error("xfd-native: " + *error);
                    return;
                }
                const auto& res = results->front();
                if (res.status != "decrunched") {
                    Emit(path + ": " + DescribePacker(res),
                         res.Failed() ? ArColor::Error : ArColor::Default);
                    return;
                }
                Emit(fmt::format("{}: {} -> {} bytes", path, DescribePacker(res),
                                 res.output.size()));
                std::string werr;
                if (inPlace) {
                    if (ReplaceDiskFileIfUnchanged(m_host.rip, ref, res.output, werr))
                        Info("Replaced " + path + " on the disk");
                    else
                        Error(werr);
                } else if (!hostFile.empty()) {
                    if (WriteHostFile(hostFile, res.output, werr))
                        Info("Saved " + hostFile);
                    else
                        Error(werr);
                }
            });
        return;
    }

    if (sub == "U") {
        if (tokens.size() < 3) {
            Error("Usage: XFD U <path> <host folder>");
            return;
        }
        const std::string path = tokens[1];
        const std::string folder = tokens[2];
        auto bytes = std::make_shared<std::vector<uint8_t>>();
        if (!readFile(path, *bytes))
            return;
        auto result = std::make_shared<UnlinkResult>();
        auto error = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        PostRipJob(
            false, [=](RipToolRunner& r) { *ok = r.Unlink(*bytes, *result, *error); },
            [this, result, error, ok, path, folder] {
                if (!*ok) {
                    Error("xfd-native: " + *error);
                    return;
                }
                if (result->status != "unlinked") {
                    Emit(path + ": " +
                             (result->status == "not_linked" ? "not linked" : result->error),
                         result->status == "not_linked" ? ArColor::Default : ArColor::Error);
                    return;
                }
                const auto base =
                    std::filesystem::u8path(folder) / std::filesystem::u8path(BaseName(path));
                std::string werr;
                const auto one = base.u8string() + u8".1";
                const auto two = base.u8string() + u8".2";
                const std::string p1(one.begin(), one.end()), p2(two.begin(), two.end());
                if (!WriteHostFile(p1, result->part1, werr) ||
                    !WriteHostFile(p2, result->part2, werr)) {
                    Error(werr);
                    return;
                }
                Emit(fmt::format("{}: {} -> {} + {} bytes", path, result->linker,
                                 result->part1.size(), result->part2.size()));
                Info("Saved " + p1 + " and " + p2);
            });
        return;
    }

    // XFD <path>: name the packer
    const std::string path = tokens[0];
    auto bytes = std::make_shared<std::vector<uint8_t>>();
    if (!readFile(path, *bytes))
        return;
    auto results = std::make_shared<std::vector<PackerResult>>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    PostRipJob(
        false, [=](RipToolRunner& r) { *ok = r.Identify({*bytes}, *results, *error); },
        [this, results, error, ok, path] {
            if (!*ok || results->empty()) {
                Error("xfd-native: " + *error);
                return;
            }
            Emit(path + ": " + DescribePacker(results->front()));
        });
}

void ArCommandInterpreter::EmitRipFindings()
{
    if (m_rips.empty()) {
        Info("Nothing found in " + m_ripsWhat);
        return;
    }
    EmitTableHead(fmt::format("{:>3}  {:>9} {:>8}  {:<6} {:<10} {}", "#", "Offset", "Size", "Kind",
                              "Status", "Format"));
    for (size_t i = 0; i < m_rips.size(); ++i) {
        const auto& f = m_rips[i];
        const std::string where = m_ripsMemory ? fmt::format("${:06X}", m_ripsBase + f.offset)
                                               : fmt::format("{}", f.offset);
        Emit(fmt::format("{:>3}  {:>9} {:>8}  {:<6} {:<10} {}", i + 1, where, f.size, f.kind,
                         f.status, f.format));
    }
    Info(fmt::format("{} found in {} - RIP SAVE <n> <file> (MOD), RIP PLAY <n>", m_rips.size(),
                     m_ripsWhat));
}

// RIP <s> <e> | DISK | FILE <path> | SAVE <n> <file> (MOD) | PLAY <n> | LIST
void ArCommandInterpreter::CmdRip(const std::string& args)
{
    auto tokens = Tokenize(args);
    if (tokens.empty()) {
        Error("Usage: RIP <start> <end> | RIP DISK | RIP FILE <path> | RIP SAVE <n> <file> "
              "(MOD) | RIP PLAY <n>");
        return;
    }
    const std::string sub = Upper(tokens[0]);

    if (sub == "LIST") {
        EmitRipFindings();
        return;
    }
    if (sub == "SAVE" || sub == "PLAY") {
        const auto n = tokens.size() > 1 ? ParseNumber("!" + tokens[1]) : std::nullopt;
        if (!n || *n < 1 || *n > m_rips.size()) {
            Error(m_rips.empty() ? "Nothing to " + Lower(sub) + " - run RIP first"
                                 : fmt::format("Pick a find from 1 to {}", m_rips.size()));
            return;
        }
        const auto& f = m_rips[*n - 1];
        if (sub == "PLAY") {
            const RipFile* file = f.File("converted");
            if (!file || file->data.empty())
                file = f.File("rip");
            if (f.kind != "music" || !file || file->data.empty()) {
                Error("Not a module");
                return;
            }
            if (!m_host.rip.playModule) {
                Error("No audio player here");
                return;
            }
            m_host.rip.playModule(file->data, file->name);
            Info("Playing " + file->name);
            return;
        }
        if (tokens.size() < 3) {
            Error("Usage: RIP SAVE <n> <host file> (MOD)");
            return;
        }
        const bool mod = tokens.size() > 3 && Upper(tokens[3]) == "MOD";
        const RipFile* file = f.File(mod ? "converted" : "rip");
        if (!file || file->data.empty()) {
            Error(mod ? "This find has no ProTracker conversion" : "This find has no file");
            return;
        }
        std::string werr;
        if (WriteHostFile(tokens[2], file->data, werr))
            Info(fmt::format("Saved {} ({} bytes)", tokens[2], file->data.size()));
        else
            Error(werr);
        return;
    }

    auto bytes = std::make_shared<std::vector<uint8_t>>();
    std::string what;
    bool memory = false;
    uint32_t base = 0;
    if (sub == "DISK") {
        std::string error;
        if (!m_host.rip.readDiskImage || !m_host.rip.readDiskImage(*bytes, error)) {
            Error(error.empty() ? "No disk image is open" : error);
            return;
        }
        what = "the disk image";
    } else if (sub == "FILE") {
        if (tokens.size() < 2) {
            Error("Usage: RIP FILE <path>");
            return;
        }
        std::string error;
        if (!m_host.rip.readDiskFile || !m_host.rip.readDiskFile(tokens[1], *bytes, error)) {
            Error(error.empty() ? "No file '" + tokens[1] + "' on the disk" : error);
            return;
        }
        what = tokens[1];
    } else {
        const auto start = ParseNumber(tokens[0]);
        const auto end = tokens.size() > 1 ? ParseNumber(tokens[1]) : std::nullopt;
        if (!start || !end || *end <= *start || *end - *start > 64u * 1024 * 1024) {
            Error("Usage: RIP <start> <end> - at most 64 MB");
            return;
        }
        bytes->resize(*end - *start);
        m_mem->Read(*start, bytes->data(), bytes->size());
        what = fmt::format("${:06X}-${:06X}", *start, *end);
        memory = true;
        base = *start;
    }

    auto findings = std::make_shared<std::vector<RipFinding>>();
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    Info("Scanning " + what + "...");
    PostRipJob(
        true, [=](RipToolRunner& r) { *ok = r.Scan(*bytes, {}, *findings, *error); },
        [this, findings, error, ok, what, memory, base] {
            if (!*ok) {
                Error("prowiz: " + *error);
                return;
            }
            m_rips = std::move(*findings);
            m_ripsWhat = what;
            m_ripsBase = base;
            m_ripsMemory = memory;
            EmitRipFindings();
            if (m_host.rip.showRips)
                m_host.rip.showRips(memory, what, base, m_rips);
        });
}

} // namespace adm::core

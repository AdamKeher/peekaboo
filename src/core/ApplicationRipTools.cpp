// xfd-native and prowiz in the application: each document's packers (the file list's Packer
// column, decrunched bytes for the viewers), the file list's decrunch / unlink / find-music
// actions, the Music & Packers window, Preferences, and the console's DIR / XFD / RIP.
// The tools are separate programs.

#include "Application.h"

#include <nfd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

#include <fmt/format.h>

#include "../ui/views/ARConsoleView.h"
#include "../ui/views/AudioPlayer.h"
#include "../ui/views/BlockEditorView.h"
#include "../ui/views/DebuggerView.h"
#include "../ui/views/FileListView.h"
#include "AudioModule.h"
#include "HunkParser.h"
#include "Logger.h"
#include "MemorySearcher.h"
#include "RipToolsService.h"

namespace adm {
namespace core {

namespace {

constexpr size_t kMaxImageScan = 64u * 1024 * 1024;

std::string Lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "Workbench:c/dir", "df0:c/dir", "/c/dir" or "c/dir" -> {"c", "dir"}
std::vector<std::string> SplitDiskPath(std::string path)
{
    if (const auto colon = path.find(':'); colon != std::string::npos)
        path = path.substr(colon + 1);
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= path.size()) {
        const auto next = path.find('/', pos);
        auto part = path.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (!part.empty())
            parts.push_back(Lower(part));
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    return parts;
}

const FileNode* FindNodeByPath(const FileNode& root, const std::string& path)
{
    const FileNode* node = &root;
    for (const auto& part : SplitDiskPath(path)) {
        const FileNode* next = nullptr;
        for (const auto& child : node->children) {
            if (!child.isDeleted && Lower(child.name) == part) {
                next = &child;
                break;
            }
        }
        if (!next)
            return nullptr;
        node = next;
    }
    return node == &root ? nullptr : node;
}

void ListTree(const FileNode& node, const std::string& prefix, int depth, ArDiskListing& out)
{
    for (const auto& child : node.children) {
        if (child.isDeleted)
            continue; // and the [Deleted Files] folder with them
        ArDiskEntry e;
        e.path = prefix.empty() ? child.name : prefix + "/" + child.name;
        e.depth = depth;
        e.isDir = child.isDir;
        e.size = child.size;
        e.dataType = child.dataType;
        e.packer = child.packer;
        e.linker = child.linker;
        out.entries.push_back(e);
        if (child.isDir)
            ListTree(child, e.path, depth + 1, out);
    }
}

bool WriteHostFile(const std::string& path, std::span<const uint8_t> data)
{
    std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

} // namespace

// ---- setup -----------------------------------------------------------------------------------

void Application::SetupRipTools()
{
    m_ripTools = std::make_unique<RipToolsService>();
    m_ripScanView = std::make_unique<ui::RipScanView>();
    ConfigureRipTools();

    ui::RipScanView::Callbacks callbacks;
    callbacks.scan = [this](const ui::RipScanView::ScanRequest& req) { StartRipScan(req); };
    callbacks.play = [this](const std::vector<uint8_t>& bytes, const std::string& name) {
        PlayModuleBytes(bytes, name);
    };
    callbacks.save = [this](const std::vector<uint8_t>& bytes, const std::string& name) {
        SaveBytesToHost(bytes, name);
    };
    callbacks.show = [this](ui::RipScanView::Source source, uint32_t where, uint32_t length) {
        if (source == ui::RipScanView::Source::Memory) {
            m_debuggerView->HighlightMemoryResult(where, length);
        } else if (source == ui::RipScanView::Source::Image && m_hexEditorView) {
            m_hexEditorView->HighlightSearchResult(where / 512, where % 512, length);
        }
    };
    callbacks.decrunch = [this](const std::vector<uint8_t>& bytes, const std::string& name) {
        DecrunchBytesToHost(bytes, name);
    };
    m_ripScanView->SetCallbacks(std::move(callbacks));

    m_preferencesView->SetRipToolsHooks(
        [this] {
            using Line = ui::PreferencesView::RipToolLine;
            const auto status = m_ripTools->GetStatus();
            if (!status.located)
                return std::pair<Line, Line>{{"Looking for xfd-native...", true},
                                             {"Looking for prowiz...", true}};
            return std::pair<Line, Line>{
                {RipToolsService::Describe(status.xfd), status.xfd.Usable()},
                {RipToolsService::Describe(status.prowiz), status.prowiz.Usable()}};
        },
        [this] { ConfigureRipTools(); });

    if (auto* console = m_debuggerView ? m_debuggerView->GetConsoleView() : nullptr)
        console->m_ripHost = MakeArRipHost();
}

void Application::ConfigureRipTools()
{
    if (!m_ripTools)
        return;
    const auto& p = m_userPrefs.Get();
    RipToolSettings settings;
    settings.xfdPath = p.xfdnativePath;
    settings.prowizPath = p.prowizPath;
    settings.xfdSlavesDir = p.xfdSlavesDir;
    std::error_code ec;
    // main() made the working directory the executable's folder
    m_ripTools->Configure(settings, std::filesystem::current_path(ec));
}

void Application::ServiceRipTools()
{
    if (!m_ripTools)
        return;
    m_ripTools->Poll();

    const auto status = m_ripTools->GetStatus();
    if (status.generation == m_ripToolsGeneration)
        return;
    // The tools were found (or changed): every document's packers are named again
    m_ripToolsGeneration = status.generation;
    m_xfdUsable = status.xfd.Usable();
    m_prowizUsable = status.prowiz.Usable();
    m_ripScanView->SetTools(m_prowizUsable, m_xfdUsable,
                            m_prowizUsable ? std::string() : status.prowiz.problem);
    for (auto& doc : m_documents) {
        if (!doc->fileListView)
            continue;
        doc->fileListView->SetRipToolsAvailable(m_xfdUsable, m_prowizUsable);
        if (doc->kind == DocumentKind::HostDirectory)
            UpdateHostDirectoryDocument(doc.get());
        else if (doc->volume.IsMounted() && doc->volume.HasFileSystem())
            UpdateDocumentViews(doc.get(), /*preserveNavigation=*/true);
    }
}

// ---- document packers ------------------------------------------------------------------------

void Application::IdentifyContentType(std::span<const uint8_t> data, std::string& type,
                                      std::string& group)
{
    const auto result = m_dataTypeManager.Identify(data.first(std::min<size_t>(data.size(), 2048)));
    if (!result.IsValid())
        return;
    type = result.name;
    group = result.group;
    // For executables, a RomTag says whether it is a library, device and so on
    if (result.group == "Executable") {
        const std::vector<uint8_t> fileData(data.begin(), data.end());
        switch (HunkParser::DetectResidentType(fileData)) {
            case ResidentType::Library:
                type = "Amiga Library";
                break;
            case ResidentType::Device:
                type = "Amiga Device";
                break;
            case ResidentType::Handler:
                type = "Amiga Handler";
                break;
            case ResidentType::Resource:
                type = "Amiga Resource";
                break;
            default:
                break;
        }
    }
}

DiskDocument* Application::FindDocumentById(uint32_t id) const
{
    for (const auto& doc : m_documents)
        if (doc->id == id)
            return doc.get();
    return nullptr;
}

void Application::ApplyPackersToView(DiskDocument* doc)
{
    if (!doc || !doc->fileListView)
        return;
    const auto& cache = doc->packers;
    doc->fileListView->UpdateNodes([&cache](FileNode& node) {
        if (node.isDir || node.startSector < 0)
            return;
        if (const auto* info = cache.Find(static_cast<uint32_t>(node.startSector)))
            ApplyPackerInfo(*info, node);
    });
}

void Application::StartPackerJobs(DiskDocument* doc)
{
    if (!doc || !m_ripTools || !m_xfdUsable || !m_userPrefs.Get().identifyPackers)
        return;
    auto& cache = doc->packers;
    if (cache.identifying)
        return; // its done callback comes back here
    if (cache.pending.empty()) {
        StartDecrunchJobs(doc);
        return;
    }

    struct Job
    {
        std::vector<PendingPackerFile> files;
        std::vector<PackerResult> results;
        std::string error;
        bool ok = false;
    };
    auto job = std::make_shared<Job>();
    job->files = std::move(cache.pending);
    cache.pending.clear();
    cache.identifying = true;
    const uint32_t docId = doc->id;
    const uint32_t generation = cache.generation;

    m_ripTools->Post(
        [job](RipToolRunner& runner) {
            std::vector<std::span<const uint8_t>> inputs;
            inputs.reserve(job->files.size());
            for (const auto& f : job->files)
                inputs.emplace_back(*f.bytes);
            job->ok = runner.Identify(inputs, job->results, job->error);
        },
        [this, job, docId, generation] {
            auto* doc = FindDocumentById(docId);
            if (!doc)
                return;
            auto& cache = doc->packers;
            cache.identifying = false;
            if (cache.generation != generation) {
                StartPackerJobs(doc); // the tools changed meanwhile: what was queued since
                return;
            }
            if (!job->ok) {
                Logger::Warn("xfd-native could not name the packers: {}", job->error);
                return;
            }
            for (size_t i = 0; i < job->files.size() && i < job->results.size(); ++i) {
                const auto& f = job->files[i];
                FilePackerInfo info;
                info.hash = f.hash;
                info.size = static_cast<uint32_t>(f.bytes->size());
                info.identify = std::move(job->results[i]);
                if (info.Crunched())
                    info.source = f.bytes;
                cache.files[f.header] = std::move(info);
            }
            ApplyPackersToView(doc);
            StartPackerJobs(doc); // files queued meanwhile, then the decrunches
        });
}

void Application::StartDecrunchJobs(DiskDocument* doc)
{
    auto& cache = doc->packers;
    if (cache.decrunching)
        return;
    const auto headers = FilesToDecrunch(cache);
    if (headers.empty())
        return;

    struct Job
    {
        std::vector<uint32_t> headers;
        std::vector<uint64_t> hashes;
        std::vector<std::shared_ptr<const std::vector<uint8_t>>> bytes;
        std::vector<PackerResult> results;
        std::string error;
        bool ok = false;
    };
    auto job = std::make_shared<Job>();
    for (uint32_t header : headers) {
        auto& info = cache.files[header];
        info.decrunchTried = true;
        if (!info.source)
            continue;
        job->headers.push_back(header);
        job->hashes.push_back(info.hash);
        job->bytes.push_back(std::move(info.source));
        info.source.reset();
    }
    if (job->headers.empty())
        return;
    cache.decrunching = true;
    const uint32_t docId = doc->id;

    m_ripTools->Post(
        [job](RipToolRunner& runner) {
            std::vector<std::span<const uint8_t>> inputs;
            for (const auto& b : job->bytes)
                inputs.emplace_back(*b);
            job->ok =
                runner.Decrunch(inputs, true, XfdAddressHeader::None, job->results, job->error);
        },
        [this, job, docId] {
            auto* doc = FindDocumentById(docId);
            if (!doc)
                return;
            auto& cache = doc->packers;
            cache.decrunching = false;
            if (!job->ok) {
                Logger::Warn("xfd-native could not decrunch: {}", job->error);
                return;
            }
            for (size_t i = 0; i < job->headers.size() && i < job->results.size(); ++i) {
                auto it = cache.files.find(job->headers[i]);
                if (it == cache.files.end() || it->second.hash != job->hashes[i])
                    continue; // the file changed since
                auto& info = it->second;
                info.decrunch = std::move(job->results[i]);
                if (info.decrunch.status == "decrunched" && !info.decrunch.output.empty()) {
                    auto out =
                        std::make_shared<std::vector<uint8_t>>(std::move(info.decrunch.output));
                    info.decrunch.output.clear();
                    IdentifyContentType(*out, info.decrunchedType, info.decrunchedGroup);
                    info.decrunched = std::move(out);
                }
            }
            ApplyPackersToView(doc);
            StartDecrunchJobs(doc); // the next batch, if the limit held some back
        });
}

// ---- reading and writing a document's files ---------------------------------------------------

std::vector<uint8_t> Application::ReadDocumentFile(DiskDocument* doc, uint32_t sector) const
{
    std::vector<uint8_t> bytes;
    if (!doc)
        return bytes;
    if (doc->kind == DocumentKind::HostDirectory && doc->hostDirectory) {
        auto entry = doc->hostEntryIds.find(sector);
        std::string error;
        if (entry != doc->hostEntryIds.end())
            doc->hostDirectory->ReadFile(entry->second, bytes, error);
        return bytes;
    }
    const std::string content = doc->volume.ReadFileContent(sector);
    bytes.assign(content.begin(), content.end());
    return bytes;
}

std::vector<uint8_t> Application::ReadDocumentImage(DiskDocument* doc) const
{
    std::vector<uint8_t> image;
    if (!doc || doc->kind == DocumentKind::HostDirectory || !doc->volume.IsMounted())
        return image;
    const uint32_t blocks = doc->volume.GetTotalBlocks();
    for (uint32_t b = 0; b < blocks && image.size() < kMaxImageScan; ++b) {
        const auto block = doc->volume.ReadBlock(b);
        image.insert(image.end(), block.begin(), block.end());
    }
    return image;
}

bool Application::ReplaceDocumentFile(DiskDocument* doc, uint32_t sector,
                                      const std::vector<uint8_t>& data, std::string& error)
{
    if (!doc) {
        error = "No document";
        return false;
    }
    if (doc->kind == DocumentKind::HostDirectory && doc->hostDirectory) {
        auto entry = doc->hostEntryIds.find(sector);
        if (entry == doc->hostEntryIds.end()) {
            error = "No such file";
            return false;
        }
        if (!doc->hostDirectory->WriteFile(entry->second, data, error))
            return false;
        doc->hostDirectory->RefreshNow(error);
        UpdateHostDirectoryDocument(doc);
        return true;
    }
    if (doc->IsWriteProtected()) {
        error = "The disk is write-protected";
        return false;
    }
    const auto details = doc->volume.AnalyzeBlock(sector, doc->volume.ReadBlock(sector));
    const int64_t blocksNeeded =
        static_cast<int64_t>(doc->volume.CalculateRequiredBlocks(data.size())) -
        static_cast<int64_t>(doc->volume.CalculateRequiredBlocks(details.byteSize));
    if (blocksNeeded > 0 && doc->volume.GetFreeBlocks() < static_cast<uint32_t>(blocksNeeded)) {
        error = AdfHandler::InsufficientSpaceMessage(
            "Decrunch", static_cast<uint32_t>(blocksNeeded), doc->volume.GetFreeBlocks());
        return false;
    }
    if (!doc->volume.DeleteFile(details.parent, details.name)) {
        error = "Could not remove the crunched file";
        return false;
    }
    if (!doc->volume.ImportFile(details.parent, details.name, data)) {
        error = "Could not write the decrunched file (the crunched one is gone)";
        UpdateDocumentViews(doc, true);
        return false;
    }
    if (const uint32_t header = doc->volume.FindFile(details.parent, details.name))
        doc->volume.SetPermissions(header, details.access);
    UpdateDocumentViews(doc, true);
    return true;
}

// ---- the file list's actions -----------------------------------------------------------------

void Application::HandleRipAction(DiskDocument* doc, int action, uint32_t sector,
                                  const std::string& name)
{
    using Action = ui::FileListView::RipAction;
    if (!doc || !m_ripTools)
        return;
    const auto act = static_cast<Action>(action);

    if (act == Action::ScanImage) {
        auto image = ReadDocumentImage(doc);
        if (image.empty())
            return;
        ScanBytesForRips(ui::RipScanView::Source::Image,
                         doc->fileListView ? doc->fileListView->GetRoot().name : "the image", 0,
                         std::move(image));
        return;
    }

    auto bytes = ReadDocumentFile(doc, sector);
    if (bytes.empty()) {
        m_errorMessage = "Could not read " + name;
        m_showErrorModal = true;
        return;
    }

    if (act == Action::ScanFile) {
        ScanBytesForRips(ui::RipScanView::Source::File, name, 0, std::move(bytes));
        return;
    }

    if (act == Action::DecrunchToHost) {
        // Already decrunched in the background: no need to run it again
        if (auto done = doc->packers.Decrunched(sector, ContentHash(bytes))) {
            SaveBytesToHost(*done, name);
            return;
        }
        DecrunchBytesToHost(std::move(bytes), name);
        return;
    }

    struct Job
    {
        std::vector<uint8_t> bytes;
        std::vector<PackerResult> results;
        UnlinkResult unlink;
        std::string error;
        bool ok = false;
    };
    auto job = std::make_shared<Job>();
    job->bytes = std::move(bytes);
    const uint32_t docId = doc->id;

    if (act == Action::DecrunchInPlace) {
        m_ripTools->Post(
            [job](RipToolRunner& r) {
                job->ok = r.Decrunch({job->bytes}, true, XfdAddressHeader::None, job->results,
                                     job->error);
            },
            [this, job, docId, sector, name] {
                auto* doc = FindDocumentById(docId);
                if (!doc)
                    return;
                std::string error = job->error;
                const PackerResult* r = job->results.empty() ? nullptr : &job->results.front();
                if (job->ok && r && r->status == "decrunched" &&
                    ReplaceDocumentFile(doc, sector, r->output, error)) {
                    Logger::Info("Decrunched {} in place ({} -> {} bytes, {})", name,
                                 job->bytes.size(), r->output.size(), r->PackerChain());
                    return;
                }
                if (r && error.empty())
                    error = r->error.empty() ? "it is not crunched" : r->error;
                m_errorMessage = "Could not decrunch " + name + ":\n" + error;
                m_showErrorModal = true;
            });
        return;
    }

    if (act == Action::UnlinkToHost) {
        m_ripTools->Post(
            [job](RipToolRunner& r) { job->ok = r.Unlink(job->bytes, job->unlink, job->error); },
            [this, job, name] {
                if (!job->ok || job->unlink.status != "unlinked") {
                    m_errorMessage = "Could not unlink " + name + ":\n" +
                                     (job->ok ? job->unlink.error : job->error);
                    m_showErrorModal = true;
                    return;
                }
                nfdchar_t* outPath = nullptr;
                if (NFD_PickFolder(&outPath, nullptr) != NFD_OKAY)
                    return;
                const auto base = std::filesystem::u8path(outPath) / std::filesystem::u8path(name);
                NFD_FreePath(outPath);
                const auto one = base.u8string() + u8".1";
                const auto two = base.u8string() + u8".2";
                const std::string p1(one.begin(), one.end());
                const std::string p2(two.begin(), two.end());
                if (WriteHostFile(p1, job->unlink.part1) && WriteHostFile(p2, job->unlink.part2))
                    Logger::Info("Unlinked {} ({}): {} and {}", name, job->unlink.linker, p1, p2);
                else
                    Logger::Error("Could not write {} / {}", p1, p2);
            });
    }
}

void Application::DecrunchBytesToHost(std::vector<uint8_t> bytes, const std::string& name)
{
    if (!m_ripTools)
        return;
    struct Job
    {
        std::vector<uint8_t> bytes;
        std::vector<PackerResult> results;
        std::string error;
        bool ok = false;
    };
    auto job = std::make_shared<Job>();
    job->bytes = std::move(bytes);
    m_ripTools->Post(
        [job](RipToolRunner& r) {
            job->ok =
                r.Decrunch({job->bytes}, true, XfdAddressHeader::None, job->results, job->error);
        },
        [this, job, name] {
            const PackerResult* r = job->results.empty() ? nullptr : &job->results.front();
            if (!job->ok || !r || r->status != "decrunched") {
                m_errorMessage = "Could not decrunch " + name + ":\n" +
                                 (!job->ok                 ? job->error
                                  : r && !r->error.empty() ? r->error
                                                           : std::string("it is not crunched"));
                m_showErrorModal = true;
                return;
            }
            SaveBytesToHost(r->output, name);
        });
}

void Application::SaveBytesToHost(const std::vector<uint8_t>& bytes, const std::string& name)
{
    nfdchar_t* outPath = nullptr;
    const nfdresult_t result = NFD_SaveDialog(&outPath, nullptr, 0, nullptr, name.c_str());
    ImGui::GetIO().ClearInputKeys();
    if (result != NFD_OKAY)
        return;
    if (WriteHostFile(outPath, bytes))
        Logger::Info("Saved {} ({} bytes)", outPath, bytes.size());
    else
        Logger::Error("Could not write {}", outPath);
    NFD_FreePath(outPath);
}

void Application::PlayModuleBytes(const std::vector<uint8_t>& bytes, const std::string& name)
{
    auto module = std::make_unique<AudioModule>();
    module->SetSampleRate(m_audioEngine.GetSampleRate());
    if (!module->Load(bytes, name)) {
        m_errorMessage = "Could not play " + name + "\n\nThe module format may not be supported.";
        m_showErrorModal = true;
        return;
    }
    auto player = std::make_unique<ui::AudioPlayer>(&m_audioEngine);
    player->SetTitle("Audio Player - " + name);
    player->SetModule(std::move(module));
    player->Open();
    m_looseAudioPlayers.push_back(std::move(player));
}

// ---- the Music & Packers window --------------------------------------------------------------

void Application::StartRipScan(const ui::RipScanView::ScanRequest& req)
{
    if (req.source == ui::RipScanView::Source::Memory) {
        if (!m_memorySearcher)
            return;
        auto bytes = m_memorySearcher->ReadBytes(req.start, req.end - req.start);
        if (bytes.empty()) {
            m_ripScanView->ScanFinished(req.source, "memory", req.start, {},
                                        "Nothing to read there - is the machine running?");
            return;
        }
        ScanBytesForRips(req.source, fmt::format("${:06X}-${:06X}", req.start, req.end), req.start,
                         std::move(bytes));
        return;
    }
    auto* doc = m_activeDocument;
    auto image = ReadDocumentImage(doc);
    if (image.empty()) {
        m_ripScanView->ScanFinished(req.source, "the image", 0, {}, "No disk image is open");
        return;
    }
    ScanBytesForRips(req.source,
                     doc->fileListView ? doc->fileListView->GetRoot().name : "the image", 0,
                     std::move(image));
}

void Application::ScanBytesForRips(ui::RipScanView::Source source, const std::string& what,
                                   uint32_t base, std::vector<uint8_t> bytes)
{
    if (!m_ripTools)
        return;
    struct Job
    {
        std::vector<uint8_t> bytes;
        std::vector<RipFinding> findings;
        std::string error;
        bool ok = false;
    };
    auto job = std::make_shared<Job>();
    job->bytes = std::move(bytes);
    m_ripScanView->ScanStarted(source, what);
    m_ripTools->Post(
        [job](RipToolRunner& r) { job->ok = r.Scan(job->bytes, {}, job->findings, job->error); },
        [this, job, source, what, base] {
            m_ripScanView->ScanFinished(source, what, base, std::move(job->findings),
                                        job->ok ? std::string() : job->error);
        });
}

// ---- the console -----------------------------------------------------------------------------

ArRipHost Application::MakeArRipHost()
{
    ArRipHost host;
    host.service = [this]() { return m_ripTools.get(); };
    host.listDisk = [this](ArDiskListing& out, std::string& error) {
        auto* doc = m_activeDocument;
        if (!doc || !doc->fileListView) {
            error = "No disk document is open";
            return false;
        }
        const auto& root = doc->fileListView->GetRoot();
        // an image's tree is rooted at "Root": the volume's own name reads better
        out.volume = doc->kind != DocumentKind::HostDirectory && doc->volume.IsMounted()
                         ? doc->volume.GetDiskInfo().name
                         : root.name;
        ListTree(root, std::string(), 0, out);
        out.waiting = doc->packers.pending.size();
        out.packersKnown = m_xfdUsable && m_userPrefs.Get().identifyPackers;
        if (doc->packers.identifying)
            out.waiting = std::max<size_t>(out.waiting, 1);
        return true;
    };
    host.readDiskFile = [this](const std::string& path, std::vector<uint8_t>& out,
                               std::string& error) {
        auto* doc = m_activeDocument;
        if (!doc || !doc->fileListView) {
            error = "No disk document is open";
            return false;
        }
        const auto* node = FindNodeByPath(doc->fileListView->GetRoot(), path);
        if (!node || node->isDir) {
            error = node ? "'" + path + "' is a directory" : "No file '" + path + "' on the disk";
            return false;
        }
        out = ReadDocumentFile(doc, static_cast<uint32_t>(node->startSector));
        if (out.empty() && node->size > 0) {
            error = "Could not read '" + path + "'";
            return false;
        }
        return true;
    };
    host.readDiskImage = [this](std::vector<uint8_t>& out, std::string& error) {
        out = ReadDocumentImage(m_activeDocument);
        if (out.empty())
            error = "No disk image is open";
        return !out.empty();
    };
    host.replaceDiskFile = [this](const std::string& path, const std::vector<uint8_t>& data,
                                  std::string& error) {
        auto* doc = m_activeDocument;
        if (!doc || !doc->fileListView) {
            error = "No disk document is open";
            return false;
        }
        const auto* node = FindNodeByPath(doc->fileListView->GetRoot(), path);
        if (!node || node->isDir) {
            error = "No file '" + path + "' on the disk";
            return false;
        }
        return ReplaceDocumentFile(doc, static_cast<uint32_t>(node->startSector), data, error);
    };
    host.playModule = [this](const std::vector<uint8_t>& bytes, const std::string& name) {
        PlayModuleBytes(bytes, name);
    };
    host.showRips = [this](bool memory, const std::string& what, uint32_t base,
                           const std::vector<RipFinding>& findings) {
        if (!m_ripScanView)
            return;
        m_ripScanView->ScanFinished(memory ? ui::RipScanView::Source::Memory
                                           : ui::RipScanView::Source::File,
                                    what, base, findings, std::string());
    };
    return host;
}

} // namespace core
} // namespace adm

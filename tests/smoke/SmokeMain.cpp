// peekaboo_smoke — records, replays and verifies scenario files headlessly.
//
// The regression harness for the emulator itself: a scenario is a machine, a starting
// point, an input stream and a table of what every frame looked like and sounded like.
// `verify` replays one and reports the first frame that no longer matches.
//
// Built like emulator_validation_tests: no OpenGL, muted audio
// device, no window - both digest taps live in the host-side libretro callbacks precisely
// so that works.

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "core/AmigaEmulator.h"
#include "core/FrameDigest.h"
#include "core/GuestDebug.h"
#include "core/MD5.h"
#include "core/ScenarioFile.h"
#include "core/ScenarioRunner.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {

using namespace adm::core;

std::string Argument(int argc, char** argv, const std::string& name, const std::string& fallback)
{
    for (int i = 1; i + 1 < argc; ++i)
        if (argv[i] == name)
            return argv[i + 1];
    return fallback;
}

bool HasFlag(int argc, char** argv, const std::string& name)
{
    for (int i = 1; i < argc; ++i)
        if (argv[i] == name)
            return true;
    return false;
}

uint64_t ArgumentU64(int argc, char** argv, const std::string& name, uint64_t fallback)
{
    const std::string text = Argument(argc, argv, name, "");
    if (text.empty())
        return fallback;
    try {
        return std::stoull(text);
    } catch (const std::exception&) {
        return fallback;
    }
}

void Usage()
{
    std::cout << R"(peekaboo_smoke — scenario record/replay and emulator smoke testing

  peekaboo_smoke <verb> <scenario.pkscn> [options]

Verbs
  info       Print a scenario's manifest. Needs no core.
  create     Make a cold-boot scenario with --frames frames of no input, from --adf.
  replay     Replay and print the digests observed. Does not compare.
  bless      Replay and write the observed digests into the scenario as its goldens.
  verify     Replay and compare against the goldens. The CTest entry point.
  selfcheck  Replay twice in one process and compare the runs against each other.
             Answers "is this scenario deterministic at all" with no goldens involved.

Options
  --core <path>          PuAE core (default: the bundled one)
  --system-dir <dir>     Kickstart / system files            (default: emulation)
  --adf <path>           Media to mount in DF0 (create, and any verb whose scenario
                         is cold-boot)
  --artifacts <dir>      Where a failure writes its PNGs     (default: smoke-artifacts)
  --frames <n>           create: how many frames to record   (default: 300)
  --model <id>           Machine preset id (A500, A1200, ...)  (default: A500)
  --video <PAL|NTSC>     Video standard                      (default: PAL)
  --notes <text>         create: manifest note
  --ram-interval <n>     Sample a RAM digest every n frames. 0 = off (default: 0)
  --dump-ram <dir>       With --ram-interval: also write each sample's RAM into <dir>,
                         one file per region (ram-<frame>-<address>.bin), to compare
                         byte for byte with another run's
  --keyframe-interval <n>  Capture a thumbnail every n frames (default: 50)
  --ignore-rows START,END[,START,END...]
                         Leave these pixel rows out of the video digest (zero-based,
                         inclusive; "none" clears). Kept in the scenario by create and
                         bless; replay and selfcheck use it for that run only; verify
                         always uses the scenario's own.
  --ignore-columns START,END[,START,END...]
                         The same for pixel columns. (--smoke-ignore-rows and
                         --smoke-ignore-columns, ENGINE9000's spellings, also work.)
  --on-present           Compare only the pictures the program marks as complete by
                         writing to $FC002C, in order - ENGINE9000's cooperative mode, which
                         passes a change that moves the timing but not the output. Audio
                         and RAM are not compared. (--smoke-on-present also works.)
  --start-on-write       With --on-present: count nothing until the program writes nonzero
                         to $FC0028; a zero write pauses again. (--smoke-start-on-write.)
  --frame-timing FILE    Time the program's checkpoint phases while it has written nonzero
                         to $FC0028, and write ENGINE9000's CSV records (colour clocks) to
                         FILE after the run (replay, bless, verify).
  --debug-arg VALUE      A value the program reads at $B7E900, the next at $B7E904, up to
                         ten (decimal, 0x or $ hex).
                         These three are kept in the scenario by create and bless; replay
                         and selfcheck use them for that run only; verify always uses the
                         scenario's own.
  --quiet                Only print the verdict
)";
}

// --ignore-rows / --ignore-columns (or ENGINE9000's --smoke-ignore-*). `rowsGiven` and
// `columnsGiven` say which appeared at all: an axis not passed keeps what the scenario has,
// and "passed as none" clears it.
bool ExclusionArguments(int argc, char** argv, adm::core::DigestExclusions& out, bool& rowsGiven,
                        bool& columnsGiven, std::string& error)
{
    rowsGiven = columnsGiven = false;
    struct Axis
    {
        const char* name;
        const char* alias;
        std::vector<adm::core::DigestExclusions::Span>* spans;
        bool* given;
    };
    const Axis axes[] = {
        {"--ignore-rows", "--smoke-ignore-rows", &out.rows, &rowsGiven},
        {"--ignore-columns", "--smoke-ignore-columns", &out.columns, &columnsGiven}};
    for (const auto& axis : axes) {
        for (const char* flag : {axis.name, axis.alias}) {
            if (!HasFlag(argc, argv, flag))
                continue;
            const std::string text = Argument(argc, argv, flag, "\x01");
            if (text == "\x01") {
                error = std::string(flag) + " needs START,END";
                return false;
            }
            std::string why;
            if (!adm::core::DigestExclusions::ParseSpans(text, *axis.spans, why)) {
                error = std::string(flag) + ": " + why;
                return false;
            }
            *axis.given = true;
        }
    }
    return true;
}

std::vector<uint8_t> ReadFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)),
                                std::istreambuf_iterator<char>());
}

std::string Upper(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return text;
}

// Model ids are spelled "A500" / "A1200OG" in the table. Matched case-insensitively so a
// command line reading --model a500 does the obvious thing rather than failing on the shift
// key.
adm::AmigaModel ModelFromId(const std::string& id, bool& found)
{
    const std::string want = Upper(id);
    for (const auto& info : adm::GetAllAmigaModels())
        if (want == Upper(info.id)) {
            found = true;
            return info.model;
        }
    found = false;
    return adm::AmigaModel::A500;
}

struct MachineOptions
{
    std::filesystem::path corePath;
    std::filesystem::path systemDir;
    std::filesystem::path adfPath;
    std::string modelId;
    std::string videoStandard;
    // What the scenario had in each port, and its analog stick mouse.
    PortDevice portDevices[2] = {PortDevice::Default, PortDevice::Default};
    AnalogMouseConfig analogMouse;
};

// Builds the machine a scenario expects and mounts its media. The emulator is heap
// allocated deliberately: the class is several megabytes and a stack local is a stack
// overflow waiting for a smaller default stack than this one.
// FNV-1a over a file's bytes, as hex: which core DLL a bless ran on.
std::string HashFileHex(const std::filesystem::path& path)
{
    const std::vector<uint8_t> bytes = ReadFile(path);
    if (bytes.empty())
        return {};
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx",
                  static_cast<unsigned long long>(adm::core::Fnv1a64(bytes.data(), bytes.size())));
    return buf;
}

// Leaves the freed host heap full of a pattern, so a machine built next that maps uncleared
// memory into the Amiga would boot with different RAM than the one before it.
void DirtyTheHeap()
{
    std::vector<void*> blocks;
    for (size_t size = 16; size <= (size_t{4} << 20); size = size * 3 / 2 + 8) {
        for (int n = 0; n < 8; ++n) {
            if (void* p = std::malloc(size)) {
                std::memset(p, 0xA5, size);
                blocks.push_back(p);
            }
        }
    }
    for (void* p : blocks)
        std::free(p);
}

std::unique_ptr<adm::AmigaEmulator> BuildMachine(const MachineOptions& options, std::string& error)
{
    bool modelFound = false;
    const adm::AmigaModel model = ModelFromId(options.modelId, modelFound);
    if (!modelFound) {
        error = "unknown model id \"" + options.modelId + "\"";
        return nullptr;
    }

    auto emu = std::make_unique<adm::AmigaEmulator>();
    // Silence the host playback device. LoadADF() below calls InitAudio(), which opens a
    // real miniaudio device and plays the run out of the machine's speakers - a 5000-frame
    // demo scenario is 100 seconds of music every time the suite runs. Muting cannot move a
    // golden: the audio digest is taken in WriteAudioSamples(), upstream of the ring buffer
    // and the device, and is deliberately outside every audio-device guard so a headless run
    // still produces it.
    emu->SetMuted(true);
    emu->SetSystemDirectory(std::filesystem::absolute(options.systemDir).string());
    emu->SelectModelPreset(model);
    emu->SetUserVariable("puae_video_standard", options.videoStandard);
    // The drive clicks are the host's choice of volume, not the machine's output: the goldens are
    // of Paula alone.
    emu->SetUserVariable("puae_floppy_sound", "100"); // an attenuation: 100 is silence
    // Plugged in before anything loads, as a recording machine had them: the core is told after
    // every load, and the analog stick mouse is a core option it reads at the start.
    {
        InputConfig input = emu->GetInputConfig();
        input.portDevices[0] = options.portDevices[0];
        input.portDevices[1] = options.portDevices[1];
        input.analogMouse = options.analogMouse;
        emu->SetInputConfig(input);
    }

    const std::string corePath = std::filesystem::absolute(options.corePath).string();
    // LoadCore only null-checks the libretro entry points, while the adm_* exports are
    // dereferenced unconditionally per frame - so preflight the whole set and say which
    // build this is rather than crashing on a null later.
    if (!adm::AmigaEmulator::VerifyCore(corePath, error))
        return nullptr;
    if (!emu->LoadCore(corePath)) {
        error = "failed to load the PuAE core: " + corePath;
        return nullptr;
    }

    const std::vector<uint8_t> media = ReadFile(options.adfPath);
    if (media.empty()) {
        error = "cannot read media: " + options.adfPath.string();
        return nullptr;
    }
    const std::string ext = options.adfPath.extension().string().empty()
                                ? "adf"
                                : options.adfPath.extension().string().substr(1);
    if (!emu->LoadADF(media, ext)) {
        error = "the core refused the media: " + options.adfPath.string();
        return nullptr;
    }

    // None of this is part of a scenario and all of it costs time per frame.
    emu->SetCpuTraceEnabled(false);
    emu->SetDebugDma(0);
    return emu;
}

std::vector<ScenarioMedia> DescribeMedia(const std::filesystem::path& adfPath)
{
    const std::vector<uint8_t> bytes = ReadFile(adfPath);
    if (bytes.empty())
        return {};
    ScenarioMedia item;
    item.drive = 0;
    item.name = adfPath.filename().string();
    item.size = bytes.size();
    item.md5 = MD5::Compute(bytes);
    return {item};
}

void PrintManifest(const ScenarioFile& scn)
{
    const ScenarioManifest& m = scn.manifest;
    std::cout << "  frames        " << m.frameCount << "\n"
              << "  seed          " << (m.coldBoot ? "cold boot" : "save state")
              << (scn.seedState.empty() ? ""
                                        : " (" + std::to_string(scn.seedState.size()) + " bytes)")
              << "\n"
              << "  model         " << m.model << " " << m.videoStandard << " " << m.videoResolution
              << "\n"
              << "  core          " << m.coreVersion << "\n";
    if (!m.blessedCore.empty())
        std::cout << "  blessed on    " << m.blessedCore << " (DLL " << m.blessedCoreHash << ")\n";
    std::cout << "  created       " << m.created << "\n";
    if (!m.appCommit.empty())
        std::cout << "  app           " << m.appCommit << "\n";
    for (const auto& item : m.media)
        std::cout << "  DF" << item.drive << "           " << item.name << "  " << item.size
                  << " bytes  md5 " << item.md5 << "\n";
    std::cout << "  goldens       "
              << (scn.golden.Empty()
                      ? std::string("none - run bless")
                      : std::to_string(scn.golden.frames.size()) + " frames, " +
                            std::to_string(scn.golden.ram.size()) + " RAM samples, " +
                            std::to_string(scn.golden.keyframes.size()) + " keyframes")
              << "\n";
    if (!m.exclusions.Empty())
        std::cout << "  ignoring      " << m.exclusions.Describe() << "\n";
    if (m.presentMarkers)
        std::cout << "  compares      the presented pictures (" << scn.golden.presents.size()
                  << " blessed)" << (m.startOnWrite ? ", from the program's first start write" : "")
                  << "\n";
    if (!m.debugArgs.empty()) {
        std::cout << "  debug args   ";
        for (uint32_t v : m.debugArgs) {
            char hex[16];
            std::snprintf(hex, sizeof(hex), " $%08X", v);
            std::cout << hex;
        }
        std::cout << "\n";
    }
    if (m.portDevices[0] != PortDevice::Default || m.portDevices[1] != PortDevice::Default)
        std::cout << "  ports         0: " << PortDeviceName(m.portDevices[0])
                  << ", 1: " << PortDeviceName(m.portDevices[1]) << "\n";
    if (m.analogMouse.stick != AnalogMouseStick::Off)
        std::cout << "  analog mouse  " << AnalogMouseStickName(m.analogMouse.stick) << " stick\n";
    if (!m.notes.empty())
        std::cout << "  notes         " << m.notes << "\n";
}

bool WriteArtifact(const std::filesystem::path& dir, const std::string& name,
                   const std::vector<uint8_t>& bytes)
{
    if (bytes.empty())
        return false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream file(dir / name, std::ios::binary | std::ios::trunc);
    if (!file)
        return false;
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

std::string FrameTag(uint64_t frame)
{
    std::string digits = std::to_string(frame);
    return std::string(digits.size() < 6 ? 6 - digits.size() : 0, '0') + digits;
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    // A crash dialog in CI is a hang, not a failure.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    if (argc < 2 || HasFlag(argc, argv, "--help") || HasFlag(argc, argv, "-h")) {
        Usage();
        return argc < 2 ? 2 : 0;
    }

    const std::string verb = argv[1];
    if (argc < 3) {
        std::cerr << "error: " << verb << " needs a scenario path\n";
        return 2;
    }
    const std::filesystem::path scenarioPath = argv[2];
    const bool quiet = HasFlag(argc, argv, "--quiet");

    MachineOptions machine;
    machine.corePath = Argument(argc, argv, "--core", adm::AmigaEmulator::GetDefaultCorePath());
    machine.systemDir = Argument(argc, argv, "--system-dir", "emulation");
    machine.adfPath = Argument(argc, argv, "--adf", "");
    machine.modelId = Argument(argc, argv, "--model", "A500");
    machine.videoStandard = Argument(argc, argv, "--video", "PAL");

    const std::filesystem::path artifacts = Argument(argc, argv, "--artifacts", "smoke-artifacts");

    ScenarioPlayer::Options playOptions;
    playOptions.present = false;
    playOptions.ramInterval = ArgumentU64(argc, argv, "--ram-interval", 0);
    playOptions.ramDumpDir = Argument(argc, argv, "--dump-ram", "");
    playOptions.keyframeInterval =
        ArgumentU64(argc, argv, "--keyframe-interval", ScenarioFile::kDefaultKeyframeInterval);

    std::string error;

    bool rowsGiven = false;
    bool columnsGiven = false;
    adm::core::DigestExclusions exclusions;
    if (!ExclusionArguments(argc, argv, exclusions, rowsGiven, columnsGiven, error)) {
        std::cerr << "error: " << error << "\n";
        return 2;
    }
    const bool onPresent =
        HasFlag(argc, argv, "--on-present") || HasFlag(argc, argv, "--smoke-on-present");
    const bool startOnWrite =
        HasFlag(argc, argv, "--start-on-write") || HasFlag(argc, argv, "--smoke-start-on-write");
    std::vector<uint32_t> debugArgs;
    bool debugArgsGiven = false;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) != "--debug-arg")
            continue;
        const auto value = ParseGuestDebugArg(argv[++i]);
        if (!value || debugArgs.size() >= static_cast<size_t>(kGuestDebugArgCount)) {
            std::cerr << "error: --debug-arg takes up to " << kGuestDebugArgCount
                      << " 32-bit integers\n";
            return 2;
        }
        debugArgs.push_back(*value);
        debugArgsGiven = true;
    }

    // ---- create: a cold-boot scenario of N frames with no input -------------------
    if (verb == "create") {
        const uint64_t frames = ArgumentU64(argc, argv, "--frames", 300);
        if (machine.adfPath.empty()) {
            std::cerr << "error: create needs --adf\n";
            return 2;
        }
        auto emu = BuildMachine(machine, error);
        if (!emu) {
            std::cerr << "error: " << error << "\n";
            return 3;
        }

        ScenarioFile scn;
        scn.manifest.created.clear();
        scn.manifest.coreVersion = emu->GetCoreVersion();
        scn.manifest.model = machine.modelId;
        scn.manifest.videoStandard = machine.videoStandard;
        scn.manifest.videoResolution = "Hires";
        scn.manifest.coldBoot = true;
        scn.manifest.notes = Argument(argc, argv, "--notes", "");
        scn.manifest.media = DescribeMedia(machine.adfPath);
        scn.manifest.userVariables = {{"puae_video_standard", machine.videoStandard}};
        scn.manifest.exclusions = exclusions;
        scn.manifest.presentMarkers = onPresent;
        scn.manifest.startOnWrite = startOnWrite;
        scn.manifest.debugArgs = debugArgs;
        // A cold-boot scenario with nobody at the keyboard: the frames are what the machine
        // does on its own, which is exactly what a boot regression looks like.
        scn.input.assign(static_cast<size_t>(frames), FrameInput{});
        // Fill in the fields DescribeMachine would have set had a machine recorded this.
        {
            ScenarioRecorder probe;
            ScenarioRecorder::Options opts;
            opts.coldBoot = true;
            std::string probeError;
            if (probe.Start(*emu, opts, probeError)) {
                scn.manifest.videoResolution = probe.Manifest().videoResolution;
                scn.manifest.created = probe.Manifest().created;
                probe.Abandon();
            }
        }

        // Serialize writes the count from the input stream; keep the in-memory manifest in
        // step so what is printed below is what was saved.
        scn.manifest.frameCount = scn.input.size();
        if (!scn.Save(scenarioPath, error)) {
            std::cerr << "error: " << error << "\n";
            return 3;
        }
        std::cout << "created " << scenarioPath.string() << "\n";
        PrintManifest(scn);
        std::cout << "next: bless it, then verify it\n";
        return 0;
    }

    // ---- everything else loads the scenario first ---------------------------------
    ScenarioFile scn;
    if (!scn.Load(scenarioPath, error)) {
        std::cerr << "error: " << error << "\n";
        return 2;
    }

    if (verb == "info") {
        std::cout << scenarioPath.string() << "\n";
        PrintManifest(scn);
        return 0;
    }

    if (verb != "replay" && verb != "bless" && verb != "verify" && verb != "selfcheck") {
        std::cerr << "error: unknown verb \"" << verb << "\"\n";
        Usage();
        return 2;
    }

    // The goldens were blessed with the scenario's exclusions folded into every digest, so
    // verify cannot take others; bless stores new ones, replay and selfcheck try them out.
    {
        adm::core::DigestExclusions wanted = scn.manifest.exclusions;
        if (rowsGiven)
            wanted.rows = exclusions.rows;
        if (columnsGiven)
            wanted.columns = exclusions.columns;
        if (verb == "verify" && !(wanted == scn.manifest.exclusions)) {
            std::cerr << "error: verify uses the exclusions the goldens were blessed with ("
                      << scn.manifest.exclusions.Describe() << "); bless again to change them\n";
            return 2;
        }
        scn.manifest.exclusions = wanted;
    }
    if (!quiet && !scn.manifest.exclusions.Empty())
        std::cout << "ignoring " << scn.manifest.exclusions.Describe() << "\n";

    // Present mode, start-on-write and the guest arguments, the same way.
    {
        const bool wantPresent = scn.manifest.presentMarkers || onPresent;
        const bool wantStart = scn.manifest.startOnWrite || startOnWrite;
        const std::vector<uint32_t> wantArgs = debugArgsGiven ? debugArgs : scn.manifest.debugArgs;
        if (verb == "verify" &&
            (wantPresent != scn.manifest.presentMarkers || wantStart != scn.manifest.startOnWrite ||
             wantArgs != scn.manifest.debugArgs)) {
            std::cerr << "error: verify runs the scenario the way it was blessed (present mode, "
                         "start-on-write, debug arguments); bless again to change that\n";
            return 2;
        }
        scn.manifest.presentMarkers = wantPresent;
        scn.manifest.startOnWrite = wantStart;
        scn.manifest.debugArgs = wantArgs;
    }
    const bool presentMode = scn.manifest.presentMarkers;
    if (!quiet && presentMode)
        std::cout << "comparing the pictures the program presents"
                  << (scn.manifest.startOnWrite ? ", from its first start write" : "") << "\n";

    // A cold-boot scenario has to be told what to boot; a seeded one carries its machine.
    if (machine.adfPath.empty() && !scn.manifest.media.empty())
        machine.adfPath = scn.manifest.media.front().name;
    if (!scn.manifest.model.empty())
        machine.modelId = scn.manifest.model;
    if (!scn.manifest.videoStandard.empty())
        machine.videoStandard = scn.manifest.videoStandard;
    machine.portDevices[0] = scn.manifest.portDevices[0];
    machine.portDevices[1] = scn.manifest.portDevices[1];
    machine.analogMouse = scn.manifest.analogMouse;

    if (machine.adfPath.empty()) {
        std::cerr << "error: this scenario names no media; pass --adf\n";
        return 2;
    }

    auto emu = BuildMachine(machine, error);
    if (!emu) {
        std::cerr << "error: " << error << "\n";
        return 3;
    }

    // The machine that was actually built, checked against the one the scenario expects.
    {
        ScenarioManifest actual;
        actual.model = machine.modelId;
        actual.videoStandard = machine.videoStandard;
        actual.videoResolution = scn.manifest.videoResolution;
        actual.media = DescribeMedia(machine.adfPath);
        actual.portDevices[0] = emu->GetPortDevice(0);
        actual.portDevices[1] = emu->GetPortDevice(1);
        // Present mode exists to pass a changed program whose pictures did not change, so the
        // disk it is on is allowed to differ; every other mode pins the media by MD5.
        if (presentMode)
            for (auto& item : actual.media)
                for (const auto& want : scn.manifest.media)
                    if (want.drive == item.drive && !want.md5.empty() && want.md5 != item.md5) {
                        if (!quiet)
                            std::cout << "note: DF" << item.drive << " is not the disk the "
                                      << "scenario was blessed with (md5 " << item.md5
                                      << ", blessed " << want.md5 << ")\n";
                        item.md5.clear();
                    }
        std::string why;
        if (!scn.MachineMatches(actual, why)) {
            std::cerr << "error: this is not the machine the scenario was recorded on\n  " << why
                      << "\n";
            return 2;
        }
    }

    const std::string runningCore = emu->GetCoreVersion();
    if (!quiet && !scn.manifest.coreVersion.empty() && scn.manifest.coreVersion != runningCore)
        std::cout << "note: scenario recorded on core " << scn.manifest.coreVersion << ", running "
                  << runningCore << "\n";

    const auto progress = [&](uint64_t done, uint64_t total) {
        if (quiet || total == 0)
            return;
        std::cout << "\r  " << done << " / " << total << " frames" << std::flush;
        if (done == total)
            std::cout << "\n";
    };

    if (verb == "selfcheck") {
        // Two runs, one process, nothing else changed. A difference here is the scenario
        // (or the machine) being nondeterministic, and no golden table can fix that.
        const ScenarioPlayer::Result first =
            ScenarioPlayer::Replay(*emu, scn, playOptions, progress);
        if (!first.ok) {
            std::cerr << "error: " << first.error << "\n";
            return 3;
        }
        // One machine at a time. The libretro callbacks route through a single static
        // instance pointer inside AmigaEmulator, so a second live emulator steals the
        // callbacks from the first and the process dies on the way out. (Two SIMULTANEOUS
        // emulators need DuplicateCoreToTemp() to give each its own copy of the core's C
        // globals; sequential runs just need the first one gone.)
        emu.reset();

        auto second = BuildMachine(machine, error);
        if (!second) {
            std::cerr << "error: " << error << "\n";
            return 3;
        }
        const ScenarioPlayer::Result again =
            ScenarioPlayer::Replay(*second, scn, playOptions, progress);
        if (!again.ok) {
            std::cerr << "error: " << again.error << "\n";
            return 3;
        }

        ScenarioGolden asGolden;
        asGolden.frames = first.frames;
        asGolden.ram = first.ram;
        asGolden.presents = first.presents;
        const ScenarioComparison cmp = CompareToGolden(asGolden, again, presentMode);
        if (cmp.matched) {
            if (presentMode)
                std::cout << "DETERMINISTIC: two runs agree over " << again.presents.size()
                          << " presented pictures\n";
            else
                std::cout << "DETERMINISTIC: two runs agree over " << again.frames.size()
                          << " frames\n";
            return 0;
        }
        std::cout << "NONDETERMINISTIC at frame " << cmp.frame << " (" << cmp.lane << ")\n"
                  << "  run 1  " << std::hex << cmp.expected << "\n"
                  << "  run 2  " << cmp.actual << std::dec << "\n"
                  << "  video agreed through " << cmp.videoMatchedThrough << " frames\n"
                  << "\nThis scenario cannot be blessed as it stands.\n";
        return 1;
    }

    const std::string frameTimingPath = Argument(argc, argv, "--frame-timing", "");
    if (!frameTimingPath.empty())
        emu->SetFrameTimingMode(FrameTimingMode::FollowStart);
    const ScenarioPlayer::Result run = ScenarioPlayer::Replay(*emu, scn, playOptions, progress);
    if (!run.ok) {
        std::cerr << "error: " << run.error << "\n";
        return 3;
    }
    if (!frameTimingPath.empty()) {
        const std::vector<FrameTimingRecord> records = emu->TakeFrameTiming();
        std::ofstream csv(frameTimingPath, std::ios::trunc);
        csv << FrameTimingCsvHeader() << "\n";
        for (const auto& r : records)
            csv << FrameTimingCsvLine(r) << "\n";
        for (const auto& s : emu->FrameTimingSites())
            csv << FrameTimingSiteCsvLine(s) << "\n";
        if (emu->FrameTimingSitesFull())
            csv << "E9K-TIMING,site-table-full\n";
        if (!csv) {
            std::cerr << "error: cannot write " << frameTimingPath << "\n";
            return 3;
        }
        if (!quiet)
            std::cout << "frame timing: " << records.size() << " phase records to "
                      << frameTimingPath
                      << (records.empty() ? " (the program never presented while started)" : "")
                      << "\n";
    }

    if (verb == "replay") {
        std::cout << "replayed " << run.framesRun << " frames\n";
        if (presentMode || !run.presents.empty())
            std::cout << "  presented     " << run.presents.size() << " pictures\n";
        if (run.exitFrame)
            std::cout << "  exited        frame " << *run.exitFrame << " ($DEAD to $FC0024)\n";
        // The geometry the core actually delivered, and the crop the app would apply to it.
        // A digest is only as meaningful as the buffer it was taken over, so say what that
        // buffer was.
        const adm::AmigaEmulator::DisplayGeometry geo = emu->GetDisplayGeometry();
        std::cout << "  framebuffer   " << emu->GetWidth() << "x" << emu->GetHeight()
                  << "   native " << geo.fullW << "x" << geo.fullH << "   crop " << geo.cropX << ","
                  << geo.cropY << "\n";
        if (!quiet) {
            const size_t show = std::min<size_t>(run.frames.size(), 10);
            std::cout << std::hex;
            for (size_t i = 0; i < show; ++i)
                std::cout << "  frame " << std::dec << i << "  video " << std::hex
                          << run.frames[i].video << "  audio " << run.frames[i].audio << std::dec
                          << "  samples " << run.frames[i].audioSamples << "\n";
            if (run.frames.size() > show)
                std::cout << "  ... " << (run.frames.size() - show) << " more\n";
        }
        return 0;
    }

    if (verb == "bless") {
        // A golden is only worth having if the machine reproduces it. Run it again on a fresh
        // machine, with the host heap dirtied in between, and refuse rather than bless a state
        // the next run will not see.
        emu.reset();
        DirtyTheHeap();
        auto second = BuildMachine(machine, error);
        if (!second) {
            std::cerr << "error: " << error << "\n";
            return 3;
        }
        const ScenarioPlayer::Result again =
            ScenarioPlayer::Replay(*second, scn, playOptions, progress);
        if (!again.ok) {
            std::cerr << "error: " << again.error << "\n";
            return 3;
        }
        if (presentMode && run.presents.empty()) {
            std::cout << "NOT BLESSED: the program presented nothing (no write to $FC002C"
                      << (scn.manifest.startOnWrite ? " after a start write to $FC0028" : "")
                      << "), so there is nothing to compare\n";
            return 1;
        }
        ScenarioGolden asGolden;
        asGolden.frames = run.frames;
        asGolden.ram = run.ram;
        asGolden.presents = run.presents;
        if (const ScenarioComparison cmp = CompareToGolden(asGolden, again, presentMode);
            !cmp.matched) {
            std::cout << "NOT BLESSED: a second run differs at frame " << cmp.frame << " ("
                      << cmp.lane << ")\n  run 1  " << std::hex << cmp.expected << "\n  run 2  "
                      << cmp.actual << std::dec << "\n";
            return 1;
        }
        scn.manifest.blessedCore = runningCore;
        scn.manifest.blessedCoreHash = HashFileHex(std::filesystem::absolute(machine.corePath));
        scn.golden.frames = run.frames;
        scn.golden.ram = run.ram;
        scn.golden.keyframes = run.keyframes;
        scn.golden.presents = run.presents;
        if (!scn.Save(scenarioPath, error)) {
            std::cerr << "error: " << error << "\n";
            return 3;
        }
        std::cout << "blessed " << scenarioPath.string() << ": " << scn.golden.frames.size()
                  << " frames, " << scn.golden.ram.size() << " RAM samples, "
                  << scn.golden.keyframes.size() << " keyframes"
                  << (presentMode ? ", " + std::to_string(scn.golden.presents.size()) +
                                        " presented pictures"
                                  : std::string{})
                  << "\n";
        return 0;
    }

    // ---- verify --------------------------------------------------------------------
    const ScenarioComparison cmp = CompareToGolden(scn.golden, run, presentMode);
    if (cmp.matched) {
        std::cout << "OK: " << cmp.summary << "\n";
        return 0;
    }

    std::cout << "DIVERGED at frame " << cmp.frame << " of " << run.frames.size() << " ("
              << cmp.lane << ")\n";
    if (!cmp.lane.empty()) {
        std::cout << "  golden  " << std::hex << cmp.expected << "\n"
                  << "  actual  " << cmp.actual << std::dec << "\n";
    }
    std::cout << "  video matched through " << cmp.videoMatchedThrough << ", audio through "
              << cmp.audioMatchedThrough << ", " << cmp.ramSamplesChecked
              << " RAM samples checked\n";
    if (!scn.manifest.coreVersion.empty())
        std::cout << "  core recorded " << scn.manifest.coreVersion << ", running " << runningCore
                  << "\n";
    if (!scn.manifest.blessedCoreHash.empty()) {
        const std::string runningHash = HashFileHex(std::filesystem::absolute(machine.corePath));
        std::cout << "  blessed on " << scn.manifest.blessedCore << " (DLL "
                  << scn.manifest.blessedCoreHash << "), running " << runningCore << " (DLL "
                  << runningHash << ")"
                  << (runningHash == scn.manifest.blessedCoreHash ? "" : " - a different core DLL")
                  << "\n";
    }
    if (!cmp.summary.empty() && (cmp.lane.empty() || presentMode))
        std::cout << "  " << cmp.summary << "\n";

    // Artifacts: what it looks like now, and the nearest blessed picture to compare it
    // against. The golden is the nearest keyframe rather than this exact frame - storing a
    // PNG per frame is not worth it, and the pair is enough to see what happened.
    const std::filesystem::path outDir = artifacts / scenarioPath.stem();
    for (auto it = run.keyframes.rbegin(); it != run.keyframes.rend(); ++it) {
        if (it->frame > cmp.frame)
            continue;
        if (WriteArtifact(outDir, "frame-" + FrameTag(it->frame) + "-actual.png", it->png))
            std::cout << "  artifact: "
                      << (outDir / ("frame-" + FrameTag(it->frame) + "-actual.png")).string()
                      << "\n";
        break;
    }
    if (const ScenarioKeyframe* golden = scn.golden.NearestKeyframe(cmp.frame)) {
        if (WriteArtifact(outDir, "frame-" + FrameTag(golden->frame) + "-golden.png", golden->png))
            std::cout << "  artifact: "
                      << (outDir / ("frame-" + FrameTag(golden->frame) + "-golden.png")).string()
                      << "\n";
    }

    return 1;
}

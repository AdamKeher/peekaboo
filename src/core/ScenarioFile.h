#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "FrameDigest.h"
#include "FrameInput.h"
#include "InputConfig.h"

namespace adm::core {

// One piece of media the scenario expects to find mounted. Identity is the content MD5, in
// the spelling DiskIdentifier already produces: a replay against different media cannot
// mean anything, so it is refused rather than run and reported.
struct ScenarioMedia
{
    unsigned drive = 0;
    std::string name;
    uint64_t size = 0;
    std::string md5;
};

// Everything needed to decide whether replaying this scenario means anything, and to
// reproduce the machine it was recorded on.
struct ScenarioManifest
{
    std::string created;         // ISO-8601 UTC
    std::string coreVersion;     // adm_get_version() at record time
    std::string appCommit;       // short git hash, best effort, may be empty
    std::string model;           // model preset id, e.g. "a500"
    std::string videoStandard;   // "PAL" / "NTSC"
    std::string videoResolution; // "Lores" / "Hires" / "SuperHires"
    std::map<std::string, std::string> userVariables;
    std::vector<ScenarioMedia> media;
    uint64_t frameCount = 0;
    bool coldBoot = true; // false = the SEED chunk carries a save state
    std::string notes;
    // The core the goldens were last blessed on, and a hash of its DLL's bytes. The version
    // alone cannot tell two builds apart: on 13 Nov 2026 a bless on "1.102.0" captured RAM
    // digests that no build since has reproduced, while every later build matched the
    // September goldens. Empty in a file blessed before these existed.
    std::string blessedCore;
    std::string blessedCoreHash;
    // Rows and columns left out of every video digest, goldens and replays alike. Changing
    // them means blessing again: the spans are folded into the digests.
    DigestExclusions exclusions;
    // ENGINE9000's cooperative smoke mode: compare only the pictures the program marks as
    // complete through its present register ($FC002C), in order, not every frame - so a
    // change that moves the timing but not the output still passes. Audio and RAM are not
    // compared in this mode.
    bool presentMarkers = false;
    // Present mode starts paused, until the program writes nonzero to $FC0028.
    bool startOnWrite = false;
    // What the program reads at $B7E900 + n*4 (its guest debug arguments) during the replay.
    std::vector<uint32_t> debugArgs;
    // What was plugged into each Amiga port, and the analog stick mouse, while it was recorded:
    // the frames' analog and light pen input mean nothing to a machine set up otherwise. In
    // configure_input's spelling; left out of the JSON while all default, and default in a file
    // written before they were recorded.
    PortDevice portDevices[2] = {PortDevice::Default, PortDevice::Default};
    AnalogMouseConfig analogMouse;
};

// What one frame is expected to look like. `audioSamples` is kept out of the audio hash on
// purpose: a fault that changes how many samples a frame produces - one write to $DFF02A
// halves PuAE's rate permanently - is worth reporting as itself rather than as an opaque
// digest mismatch.
struct ScenarioFrameDigest
{
    uint64_t video = 0;
    uint64_t audio = 0;
    uint32_t audioSamples = 0;

    bool operator==(const ScenarioFrameDigest&) const = default;
};

struct ScenarioRamDigest
{
    uint64_t frame = 0;
    uint64_t digest = 0;
};

// A PNG of the frame as it looked when the scenario was blessed. Sparse - one every N
// frames - because the point is to give a divergence somewhere to be looked at, not to
// store a film.
// A picture the program marked as complete (present mode): the frame it appeared in, and
// that frame's video digest.
struct ScenarioPresent
{
    uint64_t frame = 0;
    uint64_t video = 0;
    bool operator==(const ScenarioPresent&) const = default;
};

struct ScenarioKeyframe
{
    uint64_t frame = 0;
    std::vector<uint8_t> png;
};

struct ScenarioGolden
{
    std::vector<ScenarioFrameDigest> frames;
    std::vector<ScenarioRamDigest> ram;
    std::vector<ScenarioKeyframe> keyframes;
    // Present mode's pictures, in the order the program marked them. Stored in a chunk of
    // its own (PRES), so an older reader skips it.
    std::vector<ScenarioPresent> presents;
    bool Empty() const { return frames.empty(); }
    // The blessed PNG nearest to (at or before) `frame`, or nullptr when there is none.
    const ScenarioKeyframe* NearestKeyframe(uint64_t frame) const;
};

/**
 * @brief A recorded session: the machine it ran on, where it started, what was pressed, and
 *        optionally what it is expected to look like.
 *
 * Chunked so the golden table can be written by a second pass over a file that already
 * exists, and so a reader that does not care about goldens can skip them:
 *
 *   'P' 'K' 'S' 'C' | uint32 version | { char tag[4], uint64 length, bytes } ...
 *
 * MANI (JSON manifest, required), SEED (save state, absent = cold boot), INPT (frameCount x
 * FrameInput in FrameInputCodec's layout of the file's version), GOLD (the digest table), PRES
 * (present mode's pictures). Unknown chunks are skipped, so a newer writer's chunk does not stop
 * a file loading. The version is the INPT records' (1: no analog sticks or light pen, 2: with
 * them), and every version from kOldestVersion up is read.
 *
 * Input is indexed BY POSITION, not by frame number. Frame numbers are not dense - a frame
 * the machine never completed leaves a hole, a mid-frame breakpoint stop being the usual
 * cause - and indexing by number would silently desynchronise a replay one frame in.
 */
class ScenarioFile
{
public:
    static constexpr uint32_t kVersion = 2;
    static constexpr uint32_t kOldestVersion = 1;
    // Keyframe PNGs and RAM digests are sampled this often unless told otherwise.
    static constexpr uint64_t kDefaultKeyframeInterval = 50;

    ScenarioManifest manifest;
    std::vector<uint8_t> seedState; // empty = cold boot
    std::vector<FrameInput> input;
    ScenarioGolden golden;

    std::vector<uint8_t> Serialize() const;
    // Replaces everything held. On failure `error` says what was wrong and the object is
    // left empty rather than half-parsed.
    bool Deserialize(const uint8_t* data, size_t size, std::string& error);

    bool Load(const std::filesystem::path& path, std::string& error);
    bool Save(const std::filesystem::path& path, std::string& error) const;

    void Clear();

    // Whether `other`'s machine could produce this scenario's frames at all: same model,
    // video standard and resolution, the same media in the same drives, and the same device in
    // each port. The core version is deliberately NOT part of this - a digest mismatch after a
    // core rebuild is the finding, not an error. Nor is the analog stick mouse: a scenario
    // whose sticks never moved replays the same under any setting of it.
    bool MachineMatches(const ScenarioManifest& other, std::string& why) const;
};

} // namespace adm::core

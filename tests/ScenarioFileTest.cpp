#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>

#include "core/FrameInputCodec.h"
#include "core/ScenarioFile.h"
#include "core/ScenarioRunner.h"

using namespace adm::core;

namespace {

FrameInput MakeInput(uint16_t seed)
{
    FrameInput in;
    in.joypad[0] = seed;
    in.joypad[1] = static_cast<uint16_t>(seed ^ 0xAAAA);
    in.mouseDeltaX = static_cast<int16_t>(-static_cast<int>(seed % 97));
    in.mouseDeltaY = static_cast<int16_t>(seed % 41);
    in.mouseButtons = static_cast<uint8_t>(seed & 0x07);
    in.keysDown = {static_cast<uint16_t>(seed % 13), static_cast<uint16_t>(seed % 29 + 40)};
    in.keyEvents.push_back({static_cast<uint16_t>(seed % 7), (seed & 1) != 0});
    in.keyEvents.push_back({static_cast<uint16_t>(seed % 11), (seed & 2) != 0});
    return in;
}

// MakeInput plus both ports' sticks and a light pen.
FrameInput MakePortInput(uint16_t seed)
{
    FrameInput in = MakeInput(seed);
    for (int port = 0; port < FrameInput::kAnalogPorts; ++port)
        for (int axis = 0; axis < FrameInput::kAnalogAxes; ++axis)
            in.analog[port][axis] =
                static_cast<int16_t>((seed * 131 + port * 4 + axis) % 65535 - 32767);
    in.pen = FrameInput::Pen{(seed % 100) / 99.0, 0.25 + (seed % 7) / 13.0, (seed & 4) == 0,
                             (seed & 8) != 0};
    return in;
}

// Version 1 of the record, written out by hand from the layout FrameInputCodec.h documents -
// not through WriteFrameInput, which only writes the current version.
void WriteVersion1(std::vector<uint8_t>& out, const FrameInput& in)
{
    auto put16 = [&out](uint16_t v) {
        out.push_back(static_cast<uint8_t>(v));
        out.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto put32 = [&](uint32_t v) {
        put16(static_cast<uint16_t>(v));
        put16(static_cast<uint16_t>(v >> 16));
    };
    put16(in.joypad[0]);
    put16(in.joypad[1]);
    put16(static_cast<uint16_t>(in.mouseDeltaX));
    put16(static_cast<uint16_t>(in.mouseDeltaY));
    out.push_back(in.mouseButtons);
    put32(static_cast<uint32_t>(in.keysDown.size()));
    for (uint16_t k : in.keysDown)
        put16(k);
    put32(static_cast<uint32_t>(in.keyEvents.size()));
    for (const auto& ev : in.keyEvents) {
        put16(ev.key);
        out.push_back(ev.down ? 1 : 0);
    }
}

void PutChunk(std::vector<uint8_t>& out, const char* tag, const std::vector<uint8_t>& body)
{
    out.insert(out.end(), tag, tag + 4);
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<uint8_t>(uint64_t(body.size()) >> (8 * i)));
    out.insert(out.end(), body.begin(), body.end());
}

std::filesystem::path SourceRoot()
{
    for (auto dir = std::filesystem::current_path(); !dir.empty(); dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / "tests" / "smoke" / "fixtures" / "boot-a500-pal.pkscn"))
            return dir;
        if (dir == dir.parent_path())
            break;
    }
    return {};
}

bool SameInput(const FrameInput& a, const FrameInput& b)
{
    if (a.joypad[0] != b.joypad[0] || a.joypad[1] != b.joypad[1])
        return false;
    if (a.mouseDeltaX != b.mouseDeltaX || a.mouseDeltaY != b.mouseDeltaY)
        return false;
    if (a.mouseButtons != b.mouseButtons)
        return false;
    if (a.keysDown != b.keysDown)
        return false;
    if (a.keyEvents.size() != b.keyEvents.size())
        return false;
    for (size_t i = 0; i < a.keyEvents.size(); ++i)
        if (a.keyEvents[i].key != b.keyEvents[i].key || a.keyEvents[i].down != b.keyEvents[i].down)
            return false;
    return true;
}

ScenarioFile MakeScenario(size_t frames, bool withGolden)
{
    ScenarioFile scn;
    scn.manifest.created = "2026-09-04T19:40:00Z";
    scn.manifest.coreVersion = "1.80.0+2b0ed42";
    scn.manifest.appCommit = "fe64b62";
    scn.manifest.model = "a500";
    scn.manifest.videoStandard = "PAL";
    scn.manifest.videoResolution = "Hires";
    scn.manifest.userVariables["puae_video_standard"] = "PAL";
    scn.manifest.notes = "round trip";
    scn.manifest.media.push_back({0, "peekaboo_validation.adf", 901120, "0123456789abcdef"});

    for (size_t i = 0; i < frames; ++i)
        scn.input.push_back(MakeInput(static_cast<uint16_t>(i * 7 + 1)));

    if (withGolden) {
        for (size_t i = 0; i < frames; ++i)
            scn.golden.frames.push_back(
                {0x1000ull + i, 0x2000ull + i, static_cast<uint32_t>(882 + (i % 3))});
        scn.golden.ram.push_back({0, 0xdeadbeefull});
        scn.golden.ram.push_back({frames / 2, 0xfeedfaceull});
        scn.golden.keyframes.push_back({0, {0x89, 'P', 'N', 'G', 1, 2, 3}});
        scn.golden.keyframes.push_back({frames / 2, {0x89, 'P', 'N', 'G', 4, 5, 6}});
    }
    return scn;
}

} // namespace

TEST(FrameInputCodecTest, RoundTripsEveryField)
{
    const FrameInput original = MakeInput(1234);
    std::vector<uint8_t> bytes;
    WriteFrameInput(bytes, original);

    ByteReader r(bytes.data(), bytes.size());
    FrameInput restored;
    ASSERT_TRUE(ReadFrameInput(r, restored, kFrameInputVersion));
    EXPECT_EQ(r.Remaining(), 0u);
    EXPECT_TRUE(SameInput(original, restored));
    EXPECT_TRUE(original == restored);
}

TEST(FrameInputCodecTest, RoundTripsTheSticksAndThePen)
{
    for (uint16_t seed : {1, 7, 12, 99, 1234, 65535}) {
        SCOPED_TRACE(seed);
        const FrameInput original = MakePortInput(seed);
        std::vector<uint8_t> bytes;
        WriteFrameInput(bytes, original);

        ByteReader r(bytes.data(), bytes.size());
        FrameInput restored;
        ASSERT_TRUE(ReadFrameInput(r, restored, kFrameInputVersion));
        EXPECT_EQ(r.Remaining(), 0u);
        EXPECT_TRUE(original == restored);
        ASSERT_TRUE(restored.pen.has_value());
        // Bit for bit: a replayed pen has to land on the pixel the live one did.
        EXPECT_EQ(restored.pen->u, original.pen->u);
        EXPECT_EQ(restored.pen->v, original.pen->v);
    }
    // A stick with only one port deflected, and a pen with neither stick.
    FrameInput oneStick;
    oneStick.analog[1][2] = -32767;
    FrameInput penOnly;
    penOnly.pen = FrameInput::Pen{0.0, 1.0, false, true};
    for (const FrameInput& original : {oneStick, penOnly}) {
        std::vector<uint8_t> bytes;
        WriteFrameInput(bytes, original);
        ByteReader r(bytes.data(), bytes.size());
        FrameInput restored;
        ASSERT_TRUE(ReadFrameInput(r, restored, kFrameInputVersion));
        EXPECT_TRUE(original == restored);
    }
}

// Most frames have no stick deflected and no pen: they cost one byte over version 1.
TEST(FrameInputCodecTest, AFrameWithoutSticksOrPenCostsOneByte)
{
    const FrameInput in = MakeInput(321);
    std::vector<uint8_t> v1, v2;
    WriteVersion1(v1, in);
    WriteFrameInput(v2, in);
    ASSERT_EQ(v2.size(), v1.size() + 1);
    EXPECT_TRUE(std::equal(v1.begin(), v1.end(), v2.begin()));
    EXPECT_EQ(v2.back(), 0);

    FrameInput withPen = in;
    withPen.pen = FrameInput::Pen{};
    std::vector<uint8_t> v2Pen;
    WriteFrameInput(v2Pen, withPen);
    EXPECT_EQ(v2Pen.size(), v1.size() + 1 + 17);
    FrameInput withStick = in;
    withStick.analog[0][0] = 1;
    std::vector<uint8_t> v2Stick;
    WriteFrameInput(v2Stick, withStick);
    EXPECT_EQ(v2Stick.size(), v1.size() + 1 + 16);
}

// What every recording made before the sticks and pen were recorded holds.
TEST(FrameInputCodecTest, ReadsAVersion1Record)
{
    std::vector<uint8_t> bytes;
    for (uint16_t seed : {3, 40, 999})
        WriteVersion1(bytes, MakeInput(seed));

    ByteReader r(bytes.data(), bytes.size());
    for (uint16_t seed : {3, 40, 999}) {
        SCOPED_TRACE(seed);
        // Read into a frame that already holds sticks and a pen: version 1 says there were none.
        FrameInput restored = MakePortInput(77);
        ASSERT_TRUE(ReadFrameInput(r, restored, 1));
        EXPECT_TRUE(restored == MakeInput(seed));
        EXPECT_FALSE(restored.pen.has_value());
        EXPECT_EQ(restored.analog[1][0], 0);
    }
    EXPECT_EQ(r.Remaining(), 0u);
}

TEST(FrameInputCodecTest, RejectsAVersionItDoesNotKnow)
{
    std::vector<uint8_t> bytes;
    WriteFrameInput(bytes, MakeInput(8));
    for (uint32_t version : {0u, kFrameInputVersion + 1, 0xFFFFFFFFu}) {
        ByteReader r(bytes.data(), bytes.size());
        FrameInput restored;
        EXPECT_FALSE(ReadFrameInput(r, restored, version)) << version;
    }
}

TEST(FrameInputCodecTest, RejectsUnknownFlagsAndAnImplausiblePen)
{
    const FrameInput base = MakeInput(11);
    std::vector<uint8_t> v1;
    WriteVersion1(v1, base);
    const size_t flagsAt = v1.size();

    auto reads = [](const std::vector<uint8_t>& bytes) {
        ByteReader r(bytes.data(), bytes.size());
        FrameInput restored;
        return ReadFrameInput(r, restored, kFrameInputVersion);
    };

    FrameInput withPen = base;
    withPen.pen = FrameInput::Pen{0.5, 0.5, true, true};
    std::vector<uint8_t> good;
    WriteFrameInput(good, withPen);
    ASSERT_TRUE(reads(good));

    // A flag bit this version does not know means bytes it cannot size.
    std::vector<uint8_t> bytes = good;
    bytes[flagsAt] |= 0x04;
    EXPECT_FALSE(reads(bytes));
    bytes = good;
    bytes.back() |= 0x80; // the pen's own flags
    EXPECT_FALSE(reads(bytes));

    // u is the 8 bytes after the flags: not a number, past the edge, below it.
    for (double u : {std::numeric_limits<double>::quiet_NaN(),
                     std::numeric_limits<double>::infinity(), 1.5, -0.25}) {
        SCOPED_TRACE(u);
        FrameInput bad = withPen;
        bad.pen->u = u;
        std::vector<uint8_t> b;
        WriteFrameInput(b, bad);
        EXPECT_FALSE(reads(b));
    }

    // The flags promise axes that are not there.
    FrameInput withStick = base;
    withStick.analog[0][1] = 99;
    std::vector<uint8_t> stick;
    WriteFrameInput(stick, withStick);
    stick.resize(stick.size() - 3);
    EXPECT_FALSE(reads(stick));
}

TEST(FrameInputCodecTest, RoundTripsAnEmptyFrame)
{
    const FrameInput original;
    std::vector<uint8_t> bytes;
    WriteFrameInput(bytes, original);

    ByteReader r(bytes.data(), bytes.size());
    FrameInput restored;
    ASSERT_TRUE(ReadFrameInput(r, restored, kFrameInputVersion));
    EXPECT_TRUE(SameInput(original, restored));
    EXPECT_TRUE(original == restored);
}

TEST(FrameInputCodecTest, RejectsATruncatedRecord)
{
    std::vector<uint8_t> bytes;
    WriteFrameInput(bytes, MakeInput(99));
    bytes.resize(bytes.size() - 1);

    ByteReader r(bytes.data(), bytes.size());
    FrameInput restored;
    EXPECT_FALSE(ReadFrameInput(r, restored, kFrameInputVersion));
}

// A corrupt count must not be believed: reserving on it is how a malformed file turns into
// an allocation the size of the count field.
TEST(FrameInputCodecTest, RejectsAnImplausibleKeyCount)
{
    std::vector<uint8_t> bytes;
    WriteFrameInput(bytes, MakeInput(5));
    // keysDown count sits right after joypad(4) + mouse deltas(4) + buttons(1).
    bytes[9] = 0xFF;
    bytes[10] = 0xFF;
    bytes[11] = 0xFF;
    bytes[12] = 0x7F;

    ByteReader r(bytes.data(), bytes.size());
    FrameInput restored;
    EXPECT_FALSE(ReadFrameInput(r, restored, kFrameInputVersion));
}

TEST(ScenarioFileTest, RoundTripsManifestInputAndGolden)
{
    const ScenarioFile original = MakeScenario(12, true);
    const std::vector<uint8_t> bytes = original.Serialize();

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;

    EXPECT_EQ(restored.manifest.coreVersion, "1.80.0+2b0ed42");
    EXPECT_EQ(restored.manifest.model, "a500");
    EXPECT_EQ(restored.manifest.videoStandard, "PAL");
    EXPECT_EQ(restored.manifest.videoResolution, "Hires");
    EXPECT_EQ(restored.manifest.notes, "round trip");
    EXPECT_EQ(restored.manifest.userVariables.at("puae_video_standard"), "PAL");
    ASSERT_EQ(restored.manifest.media.size(), 1u);
    EXPECT_EQ(restored.manifest.media[0].md5, "0123456789abcdef");
    EXPECT_EQ(restored.manifest.media[0].size, 901120u);

    ASSERT_EQ(restored.input.size(), original.input.size());
    for (size_t i = 0; i < original.input.size(); ++i)
        EXPECT_TRUE(SameInput(original.input[i], restored.input[i])) << "frame " << i;

    ASSERT_EQ(restored.golden.frames.size(), original.golden.frames.size());
    for (size_t i = 0; i < original.golden.frames.size(); ++i)
        EXPECT_EQ(restored.golden.frames[i], original.golden.frames[i]) << "frame " << i;
    EXPECT_EQ(restored.golden.ram.size(), 2u);
    EXPECT_EQ(restored.golden.ram[1].digest, 0xfeedfaceull);
    ASSERT_EQ(restored.golden.keyframes.size(), 2u);
    EXPECT_EQ(restored.golden.keyframes[1].png, original.golden.keyframes[1].png);
}

TEST(ScenarioFileTest, RoundTripsSmokeExclusions)
{
    ScenarioFile original = MakeScenario(3, true);
    original.manifest.exclusions.rows = {{0, 9}, {250, 255}};
    original.manifest.exclusions.columns = {{300, 319}};
    const std::vector<uint8_t> bytes = original.Serialize();

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_EQ(restored.manifest.exclusions, original.manifest.exclusions);

    // A file without them (every scenario blessed before they existed) reads as none.
    ScenarioFile plain = MakeScenario(3, true);
    const std::vector<uint8_t> plainBytes = plain.Serialize();
    ASSERT_TRUE(restored.Deserialize(plainBytes.data(), plainBytes.size(), error)) << error;
    EXPECT_TRUE(restored.manifest.exclusions.Empty());
}

// The frame count in the manifest is written from the input stream, not from whatever the
// caller left in the struct - the two can never disagree in a file this writes.
TEST(ScenarioFileTest, FrameCountComesFromTheInputStream)
{
    ScenarioFile scn = MakeScenario(5, false);
    scn.manifest.frameCount = 999;
    const std::vector<uint8_t> bytes = scn.Serialize();

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_EQ(restored.manifest.frameCount, 5u);
    EXPECT_EQ(restored.input.size(), 5u);
}

TEST(ScenarioFileTest, ColdBootScenarioCarriesNoSeed)
{
    ScenarioFile scn = MakeScenario(3, false);
    scn.manifest.coldBoot = true;
    const std::vector<uint8_t> bytes = scn.Serialize();

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_TRUE(restored.manifest.coldBoot);
    EXPECT_TRUE(restored.seedState.empty());
}

TEST(ScenarioFileTest, SeededScenarioRoundTripsTheState)
{
    ScenarioFile scn = MakeScenario(3, false);
    scn.manifest.coldBoot = false;
    scn.seedState.assign(4096, 0x5A);
    scn.seedState[0] = 0x01;
    scn.seedState.back() = 0x02;
    const std::vector<uint8_t> bytes = scn.Serialize();

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_FALSE(restored.manifest.coldBoot);
    ASSERT_EQ(restored.seedState.size(), 4096u);
    EXPECT_EQ(restored.seedState[0], 0x01);
    EXPECT_EQ(restored.seedState.back(), 0x02);
}

TEST(ScenarioFileTest, RejectsForeignAndTruncatedFiles)
{
    ScenarioFile scn;
    std::string error;

    const std::vector<uint8_t> notAScenario = {'P', 'K', 'F', 'H', 1, 0, 0, 0};
    EXPECT_FALSE(scn.Deserialize(notAScenario.data(), notAScenario.size(), error));
    EXPECT_NE(error.find("bad magic"), std::string::npos) << error;

    EXPECT_FALSE(scn.Deserialize(nullptr, 0, error));

    const ScenarioFile good = MakeScenario(4, true);
    std::vector<uint8_t> bytes = good.Serialize();
    bytes.resize(bytes.size() / 2);
    EXPECT_FALSE(scn.Deserialize(bytes.data(), bytes.size(), error));
    EXPECT_TRUE(scn.input.empty());
}

TEST(ScenarioFileTest, RejectsAVersionItDoesNotKnow)
{
    std::vector<uint8_t> bytes = MakeScenario(2, false).Serialize();
    bytes[4] = 99;

    ScenarioFile scn;
    std::string error;
    EXPECT_FALSE(scn.Deserialize(bytes.data(), bytes.size(), error));
    EXPECT_NE(error.find("unsupported scenario version"), std::string::npos) << error;
}

// A golden table that does not cover every frame would silently pass the frames it does
// cover and say nothing about the rest.
TEST(ScenarioFileTest, RejectsAGoldenTableOfTheWrongLength)
{
    ScenarioFile scn = MakeScenario(6, true);
    scn.golden.frames.pop_back();
    const std::vector<uint8_t> bytes = scn.Serialize();

    ScenarioFile restored;
    std::string error;
    EXPECT_FALSE(restored.Deserialize(bytes.data(), bytes.size(), error));
    EXPECT_NE(error.find("golden table covers"), std::string::npos) << error;
}

// EMU-01: a wrongly typed manifest field is an error, like every binary-level problem
TEST(ScenarioFileTest, WrongTypedManifestFieldsAreAnErrorNotAThrow)
{
    for (const std::string manifest :
         {R"({"frameCount": "1"})", R"({"media": [{"drive": "x"}]})", R"({"created": 5})"}) {
        // The writer puts MANI first, straight after the magic and version: swap its body.
        const std::vector<uint8_t> good = MakeScenario(2, false).Serialize();
        uint64_t oldLength = 0;
        for (int i = 0; i < 8; ++i)
            oldLength |= uint64_t(good[12 + i]) << (8 * i);
        std::vector<uint8_t> bytes(good.begin(), good.begin() + 12);
        for (int i = 0; i < 8; ++i)
            bytes.push_back(static_cast<uint8_t>(uint64_t(manifest.size()) >> (8 * i)));
        bytes.insert(bytes.end(), manifest.begin(), manifest.end());
        bytes.insert(bytes.end(), good.begin() + 20 + static_cast<std::ptrdiff_t>(oldLength),
                     good.end());

        ScenarioFile scn;
        std::string error;
        bool ok = true;
        EXPECT_NO_THROW(ok = scn.Deserialize(bytes.data(), bytes.size(), error)) << manifest;
        EXPECT_FALSE(ok) << manifest;
        EXPECT_NE(error.find("manifest"), std::string::npos) << error;
    }
}

TEST(ScenarioFileTest, UnknownChunksAreSkipped)
{
    const ScenarioFile original = MakeScenario(3, false);
    std::vector<uint8_t> bytes = original.Serialize();

    // Splice a chunk from an imaginary newer writer onto the end.
    const char tag[4] = {'X', 'X', 'X', 'X'};
    bytes.insert(bytes.end(), tag, tag + 4);
    const uint64_t length = 5;
    for (int i = 0; i < 8; ++i)
        bytes.push_back(static_cast<uint8_t>(length >> (8 * i)));
    bytes.insert(bytes.end(), {1, 2, 3, 4, 5});

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_EQ(restored.input.size(), 3u);
}

TEST(ScenarioFileTest, SavesAndLoadsThroughTheFilesystem)
{
    const ScenarioFile original = MakeScenario(8, true);
    const auto path = std::filesystem::temp_directory_path() / "adm_scenario_roundtrip.pkscn";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    std::string error;
    ASSERT_TRUE(original.Save(path, error)) << error;

    ScenarioFile restored;
    ASSERT_TRUE(restored.Load(path, error)) << error;
    EXPECT_EQ(restored.input.size(), 8u);
    EXPECT_EQ(restored.golden.frames.size(), 8u);
    std::filesystem::remove(path, ec);

    EXPECT_FALSE(restored.Load(path, error));
}

TEST(ScenarioFileTest, MachineMatchRefusesADifferentMachine)
{
    const ScenarioFile scn = MakeScenario(2, false);
    std::string why;

    ScenarioManifest same = scn.manifest;
    EXPECT_TRUE(scn.MachineMatches(same, why)) << why;
    EXPECT_TRUE(why.empty());

    ScenarioManifest otherModel = scn.manifest;
    otherModel.model = "a1200";
    EXPECT_FALSE(scn.MachineMatches(otherModel, why));
    EXPECT_NE(why.find("model"), std::string::npos) << why;

    ScenarioManifest otherStandard = scn.manifest;
    otherStandard.videoStandard = "NTSC";
    EXPECT_FALSE(scn.MachineMatches(otherStandard, why));
    EXPECT_NE(why.find("video standard"), std::string::npos) << why;

    ScenarioManifest otherMedia = scn.manifest;
    otherMedia.media[0].md5 = "ffffffffffffffff";
    otherMedia.media[0].name = "something_else.adf";
    EXPECT_FALSE(scn.MachineMatches(otherMedia, why));
    EXPECT_NE(why.find("something_else.adf"), std::string::npos) << why;
}

// A pen or a stick recorded in a port means nothing to a machine with something else there.
TEST(ScenarioFileTest, MachineMatchRefusesADifferentPortDevice)
{
    ScenarioFile scn = MakeScenario(2, false);
    scn.manifest.portDevices[1] = PortDevice::LightPen;
    std::string why;

    ScenarioManifest plain = scn.manifest;
    plain.portDevices[1] = PortDevice::Default;
    EXPECT_FALSE(scn.MachineMatches(plain, why));
    EXPECT_NE(why.find("port 1"), std::string::npos) << why;
    EXPECT_NE(why.find("Light pen"), std::string::npos) << why;

    ScenarioManifest same = scn.manifest;
    same.analogMouse.stick = AnalogMouseStick::Both; // not part of the match
    EXPECT_TRUE(scn.MachineMatches(same, why)) << why;
}

// The ports' devices and the analog stick mouse go in the manifest, in configure_input's
// spelling, and the sticks and pen in every frame's input.
TEST(ScenarioFileTest, RoundTripsPortDevicesAndTheirInput)
{
    ScenarioFile original = MakeScenario(9, true);
    original.manifest.portDevices[1] = PortDevice::LightGun;
    original.manifest.analogMouse = {AnalogMouseStick::Right, 15, 150, 70};
    for (size_t i = 0; i < original.input.size(); ++i)
        if (i % 3 != 1)
            original.input[i] = MakePortInput(static_cast<uint16_t>(i * 5 + 2));
    const std::vector<uint8_t> bytes = original.Serialize();
    ASSERT_GE(bytes.size(), 8u);
    EXPECT_EQ(bytes[4], ScenarioFile::kVersion);

    const std::string text(bytes.begin(), bytes.end());
    EXPECT_NE(text.find(R"("portDevices":{"port0":"Default","port1":"Lightgun"})"),
              std::string::npos);

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_EQ(restored.manifest.portDevices[0], PortDevice::Default);
    EXPECT_EQ(restored.manifest.portDevices[1], PortDevice::LightGun);
    EXPECT_TRUE(restored.manifest.analogMouse == original.manifest.analogMouse);
    ASSERT_EQ(restored.input.size(), original.input.size());
    for (size_t i = 0; i < original.input.size(); ++i)
        EXPECT_TRUE(restored.input[i] == original.input[i]) << "frame " << i;

    // A machine with nothing plugged in writes no port keys at all.
    const std::vector<uint8_t> plain = MakeScenario(2, false).Serialize();
    const std::string plainText(plain.begin(), plain.end());
    EXPECT_EQ(plainText.find("portDevices"), std::string::npos);
    EXPECT_EQ(plainText.find("analogMouse"), std::string::npos);
}

// A version 1 file - INPT records without sticks or pen, a manifest without port devices -
// loads, every frame's input as it was written.
TEST(ScenarioFileTest, ReadsAVersion1File)
{
    std::vector<uint8_t> bytes = {'P', 'K', 'S', 'C', 1, 0, 0, 0};
    const std::string manifest =
        R"({"created":"2026-09-04T19:40:00Z","model":"a500","videoStandard":"PAL",)"
        R"("videoResolution":"Hires","frameCount":5,"seed":"coldboot","media":[]})";
    PutChunk(bytes, "MANI", std::vector<uint8_t>(manifest.begin(), manifest.end()));
    std::vector<uint8_t> input;
    for (uint16_t i = 0; i < 5; ++i)
        WriteVersion1(input, MakeInput(static_cast<uint16_t>(i * 3 + 4)));
    PutChunk(bytes, "INPT", input);

    ScenarioFile scn;
    std::string error;
    ASSERT_TRUE(scn.Deserialize(bytes.data(), bytes.size(), error)) << error;
    ASSERT_EQ(scn.input.size(), 5u);
    for (uint16_t i = 0; i < 5; ++i)
        EXPECT_TRUE(scn.input[i] == MakeInput(static_cast<uint16_t>(i * 3 + 4))) << i;
    EXPECT_EQ(scn.manifest.portDevices[1], PortDevice::Default);
    EXPECT_TRUE(scn.manifest.analogMouse == AnalogMouseConfig{});

    // Read as version 2, the same records are one byte short each: refused, not misread.
    bytes[4] = 2;
    EXPECT_FALSE(scn.Deserialize(bytes.data(), bytes.size(), error));
}

// A scenario the version 1 writer made has to keep loading. The smoke suite's boot scenario was
// one until its re-bless on core 1.134.9 wrote it as version 2; boot-a500-pal-v1.pkscn is that
// version 1 file as it was, kept for this test only.
TEST(ScenarioFileTest, TheCommittedVersion1FixtureStillLoads)
{
    const auto root = SourceRoot();
    if (root.empty())
        GTEST_SKIP() << "tests/smoke/fixtures not found from the working directory";
    const auto path = root / "tests" / "smoke" / "fixtures" / "boot-a500-pal-v1.pkscn";
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in),
                                     std::istreambuf_iterator<char>()};
    ASSERT_GE(bytes.size(), 8u);
    ASSERT_EQ(bytes[4], 1) << "boot-a500-pal-v1.pkscn must stay a version 1 file";

    ScenarioFile scn;
    std::string error;
    ASSERT_TRUE(scn.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_GT(scn.input.size(), 0u);
    EXPECT_EQ(scn.golden.frames.size(), scn.input.size());
    for (const FrameInput& frame : scn.input)
        EXPECT_FALSE(frame.pen.has_value());
}

// The core version is recorded so a divergence can be explained, not so a replay can be
// refused. A rebuilt core must still run the scenario - that is how the regression is seen.
TEST(ScenarioFileTest, MachineMatchIgnoresTheCoreVersion)
{
    const ScenarioFile scn = MakeScenario(2, false);
    ScenarioManifest newer = scn.manifest;
    newer.coreVersion = "1.81.0+9ff01ac";

    std::string why;
    EXPECT_TRUE(scn.MachineMatches(newer, why)) << why;
}

TEST(ScenarioGoldenTest, NearestKeyframeWalksBackwards)
{
    ScenarioGolden golden;
    golden.keyframes.push_back({0, {1}});
    golden.keyframes.push_back({50, {2}});
    golden.keyframes.push_back({100, {3}});

    ASSERT_NE(golden.NearestKeyframe(0), nullptr);
    EXPECT_EQ(golden.NearestKeyframe(0)->frame, 0u);
    EXPECT_EQ(golden.NearestKeyframe(49)->frame, 0u);
    EXPECT_EQ(golden.NearestKeyframe(50)->frame, 50u);
    EXPECT_EQ(golden.NearestKeyframe(214)->frame, 100u);

    const ScenarioGolden empty;
    EXPECT_EQ(empty.NearestKeyframe(10), nullptr);
}

// ------------------------------------------------- present mode (ENGINE9000's cooperative smoke)

TEST(ScenarioFileTest, RoundTripsPresentModeAndItsPictures)
{
    ScenarioFile original = MakeScenario(4, true);
    original.manifest.presentMarkers = true;
    original.manifest.startOnWrite = true;
    original.manifest.debugArgs = {0x1234, 0xFFFFFFFF};
    original.golden.presents = {{1, 0xAAAAull}, {3, 0xBBBBull}};
    const std::vector<uint8_t> bytes = original.Serialize();

    ScenarioFile restored;
    std::string error;
    ASSERT_TRUE(restored.Deserialize(bytes.data(), bytes.size(), error)) << error;
    EXPECT_TRUE(restored.manifest.presentMarkers);
    EXPECT_TRUE(restored.manifest.startOnWrite);
    EXPECT_EQ(restored.manifest.debugArgs, original.manifest.debugArgs);
    EXPECT_EQ(restored.golden.presents, original.golden.presents);

    // A scenario from before present mode reads as the per-frame kind, with no pictures.
    const ScenarioFile plain = MakeScenario(4, true);
    const std::vector<uint8_t> plainBytes = plain.Serialize();
    ASSERT_TRUE(restored.Deserialize(plainBytes.data(), plainBytes.size(), error)) << error;
    EXPECT_FALSE(restored.manifest.presentMarkers);
    EXPECT_FALSE(restored.manifest.startOnWrite);
    EXPECT_TRUE(restored.manifest.debugArgs.empty());
    EXPECT_TRUE(restored.golden.presents.empty());
}

namespace {

GuestDebugEvent Guest(GuestDebugEventType type, uint32_t value = 0, bool nextFrame = false)
{
    GuestDebugEvent e;
    e.type = type;
    e.value = value;
    e.nextFrame = nextFrame;
    return e;
}

} // namespace

TEST(PresentTrackerTest, APresentLateInTheFrameTakesTheNextFramesPicture)
{
    PresentTracker t(false);
    t.OnFrame(0, 0x100, {Guest(GuestDebugEventType::Present, 1)});
    t.OnFrame(1, 0x101, {Guest(GuestDebugEventType::Present, 1, true)});
    t.OnFrame(2, 0x102, {});
    const std::vector<ScenarioPresent> want = {{0, 0x100}, {2, 0x102}};
    EXPECT_EQ(t.Presents(), want);
}

TEST(PresentTrackerTest, StartOnWriteCountsOnlyBetweenStartAndPause)
{
    PresentTracker t(true);
    t.OnFrame(0, 0x100, {Guest(GuestDebugEventType::Present, 1)});
    t.OnFrame(1, 0x101,
              {Guest(GuestDebugEventType::Start, 1), Guest(GuestDebugEventType::Present, 1)});
    t.OnFrame(2, 0x102,
              {Guest(GuestDebugEventType::Present, 1), Guest(GuestDebugEventType::Start, 0)});
    t.OnFrame(3, 0x103, {Guest(GuestDebugEventType::Present, 1)});
    const std::vector<ScenarioPresent> want = {{1, 0x101}, {2, 0x102}};
    EXPECT_EQ(t.Presents(), want);
}

TEST(PresentTrackerTest, NothingAfterTheExitCounts)
{
    PresentTracker t(false);
    t.OnFrame(0, 0x100,
              {Guest(GuestDebugEventType::Present, 1, true),
               Guest(GuestDebugEventType::Exit, 0xDEAD), Guest(GuestDebugEventType::Present, 1)});
    t.OnFrame(1, 0x101, {Guest(GuestDebugEventType::Present, 1)});
    // The picture marked before the exit still lands in the frame after it.
    const std::vector<ScenarioPresent> want = {{1, 0x101}};
    EXPECT_EQ(t.Presents(), want);
    ASSERT_TRUE(t.ExitFrame());
    EXPECT_EQ(*t.ExitFrame(), 0u);
}

namespace {

ScenarioGolden PresentGolden()
{
    ScenarioGolden g;
    g.frames = {{1, 0, 0}, {2, 0, 0}, {3, 0, 0}};
    g.presents = {{0, 0xA}, {2, 0xB}};
    return g;
}

ScenarioPlayer::Result PresentRun(std::vector<ScenarioPresent> presents)
{
    ScenarioPlayer::Result r;
    r.ok = true;
    r.frames = {{7, 7, 7}, {8, 8, 8}, {9, 9, 9}}; // every frame differs from the golden
    r.presents = std::move(presents);
    return r;
}

} // namespace

TEST(ScenarioComparisonTest, PresentModeComparesThePicturesInOrderNotTheFrames)
{
    // The same pictures, presented a frame later each: the timing moved, the output did not.
    const ScenarioComparison cmp =
        CompareToGolden(PresentGolden(), PresentRun({{1, 0xA}, {3, 0xB}}), true);
    EXPECT_TRUE(cmp.matched) << cmp.summary;

    // The per-frame comparison of the same run fails at once.
    EXPECT_FALSE(CompareToGolden(PresentGolden(), PresentRun({{1, 0xA}, {3, 0xB}}), false).matched);
}

// December review EMU-16: SCEN PLAY and --play-scenario compared a present-mode scenario frame by
// frame, because the app's call took CompareToGolden's default. The scenario's manifest decides,
// as it does for peekaboo_smoke.
TEST(ScenarioComparisonTest, AScenarioIsComparedTheWayItsManifestSays)
{
    ScenarioFile scenario;
    scenario.golden = PresentGolden();
    // The same pictures a frame later each, and every frame's digest moved.
    const ScenarioPlayer::Result run = PresentRun({{1, 0xA}, {3, 0xB}});

    scenario.manifest.presentMarkers = true;
    const ScenarioComparison presents = CompareToGolden(scenario, run);
    EXPECT_TRUE(presents.matched) << presents.summary;

    scenario.manifest.presentMarkers = false;
    const ScenarioComparison frames = CompareToGolden(scenario, run);
    EXPECT_FALSE(frames.matched);
    EXPECT_EQ(frames.lane, "video");
    EXPECT_EQ(frames.frame, 0u);
}

TEST(ScenarioComparisonTest, PresentModeReportsTheFirstPictureThatDiffers)
{
    const ScenarioComparison cmp =
        CompareToGolden(PresentGolden(), PresentRun({{0, 0xA}, {2, 0xC}}), true);
    EXPECT_FALSE(cmp.matched);
    EXPECT_EQ(cmp.lane, "present");
    EXPECT_EQ(cmp.frame, 2u);
    EXPECT_EQ(cmp.expected, 0xBu);
    EXPECT_EQ(cmp.actual, 0xCu);
    EXPECT_EQ(cmp.videoMatchedThrough, 1u);
}

TEST(ScenarioComparisonTest, PresentModeFailsOnAMissingOrExtraPicture)
{
    const ScenarioComparison fewer = CompareToGolden(PresentGolden(), PresentRun({{0, 0xA}}), true);
    EXPECT_FALSE(fewer.matched);
    EXPECT_EQ(fewer.lane, "present count");
    EXPECT_EQ(fewer.expected, 2u);
    EXPECT_EQ(fewer.actual, 1u);

    const ScenarioComparison more =
        CompareToGolden(PresentGolden(), PresentRun({{0, 0xA}, {2, 0xB}, {2, 0xB}}), true);
    EXPECT_FALSE(more.matched);
    EXPECT_EQ(more.lane, "present count");
}

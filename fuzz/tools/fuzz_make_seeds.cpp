// Writes the seeds only Peekaboo's own writers can make, into fuzz/corpus/<target>/:
//
//   fuzz_make_seeds <corpus-dir> [existing.adf...]
//
// - adf_volume, adf_edit: volumes made with AdfHandler (OFS and FFS, DD and HD, a directory
//   tree, small files, a file long enough for an extension block, a deleted file), and each
//   existing .adf given, in the sparse block format of fuzz/AdfImage.h (non-zero blocks only).
// - hardfile: an RDB image with an FFS and an OFS partition, and a volume with no RDB.
// - frame_history: FrameHistory::Serialize of a short timeline, keyframes and deltas; and one
//   whose frames carry analog sticks and a light pen.
// - scenario: ScenarioFile::Serialize of a short recording with goldens; and one with a light
//   pen plugged in, the analog stick mouse on, and sticks and pen in its frames.
//   (fuzz/corpus/<target>/v1-* are kept from the version 1 writers and are not regenerated.)
// - mfm_track, fdi, ext_adf, scp: tracks from AmigaMfmDecoder's encoders (so the decoder can
//   read them), as raw MFM, FDI sector and raw-MFM tracks, extended-ADF tracks and SCP flux.
// - gzip: GzipUtils::Compress output.
//
// Built on request only (`cmake --build build/default --target fuzz_make_seeds`). The other
// targets' seeds come from fuzz/tools/make_seeds.py.

#include "../../src/core/AdfWrapper.h"
#include "../../src/core/AmigaMfmDecoder.h"
#include "../../src/core/FdiConverter.h"
#include "../../src/core/FrameHistory.h"
#include "../../src/core/GzipUtils.h"
#include "../../src/core/ScenarioFile.h"

#include <array>
#include <cstring>
#include <utility>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using adm::core::AdfHandler;

constexpr size_t kBlock = 512;

bool WriteFile(const fs::path& out, const std::vector<uint8_t>& bytes)
{
    fs::create_directories(out.parent_path());
    std::ofstream f(out, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    std::printf("%s: %zu bytes\n", out.string().c_str(), bytes.size());
    return static_cast<bool>(f);
}

void Be16(std::vector<uint8_t>& v, uint32_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void Be32(std::vector<uint8_t>& v, uint32_t x)
{
    Be16(v, x >> 16);
    Be16(v, x);
}

void Le32(std::vector<uint8_t>& v, uint32_t x)
{
    for (int i = 0; i < 4; ++i)
        v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}

// The non-zero blocks of `image` as the records of fuzz/AdfImage.h.
std::vector<uint8_t> SparseRecords(const std::vector<uint8_t>& image)
{
    std::vector<uint8_t> sparse;
    for (size_t b = 0; b < image.size() / kBlock; ++b) {
        const uint8_t* p = image.data() + b * kBlock;
        bool any = false;
        for (size_t i = 0; i < kBlock && !any; ++i)
            any = p[i] != 0;
        if (!any)
            continue;
        sparse.push_back(static_cast<uint8_t>(b >> 8));
        sparse.push_back(static_cast<uint8_t>(b));
        sparse.insert(sparse.end(), p, p + kBlock);
    }
    return sparse;
}

bool WriteSparse(const std::vector<uint8_t>& image, const fs::path& corpus, const std::string& name)
{
    const size_t blocks = image.size() / kBlock;
    if (blocks != 1760 && blocks != 3520) {
        std::fprintf(stderr, "fuzz_make_seeds: %s: %zu blocks is not a floppy\n", name.c_str(),
                     blocks);
        return false;
    }
    std::vector<uint8_t> sparse{static_cast<uint8_t>(blocks == 3520 ? 1 : 0)};
    const auto records = SparseRecords(image);
    sparse.insert(sparse.end(), records.begin(), records.end());
    return WriteFile(corpus / "adf_volume" / name, sparse) &&
           WriteFile(corpus / "adf_edit" / name, sparse);
}

std::vector<uint8_t> Pattern(size_t n, uint8_t seed)
{
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i)
        v[i] = static_cast<uint8_t>(seed + i * 13 + (i >> 8));
    return v;
}

// A volume made by AdfHandler: a directory tree and small files, optionally a file long enough
// for an extension block and a deleted file. Empty if any step failed.
std::vector<uint8_t> BuildVolume(bool hd, bool ofs, bool longFile, bool deleted)
{
    AdfHandler adf;
    if (!adf.Mount(std::vector<uint8_t>((hd ? 3520 : 1760) * kBlock, 0)))
        return {};
    adf.SetWriteProtected(false);
    if (!adf.Format(ofs ? "Seed OFS" : "Seed FFS", ofs))
        return {};
    const uint32_t root = adf.GetRootBlockInfo().rootPtr;
    adf.CreateDirectory(root, "s");
    adf.CreateDirectory(root, "libs");
    adf.ImportFile(adf.FindFile(root, "s"), "startup-sequence",
                   std::vector<uint8_t>{'e', 'c', 'h', 'o', ' ', 'x', '\n'});
    adf.ImportFile(root, "readme", Pattern(1300, 1));
    adf.ImportFile(adf.FindFile(root, "libs"), "data.bin", Pattern(5000, 7));
    if (longFile) {
        // Past 72 data blocks, so it needs an extension block. Zeros but for its ends: FFS data
        // blocks of zeros stay out of the sparse seed.
        std::vector<uint8_t> big(40000, 0);
        big.front() = 1;
        big.back() = 2;
        adf.ImportFile(root, "long.bin", big);
    }
    if (deleted) {
        adf.ImportFile(root, "gone", Pattern(700, 9));
        adf.DeleteFile(root, "gone");
    }
    adf.SetPermissions(adf.FindFile(root, "readme"), 0x05);
    return adf.GetImageContent();
}

bool MakeVolume(const fs::path& corpus, const std::string& name, bool hd, bool ofs, bool longFile,
                bool deleted)
{
    const auto image = BuildVolume(hd, ofs, longFile, deleted);
    return !image.empty() && WriteSparse(image, corpus, name);
}

void PutBe32(std::vector<uint8_t>& image, size_t offset, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        image[offset + static_cast<size_t>(i)] = static_cast<uint8_t>(value >> (24 - 8 * i));
}

// The RDB checksum over a block's 64 longwords.
void SealRdbBlock(std::vector<uint8_t>& image, uint32_t block)
{
    const size_t base = static_cast<size_t>(block) * kBlock;
    PutBe32(image, base + 4, 64);
    PutBe32(image, base + 8, 0);
    uint32_t sum = 0;
    for (size_t i = 0; i < 64; ++i) {
        const uint8_t* p = &image[base + i * 4];
        sum += (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    }
    PutBe32(image, base + 8, 0u - sum);
}

// AdfPartitionTest's layout: 112 cylinders x 1 head x 32 sectors, the RDB in cylinders 0-1, DH0
// an FFS volume on cylinders 2-56 and DH1 an OFS one on 57-111, 1760 blocks each - plus a
// filesystem header with a one-block LoadSeg list.
bool MakeHardfile(const fs::path& corpus)
{
    constexpr uint32_t kCylBlocks = 32;
    std::vector<uint8_t> hd(112 * kCylBlocks * kBlock, 0);
    PutBe32(hd, 0, 0x5244534B); // RDSK
    PutBe32(hd, 0x0C, 7);
    PutBe32(hd, 0x10, 512);
    PutBe32(hd, 0x18, 0xFFFFFFFF); // bad blocks
    PutBe32(hd, 0x1C, 1);          // partitions
    PutBe32(hd, 0x20, 3);          // filesystem headers
    PutBe32(hd, 0x24, 0xFFFFFFFF);
    PutBe32(hd, 0x40, 112);
    PutBe32(hd, 0x44, 32);
    PutBe32(hd, 0x48, 1);
    PutBe32(hd, 0x84, 63);
    PutBe32(hd, 0x88, 2);
    PutBe32(hd, 0x8C, 111);
    PutBe32(hd, 0x90, kCylBlocks);
    std::memcpy(&hd[0xA0], "PEEKABOOFUZZ DISK", 17);
    SealRdbBlock(hd, 0);

    const auto part = [&](uint32_t block, uint32_t next, const char* name, uint32_t lowCyl,
                          uint32_t highCyl, uint32_t dosType) {
        const size_t base = static_cast<size_t>(block) * kBlock;
        PutBe32(hd, base, 0x50415254); // PART
        PutBe32(hd, base + 0x0C, 7);
        PutBe32(hd, base + 0x10, next);
        PutBe32(hd, base + 0x14, 1);
        hd[base + 0x24] = static_cast<uint8_t>(std::strlen(name));
        std::memcpy(&hd[base + 0x25], name, std::strlen(name));
        const size_t env = base + 0x80;
        for (const auto& [i, v] : {std::pair<size_t, uint32_t>{0, 16},
                                   {1, 128},
                                   {3, 1},
                                   {4, 1},
                                   {5, 32},
                                   {6, 2},
                                   {9, lowCyl},
                                   {10, highCyl},
                                   {16, dosType}})
            PutBe32(hd, env + i * 4, v);
        SealRdbBlock(hd, block);
    };
    part(1, 2, "DH0", 2, 56, 0x444F5301);
    part(2, 0xFFFFFFFF, "DH1", 57, 111, 0x444F5300);

    PutBe32(hd, 3 * kBlock, 0x46534844); // FSHD
    PutBe32(hd, 3 * kBlock + 0x0C, 7);
    PutBe32(hd, 3 * kBlock + 0x10, 0xFFFFFFFF);
    PutBe32(hd, 3 * kBlock + 0x20, 0x444F5303);
    PutBe32(hd, 3 * kBlock + 0x24, (45u << 16) | 1);
    PutBe32(hd, 3 * kBlock + 0x48, 4); // LoadSeg list
    SealRdbBlock(hd, 3);
    PutBe32(hd, 4 * kBlock, 0x4C534547); // LSEG
    PutBe32(hd, 4 * kBlock + 0x0C, 7);
    PutBe32(hd, 4 * kBlock + 0x10, 0xFFFFFFFF);
    PutBe32(hd, 4 * kBlock + 0x14, 0x000003F3);
    SealRdbBlock(hd, 4);

    const auto ffs = BuildVolume(false, false, true, true);
    const auto ofs = BuildVolume(false, true, false, false);
    if (ffs.size() != 1760 * kBlock || ofs.size() != 1760 * kBlock)
        return false;
    std::copy(ffs.begin(), ffs.end(), hd.begin() + 2 * kCylBlocks * kBlock);
    std::copy(ofs.begin(), ofs.end(), hd.begin() + 57 * kCylBlocks * kBlock);

    std::vector<uint8_t> seed;
    Be32(seed, static_cast<uint32_t>(hd.size()));
    const auto records = SparseRecords(hd);
    seed.insert(seed.end(), records.begin(), records.end());
    bool ok = WriteFile(corpus / "hardfile" / "seed-rdb-two-volumes", seed);

    // No RDB: one FFS volume from block 0, the size of an HD floppy, in a file claiming 40 MB.
    const auto plain = BuildVolume(true, false, false, false);
    if (plain.empty())
        return false;
    seed.clear();
    Be32(seed, 40u * 1024 * 1024);
    const auto plainRecords = SparseRecords(plain);
    seed.insert(seed.end(), plainRecords.begin(), plainRecords.end());
    ok &= WriteFile(corpus / "hardfile" / "seed-no-rdb", seed);
    return ok;
}

bool MakeFrameHistory(const fs::path& corpus)
{
    adm::core::FrameHistory history;
    history.SetEnabled(true);
    history.SetKeyframeInterval(4);
    std::vector<uint8_t> blob = Pattern(2048, 5);
    for (uint64_t frame = 100; frame < 110; ++frame) {
        blob[frame % blob.size()] ^= 0x5A;
        blob[(frame * 37) % blob.size()] = static_cast<uint8_t>(frame);
        adm::core::FrameInput input;
        input.joypad[0] = static_cast<uint16_t>(frame & 3);
        input.mouseDeltaX = static_cast<int16_t>(frame % 5);
        if (frame == 103)
            input.keyEvents.push_back({0x41, true});
        history.Record(frame, blob, input);
    }
    if (!WriteFile(corpus / "frame_history" / "seed-ten-frames", history.Serialize()))
        return false;

    // The sticks and the pen: some frames with axes, some with a pen, some with both.
    adm::core::FrameHistory devices;
    devices.SetEnabled(true);
    devices.SetKeyframeInterval(3);
    for (uint64_t frame = 7; frame < 15; ++frame) {
        blob[(frame * 11) % blob.size()] ^= 0xA5;
        adm::core::FrameInput input;
        if (frame % 2 == 0)
            input.analog[frame % 4 == 0 ? 1 : 0][frame % 4] =
                static_cast<int16_t>(-32767 + 8000 * static_cast<int>(frame - 7));
        if (frame % 3 != 0)
            input.pen =
                adm::core::FrameInput::Pen{(frame - 7) / 8.0, 0.75, frame != 11, frame % 2 == 1};
        devices.Record(frame, blob, input);
    }
    return WriteFile(corpus / "frame_history" / "seed-sticks-and-pen", devices.Serialize());
}

bool MakeScenario(const fs::path& corpus)
{
    adm::core::ScenarioFile file;
    file.manifest.created = "2026-12-14T00:00:00Z";
    file.manifest.model = "a500";
    file.manifest.videoStandard = "PAL";
    file.manifest.frameCount = 6;
    file.manifest.userVariables["puae_model"] = "A500";
    for (int i = 0; i < 6; ++i) {
        adm::core::FrameInput input;
        input.joypad[1] = static_cast<uint16_t>(i);
        if (i == 2)
            input.keysDown.push_back(0x20);
        file.input.push_back(input);
    }
    file.golden.frames.push_back({});
    file.golden.ram.push_back({});
    if (!WriteFile(corpus / "scenario" / "seed-six-frames", file.Serialize()))
        return false;

    // A light pen in port 1 and the analog stick mouse on; sticks and pen in the frames.
    adm::core::ScenarioFile devices;
    devices.manifest = file.manifest;
    devices.manifest.frameCount = 4;
    devices.manifest.portDevices[1] = adm::core::PortDevice::LightPen;
    devices.manifest.analogMouse.stick = adm::core::AnalogMouseStick::Right;
    for (int i = 0; i < 4; ++i) {
        adm::core::FrameInput input;
        input.analog[0][2] = static_cast<int16_t>(i * 9000);
        input.analog[1][3] = static_cast<int16_t>(-i * 7000);
        input.pen = adm::core::FrameInput::Pen{0.2 * i, 1.0 - 0.2 * i, i != 3, i % 2 == 0};
        devices.input.push_back(input);
    }
    return WriteFile(corpus / "scenario" / "seed-sticks-and-pen", devices.Serialize());
}

using Sectors = std::vector<std::array<uint8_t, adm::core::AmigaMfmDecoder::kSectorSize>>;

Sectors TrackSectors(int sectors, uint8_t seed)
{
    Sectors out(static_cast<size_t>(sectors));
    for (size_t s = 0; s < out.size(); ++s)
        for (size_t i = 0; i < out[s].size(); ++i)
            out[s][i] = static_cast<uint8_t>(seed + s * 31 + i * 7);
    return out;
}

bool MakeMfmTracks(const fs::path& corpus)
{
    using adm::core::AmigaMfmDecoder;
    bool ok = WriteFile(corpus / "mfm_track" / "seed-standard",
                        AmigaMfmDecoder::EncodeStandardTrack(0, TrackSectors(11, 1)));
    ok &= WriteFile(corpus / "mfm_track" / "seed-writable",
                    AmigaMfmDecoder::EncodeWritableTrack(81, TrackSectors(11, 2)));
    auto partial = AmigaMfmDecoder::EncodeStandardTrack(3, TrackSectors(11, 3));
    partial.resize(partial.size() / 2);
    ok &= WriteFile(corpus / "mfm_track" / "seed-half", partial);
    return ok;
}

// An FDI cut down to its first two tracks (one cylinder), so the seed stays small.
std::vector<uint8_t> TwoTrackFdi(const std::vector<uint8_t>& adf, bool raw)
{
    auto fdi = adm::core::FdiConverter::BuildFromAdf(adf, raw);
    size_t end = 512;
    for (int t = 0; t < 2; ++t) {
        const uint8_t type = fdi[152 + t * 2];
        const uint8_t size = fdi[152 + t * 2 + 1];
        end +=
            type == 0x01 ? static_cast<size_t>(size & 15) * 512 : static_cast<size_t>(size) * 256;
    }
    fdi[142] = 0;
    fdi[143] = 0; // one cylinder
    fdi.resize(end);
    return fdi;
}

bool MakeFdi(const fs::path& corpus)
{
    std::vector<uint8_t> dd(1760 * kBlock);
    for (size_t i = 0; i < dd.size(); ++i)
        dd[i] = static_cast<uint8_t>(i * 3 + (i >> 9));
    std::vector<uint8_t> hd(3520 * kBlock);
    for (size_t i = 0; i < hd.size(); ++i)
        hd[i] = static_cast<uint8_t>(i * 5 + (i >> 9));
    bool ok = WriteFile(corpus / "fdi" / "seed-sectors", TwoTrackFdi(dd, false));
    ok &= WriteFile(corpus / "fdi" / "seed-raw-mfm", TwoTrackFdi(dd, true));
    ok &= WriteFile(corpus / "fdi" / "seed-hd", TwoTrackFdi(hd, false));
    return ok;
}

bool MakeExtAdf(const fs::path& corpus)
{
    using adm::core::AmigaMfmDecoder;
    const auto sectors = TrackSectors(11, 9);
    const auto mfm = AmigaMfmDecoder::EncodeWritableTrack(1, TrackSectors(11, 4));
    std::vector<uint8_t> f = {'U', 'A', 'E', '-', '1', 'A', 'D', 'F', 0, 0};
    Be16(f, 2);
    // Track 0: AmigaDOS sectors as such. Track 1: raw MFM.
    Be16(f, 0);
    Be16(f, 0);
    Be32(f, 11 * 512);
    Be32(f, 11 * 512 * 8);
    Be16(f, 0);
    Be16(f, 1);
    Be32(f, static_cast<uint32_t>(mfm.size()));
    Be32(f, static_cast<uint32_t>(mfm.size() * 8));
    for (const auto& s : sectors)
        f.insert(f.end(), s.begin(), s.end());
    f.insert(f.end(), mfm.begin(), mfm.end());
    return WriteFile(corpus / "ext_adf" / "seed-dos-and-raw", f);
}

// SCP flux for MFM cells: the interval between one 1-cell and the next, at 25 ns a tick and
// 2 us a cell.
std::vector<uint8_t> Flux(const std::vector<uint8_t>& mfm)
{
    std::vector<uint8_t> flux;
    uint32_t cells = 0;
    for (const uint8_t byte : mfm) {
        for (int bit = 7; bit >= 0; --bit) {
            ++cells;
            if ((byte >> bit) & 1) {
                Be16(flux, cells * 80);
                cells = 0;
            }
        }
    }
    return flux;
}

// SCP is 16 bits a flux reversal, so a whole track is ~85 KB: the seeds carry the start of a
// track (its first sectors) instead, and a second, tiny file with overflow entries and two
// revolutions.
std::vector<uint8_t> ScpFile(const std::vector<std::vector<uint8_t>>& revs)
{
    std::vector<uint8_t> f = {'S', 'C', 'P', 0x19, 0x04, static_cast<uint8_t>(revs.size()),
                              0,   0,   0,   0,    0,    0};
    Le32(f, 0);                // checksum, unchecked
    Le32(f, 16 + 168 * 4);     // track 0's TDH, straight after the table
    f.resize(16 + 168 * 4, 0); // the other 167 tracks absent
    f.insert(f.end(), {'T', 'R', 'K', 0});
    uint32_t rel = 4 + 12 * static_cast<uint32_t>(revs.size());
    for (const auto& rev : revs) {
        Le32(f, 8000000);                               // duration, ticks
        Le32(f, static_cast<uint32_t>(rev.size() / 2)); // entries
        Le32(f, rel);                                   // data, from the TDH
        rel += static_cast<uint32_t>(rev.size());
    }
    for (const auto& rev : revs)
        f.insert(f.end(), rev.begin(), rev.end());
    return f;
}

bool MakeScp(const fs::path& corpus)
{
    auto mfm = adm::core::AmigaMfmDecoder::EncodeWritableTrack(0, TrackSectors(11, 6));
    mfm.resize(2600); // the gap, then two sectors
    bool ok = WriteFile(corpus / "scp" / "seed-two-sectors", ScpFile({Flux(mfm)}));
    std::vector<uint8_t> odd;
    for (const uint16_t t : {80, 160, 0, 120, 240, 80, 0, 0, 7, 400, 80, 120})
        Be16(odd, t);
    ok &= WriteFile(corpus / "scp" / "seed-overflow", ScpFile({odd, odd}));
    return ok;
}

bool MakeGzip(const fs::path& corpus)
{
    std::vector<uint8_t> packed;
    std::string error;
    if (!adm::core::gzip::Compress(Pattern(6000, 2), packed, error))
        return false;
    bool ok = WriteFile(corpus / "gzip" / "seed-pattern", packed);
    if (!adm::core::gzip::Compress({}, packed, error))
        return false;
    ok &= WriteFile(corpus / "gzip" / "seed-empty", packed);
    return ok;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: fuzz_make_seeds <corpus-dir> [existing.adf...]\n");
        return 2;
    }
    const fs::path corpus = argv[1];

    bool ok = true;
    ok &= MakeVolume(corpus, "seed-ofs-dd", false, true, false, true);
    ok &= MakeVolume(corpus, "seed-ffs-dd", false, false, true, true);
    ok &= MakeVolume(corpus, "seed-ffs-hd", true, false, false, false);
    for (int i = 2; i < argc; ++i) {
        std::ifstream in(argv[i], std::ios::binary);
        std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
        ok &= WriteSparse(image, corpus, "seed-" + fs::path(argv[i]).stem().string());
    }
    ok &= MakeHardfile(corpus);
    ok &= MakeFrameHistory(corpus);
    ok &= MakeScenario(corpus);
    ok &= MakeMfmTracks(corpus);
    ok &= MakeFdi(corpus);
    ok &= MakeExtAdf(corpus);
    ok &= MakeScp(corpus);
    ok &= MakeGzip(corpus);
    return ok ? 0 : 1;
}

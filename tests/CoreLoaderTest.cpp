// The core factory (coreapi/CoreLoader.h): which kind a library is, its check and version, and
// making a core of it. The bundled PuAE always; a native core (the WinUAE fork's
// peekaboo_core.dll) when PEEKABOO_TEST_WINUAE_CORE names one.

#include "core/AmigaEmulator.h"
#include "core/CdMedia.h"
#include "core/coreapi/CoreLoader.h"
#include "core/coreapi/NativeMachine.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

namespace {

namespace pkc = adm::pkc;

std::string WinuaeCorePath()
{
    const char* path = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    return path ? std::string(path) : std::string{};
}

} // namespace

// Phase 5 F5: PuAE's own test (TheBundledPuaeIsAPuaeCore) went with it; what is no core is
// still refused, and named.
TEST(CoreLoader, WhatIsNoCoreIsRefused)
{
    std::string error;
    EXPECT_EQ(pkc::DetectCoreKind(nullptr), pkc::CoreKind::Unknown);
    EXPECT_EQ(pkc::OpenCoreLibrary("no-such-core", &error), nullptr);
    EXPECT_NE(error.find("no-such-core"), std::string::npos) << error;
}

TEST(CoreLoader, TheWinuaeCoreLoadsThroughTheFactory)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    ASSERT_TRUE(std::filesystem::is_regular_file(corePath)) << corePath;

    std::string error;
    EXPECT_TRUE(adm::AmigaEmulator::VerifyCore(corePath, error)) << error;

    void* library = pkc::OpenCoreLibrary(corePath, &error);
    ASSERT_NE(library, nullptr) << error;
    ASSERT_EQ(pkc::DetectCoreKind(library), pkc::CoreKind::Native);
    EXPECT_EQ(pkc::CheckCoreLibrary(library, pkc::CoreKind::Native), "");
    // The fork's own version string, not PuAE's.
    const std::string version = pkc::CoreLibraryVersion(library, pkc::CoreKind::Native);
    EXPECT_EQ(version.rfind("2.0.", 0), 0u) << version; // 2.0.0 at the cutover, then bumped
    EXPECT_NE(version.find("winuae"), std::string::npos) << version;
    EXPECT_EQ(adm::AmigaEmulator::ProbeVersion(corePath), version);

    const auto scratch = std::filesystem::temp_directory_path() / "peekaboo_coreloader_test";
    std::filesystem::create_directories(scratch);
    const std::string dir = scratch.string();
    const std::string systemDir = std::filesystem::absolute("emulation").string();
    PkcHost host{};
    host.size = sizeof(host);
    host.system_dir = systemDir.c_str();
    host.save_dir = dir.c_str();

    pkc::MadeCore made;
    ASSERT_EQ(pkc::MakeCore(library, pkc::CoreKind::Native, &host, made, &error), PKC_OK) << error;
    ASSERT_NE(made.api, nullptr);
    ASSERT_NE(made.core, nullptr);
    EXPECT_EQ(made.kind, pkc::CoreKind::Native);
    EXPECT_EQ(made.api->abi_major, static_cast<uint32_t>(PKC_ABI_MAJOR));
    EXPECT_LE(made.api->abi_minor, static_cast<uint32_t>(PKC_ABI_MINOR));

    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(made.api->get_caps(made.core, &caps), PKC_OK) << made.api->last_error();
    EXPECT_NE(caps.until_mask & (1u << PKC_UNTIL_FRAME_END), 0u);
    // One machine per library: WinUAE's state is global.
    EXPECT_EQ(caps.flags & PKC_CAP_MULTI_INSTANCE, 0u);
    pkc::MadeCore second;
    EXPECT_NE(pkc::MakeCore(library, pkc::CoreKind::Native, &host, second, &error), PKC_OK);

    made.api->destroy(made.core);
    // Destroyed, the library makes one again.
    pkc::MadeCore again;
    ASSERT_EQ(pkc::MakeCore(library, pkc::CoreKind::Native, &host, again, &error), PKC_OK) << error;
    again.api->destroy(again.core);
    pkc::CloseCoreLibrary(library);

    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
}

// A native core's machine, as .uae lines: the A500 preset is pkc_run's A500 (the fork's
// reference boot), with the host's drives and disk.
TEST(NativeMachine, TheA500IsPkcRunsA500)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = "C:/roms/kick34005.A500";
    machine.chipMemory = "1";
    machine.slowMemory = "2";
    machine.fastMemory = "0";
    machine.floppyTypes = {0, 0, -1, -1};
    machine.df0 = "C:/disks/a.adf";
    std::string unmapped = "x";
    const std::string text = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    for (const char* line :
         {"use_gui=no\n", "kickstart_rom_file=C:/roms/kick34005.A500\n", "chipset=ocs\n",
          "chipset_compatible=A500\n", "cpu_model=68000\n", "cpu_cycle_exact=true\n",
          "chipmem_size=1\n", "bogomem_size=2\n", "fastmem_size=0\n", "floppy0type=0\n",
          "floppy1type=0\n", "floppy2type=-1\n", "nr_floppies=2\n", "floppy0=C:/disks/a.adf\n",
          "sound_output=exact\n"})
        EXPECT_NE(text.find(line), std::string::npos) << line << " not in\n" << text;

    EXPECT_EQ(pkc::NativeKickstartName("A1200"), "kick40068.A1200");
    // The CDTV: PuAE's machine (Kickstart 1.3, the CDTV parts, no floppy drive).
    EXPECT_EQ(pkc::NativeKickstartName("CDTV"), "kick34005.A500");
    machine.modelId = "CDTV";
    machine.kickstartPath.clear();
    const std::string cdtv = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    EXPECT_EQ(cdtv.find("kickstart_rom_file"), std::string::npos);
    for (const char* line :
         {"chipset=ecs_agnus\n", "chipset_compatible=CDTV\n", "cdtvcd=true\n", "cdtvram=true\n",
          "cpu_model=68000\n", "floppy0type=-1\n", "nr_floppies=0\n"})
        EXPECT_NE(cdtv.find(line), std::string::npos) << line << " not in\n" << cdtv;
    EXPECT_EQ(cdtv.find("floppy0="), std::string::npos)
        << "a CDTV has no drive for " << machine.df0;

    // The CD32: PuAE's machine, its extended ROM and NVRAM, and no floppy drives.
    EXPECT_EQ(pkc::NativeKickstartName("CD32"), "kick40060.CD32");
    machine.modelId = "CD32";
    machine.kickstartPath = "C:/roms/kick40060.CD32";
    machine.extendedRomPath = "C:/roms/kick40060.CD32.ext";
    machine.flashPath = "C:/save/cd32.nvr";
    machine.chipMemory = "4";
    machine.slowMemory = "0";
    const std::string cd32 = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    for (const char* line :
         {"kickstart_ext_rom_file=C:/roms/kick40060.CD32.ext\n", "flash_file=C:/save/cd32.nvr\n",
          "chipset=aga\n", "chipset_compatible=CD32\n", "cd32cd=true\n", "cd32c2p=true\n",
          "cd32nvram=true\n", "cpu_model=68020\n", "cpu_24bit_addressing=true\n",
          "chipmem_size=4\n", "floppy0type=-1\n", "floppy1type=-1\n", "nr_floppies=0\n"})
        EXPECT_NE(cd32.find(line), std::string::npos) << line << " not in\n" << cd32;
    EXPECT_GT(cd32.find("cd32cd=true"), cd32.find("chipset_compatible=CD32"));

    // The CD32FR: the same CD32 (it was missing, so WinUAE built its default 68000 A500 around
    // the CD32 ROM), plus the preset's 8 MB of Fast RAM.
    EXPECT_EQ(pkc::NativeKickstartName("CD32FR"), "kick40060.CD32");
    machine.modelId = "CD32FR";
    machine.fastMemory = "8";
    const std::string cd32fr = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    for (const char* line :
         {"kickstart_ext_rom_file=C:/roms/kick40060.CD32.ext\n", "chipset_compatible=CD32\n",
          "cd32cd=true\n", "cd32c2p=true\n", "cd32nvram=true\n", "cpu_type=68ec020\n",
          "cpu_24bit_addressing=true\n", "fastmem_size=8\n", "nr_floppies=0\n"})
        EXPECT_NE(cd32fr.find(line), std::string::npos) << line << " not in\n" << cd32fr;
    EXPECT_EQ(cd32fr.find("cpu_24bit_addressing=false"), std::string::npos) << cd32fr;
    machine.modelId = "CD32";
    machine.fastMemory = "0";
    machine.extendedRomPath.clear();
    machine.flashPath.clear();

    // The RTG board (the third run's stretch): WinUAE's own rows, none at 0 MB.
    machine.rtgSize = "8";
    machine.rtgType = "PicassoII";
    const std::string rtg = pkc::NativeMachineLines(machine);
    EXPECT_NE(rtg.find("gfxcard_size=8\ngfxcard_type=PicassoII\n"), std::string::npos) << rtg;
    EXPECT_EQ(rtg.find("cpu_24bit_addressing=false"), std::string::npos) << "a Zorro II card";
    // A Zorro III board takes the 32-bit address space, as PuAE wrote it.
    for (const char* z3 : {"CV64_Z3", "MerlinZ3", "RainbowIII"}) {
        machine.rtgType = z3;
        EXPECT_NE(pkc::NativeMachineLines(machine).find("cpu_24bit_addressing=false\n"),
                  std::string::npos)
            << z3;
    }
    machine.rtgType.clear();
    EXPECT_NE(pkc::NativeMachineLines(machine).find(
                  "gfxcard_type=ZorroIII\ncpu_24bit_addressing=false\n"),
              std::string::npos);
    machine.rtgSize = "0";
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("gfxcard"), std::string::npos);
    machine.rtgSize.clear();
    // Zorro III Fast RAM: PuAE's two rows; none written for auto.
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("z3mem_size"), std::string::npos);
    machine.z3Memory = "16";
    EXPECT_NE(pkc::NativeMachineLines(machine).find("z3mem_size=16\ncpu_24bit_addressing=false\n"),
              std::string::npos);
    machine.z3Memory.clear();
    // The MMU: none on a 68000 whatever is asked, and none for auto; full and EC on an A4040.
    machine.mmuModel = "full";
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("mmu_model"), std::string::npos);
    machine.modelId = "A4040";
    EXPECT_NE(pkc::NativeMachineLines(machine).find("mmu_model=68040\n"), std::string::npos);
    machine.mmuModel = "ec";
    EXPECT_NE(pkc::NativeMachineLines(machine).find("mmu_model=68ec040\n"), std::string::npos);
    machine.modelId = "A4030";
    EXPECT_NE(pkc::NativeMachineLines(machine).find("mmu_model=68ec030\n"), std::string::npos);
    machine.mmuModel = "auto";
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("mmu_model"), std::string::npos);
    machine.modelId = "A500";
    machine.mmuModel.clear();
    // The chipset revisions: none written for auto; after the launch's rows, the bundle first.
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("; Peekaboo: the chipset revisions"),
              std::string::npos);
    machine.uaeText = "chipset=ocs\n";
    machine.chipset = "ecs";
    machine.chipsetCompatible = "A600";
    machine.agnusModel = "velvet";
    machine.agnusSize = "1m";
    machine.deniseModel = "a1000_noehb";
    {
        const std::string text = pkc::NativeMachineLines(machine);
        const size_t launch = text.find("chipset=ocs\n");
        const size_t rows = text.find("; Peekaboo: the chipset revisions\nchipset_compatible=A600\n"
                                      "chipset=ecs\nagnusmodel=velvet\nagnussize=1m\n"
                                      "denisemodel=a1000_noehb\n");
        EXPECT_NE(rows, std::string::npos) << text;
        EXPECT_LT(launch, rows);
    }
    machine.uaeText.clear();
    machine.chipset.clear();
    machine.chipsetCompatible.clear();
    machine.agnusModel.clear();
    machine.agnusSize.clear();
    machine.deniseModel.clear();
    // The CPU's emulation: PuAE's four rows, after the model row's; none for exact.
    machine.cpuCompatibility = "compatible";
    {
        const std::string text = pkc::NativeMachineLines(machine);
        const size_t rows = text.find("cpu_compatible=true\ncpu_cycle_exact=false\n"
                                      "cpu_memory_cycle_exact=false\nblitter_cycle_exact=false\n");
        EXPECT_NE(rows, std::string::npos) << text;
        EXPECT_GT(rows, text.find("cpu_cycle_exact=true\n")) << "after the model row's";
    }
    machine.cpuCompatibility = "normal";
    EXPECT_NE(
        pkc::NativeMachineLines(machine).find("cpu_compatible=false\ncpu_cycle_exact=false\n"),
        std::string::npos);
    machine.cpuCompatibility = "memory";
    EXPECT_NE(pkc::NativeMachineLines(machine).find(
                  "cpu_memory_cycle_exact=true\nblitter_cycle_exact=true\n"),
              std::string::npos);
    machine.cpuCompatibility.clear();
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("cpu_cycle_exact=false"), std::string::npos);
    // The network: PuAE's rows, none by default.
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("bsdsocket_emu"), std::string::npos);
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("a2065"), std::string::npos);
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("sana2"), std::string::npos);
    machine.bsdsocket = true;
    machine.a2065 = "slirp_inbound";
    machine.sana2 = true;
    {
        const std::string text = pkc::NativeMachineLines(machine);
        EXPECT_NE(text.find("bsdsocket_emu=true\n"), std::string::npos) << text;
        EXPECT_NE(text.find("a2065_rom_file=:ENABLED\na2065_rom_options=slirp_inbound\n"),
                  std::string::npos)
            << text;
        EXPECT_NE(text.find("sana2=true\n"), std::string::npos) << text;
    }
    machine.bsdsocket = false;
    machine.a2065.clear();
    machine.sana2 = false;

    // The freezer cartridge: the built-in HRTMon by name, any other by its ROM image.
    machine.cartridge = "hrtmon";
    EXPECT_NE(pkc::NativeMachineLines(machine).find("cart_internal=hrtmon\n"), std::string::npos);
    machine.cartridge = "C:/assets/cartridges/action-replay-5.rom";
    EXPECT_NE(pkc::NativeMachineLines(machine).find(
                  "cart_file=C:/assets/cartridges/action-replay-5.rom\n"),
              std::string::npos);
    machine.cartridge.clear();
    EXPECT_EQ(pkc::NativeMachineLines(machine).find("cart_"), std::string::npos);

    // A launch's .uae (hard drives, host directories) comes before the machine, whose rows win
    // (phase 5's B6, Q6); its drives stay.
    machine.modelId = "A1200";
    machine.uaeText = "hardfile2=ro,DH0:\"C:/hd/wb.hdf\",32,1,2,512,0,,uae0\nkickstart_rom_file=x";
    const std::string withHd = pkc::NativeMachineLines(machine, &unmapped);
    const size_t hd = withHd.find("hardfile2=ro,DH0:");
    ASSERT_NE(hd, std::string::npos) << withHd;
    EXPECT_LT(hd, withHd.find("chipset=aga\n"));
    EXPECT_LT(withHd.find("kickstart_rom_file=x\n"), withHd.find("floppy0type="));
    EXPECT_TRUE(pkc::IsUaeConfigPath("C:/tmp/launch.UAE"));
    EXPECT_FALSE(pkc::IsUaeConfigPath("C:/tmp/disk.adf"));

    EXPECT_TRUE(pkc::IsFloppyImagePath("x/Disk.ADF"));
    EXPECT_TRUE(pkc::IsFloppyImagePath("x/game.ipf"));
    EXPECT_FALSE(pkc::IsFloppyImagePath("x/system.hdf"));
    EXPECT_FALSE(pkc::IsFloppyImagePath("x/peekaboo.uae"));
    EXPECT_FALSE(pkc::IsFloppyImagePath("noext"));
}

// A CD32's and CDTV's NVRAM (phase 5 F8): cd32.nvr and cdtv.nvr in the save folder, PuAE's
// puae_libretro.nvr and puae_libretro_cdtv.nvr copied to them once, never over them.
// Every model in Emulator > Configurations, and so every custom configuration (each names one of
// them, and an unknown one is refused), is a machine the native core can build: a row with its
// Kickstart, chipset and CPU, the CD parts for a CD machine, and a CPU its Kickstart runs on.
// CD32FR had no row, and WinUAE built its default 68000 A500 around the CD32's Kickstart 3.1.
TEST(NativeMachine, EveryModelIsAMachineTheCoreBuilds)
{
    for (const auto& info : adm::GetAllAmigaModels()) {
        SCOPED_TRACE(info.id);
        const std::string kickstart(pkc::NativeKickstartName(info.id));
        EXPECT_FALSE(kickstart.empty()) << "no row in NativeMachine.cpp's kRows";

        // The menu's preset names the same Kickstart.
        auto emulator = std::make_unique<adm::AmigaEmulator>(); // ~5 MB: not on the stack
        ASSERT_TRUE(emulator->SelectModelPreset(info.model));
        EXPECT_EQ(emulator->ResolveCoreVariable("puae_kickstart"), kickstart);

        pkc::NativeMachine machine;
        machine.modelId = info.id;
        std::string unmapped;
        const std::string lines = pkc::NativeMachineLines(machine, &unmapped);
        EXPECT_EQ(unmapped.find("model"), std::string::npos) << unmapped;
        EXPECT_NE(lines.find("chipset_compatible="), std::string::npos) << lines;
        EXPECT_NE(lines.find("cpu_model="), std::string::npos) << lines;
        const bool cdParts = lines.find("cd32cd=true") != std::string::npos ||
                             lines.find("cdtvcd=true") != std::string::npos;
        EXPECT_EQ(cdParts, adm::core::MachineRoms::IsCdMachine(info.id)) << lines;
        // Kickstart 3.x (kick40xxx) needs a 68020 or later.
        if (kickstart.rfind("kick40", 0) == 0)
            EXPECT_EQ(lines.find("cpu_model=68000\n"), std::string::npos) << lines;
    }
}

// F75: the options a power-on reads, after the model row's. The CPU brings an FPU row (WinUAE's
// cpu_model= row clears the FPU) and its address width; auto writes nothing.
TEST(NativeMachine, ThePowerOnOptionsFollowTheModelRow)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    const auto lines = [&] { return pkc::NativeMachineLines(machine); };
    const auto after = [&](const std::string& text, const char* row) {
        const size_t at = text.find(row);
        EXPECT_NE(at, std::string::npos) << row << " not in\n" << text;
        EXPECT_GT(at, text.find("cpu_compatible=true\n")) << row << " is before the model row";
    };
    const std::string plain = lines();
    machine.cpuModel = machine.fpuModel = "auto";
    machine.videoStandard = "PAL auto";
    machine.soundBoard = "disabled";
    EXPECT_EQ(lines(), plain) << "auto writes nothing";

    machine.cpuModel = "68030";
    std::string text = lines();
    after(text, "cpu_model=68030\ncpu_24bit_addressing=false\n");
    EXPECT_EQ(text.find("fpu_model="), std::string::npos) << "the A500 has none to carry over";
    EXPECT_EQ(pkc::NativeCpuModel(machine), 68030);
    machine.fpuModel = "68882";
    after(lines(), "cpu_model=68030\ncpu_24bit_addressing=false\nfpu_model=68882\n");
    machine.cpuModel = "68060";
    machine.fpuModel = "cpu";
    after(lines(), "cpu_model=68060\ncpu_24bit_addressing=false\nfpu_model=68060\n");
    // The MMU follows the CPU the options give, not the row's 68000.
    machine.mmuModel = "full";
    EXPECT_NE(lines().find("mmu_model=68060\n"), std::string::npos);
    machine.mmuModel.clear();
    // The A4040's own FPU, carried to the CPU that replaces its 68040; none on a 68000.
    machine.modelId = "A4040";
    machine.fpuModel = "auto";
    machine.cpuModel = "68030";
    after(lines(), "cpu_model=68030\ncpu_24bit_addressing=false\nfpu_model=68882\n");
    machine.cpuModel = "68000";
    text = lines();
    EXPECT_NE(text.find("cpu_model=68000\ncpu_24bit_addressing=true\n"), std::string::npos);
    EXPECT_EQ(text.find("fpu_model=68882"), std::string::npos) << text;
    machine.cpuModel = "68040"; // the row's own: nothing to change
    EXPECT_EQ(lines().find("cpu_model=68040\ncpu_24bit"), std::string::npos);
    machine.fpuModel = "0";
    after(lines(), "fpu_model=0\n");
    machine = {};
    machine.modelId = "A500";

    machine.videoStandard = "NTSC";
    after(lines(), "ntsc=true\n");
    machine.videoStandard = "PAL";
    after(lines(), "ntsc=false\n");
    machine.videoStandard.clear();
    machine.soundBoard = "toccata";
    after(lines(), "toccata_rom_file=:ENABLED\n");
    machine.soundBoard = "uaesnd_z3";
    after(lines(), "uaesnd_z3_rom_file=:ENABLED\n");
    machine.soundBoard.clear();
    machine.flickerFixer = true;
    after(lines(), "gfx_flickerfixer=true\n");
    machine.cdSpeed = "0";
    after(lines(), "cd_speed=0\n");

    std::string unmapped;
    machine.cpuModel = "68008";
    machine.soundBoard = "sb16";
    (void)pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_NE(unmapped.find("puae_cpu_model 68008"), std::string::npos) << unmapped;
    EXPECT_NE(unmapped.find("puae_sound_board sb16"), std::string::npos) << unmapped;
}

// F75: the options a running machine takes, in WinUAE's terms, written at configure and sent
// again by apply_config. The drive volume is an attenuation; an empty drive is silent when muted.
TEST(NativeMachine, TheLiveOptionsAreWinuaesRows)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    EXPECT_EQ(pkc::NativeLiveLines(machine), "") << "nothing set, no rows";
    pkc::NativeLive& live = machine.live;
    live.collisionLevel = "full";
    live.blits = "waiting";
    live.stereoSeparation = "70%";
    live.interpolation = "sinc";
    live.soundFilter = "off";
    live.soundFilterType = "auto";
    live.cdVolume = "80%";
    live.floppySpeed = "0";
    live.floppySoundAttenuation = 80;
    live.floppySoundEmptyMute = true;
    std::string unmapped = "x";
    unmapped.clear();
    const std::string text = pkc::NativeLiveLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    for (const char* row :
         {"collision_level=full\n", "immediate_blits=false\nwaiting_blits=automatic\n",
          "sound_stereo_separation=7\n", "sound_interpol=sinc\n", "sound_filter=off\n",
          "sound_filter_type=standard\n", "sound_volume_cd=20\n", "floppy_speed=0\n",
          "floppy0sound=1\nfloppy0soundvolume_disk=80\n"
          "floppy0soundvolume_empty=100\n",
          "floppy3sound=1\nfloppy3soundvolume_disk=80\nfloppy3soundvolume_empty=100\n"})
        EXPECT_NE(text.find(row), std::string::npos) << row << " not in\n" << text;
    // The whole machine's text carries them, after the sound rows.
    const std::string all = pkc::NativeMachineLines(machine);
    EXPECT_NE(all.find("sound_output=exact\nsound_channels=stereo\nsound_frequency=44100\n" + text),
              std::string::npos)
        << all;
    EXPECT_EQ(all.find("floppy_speed=100"), std::string::npos) << "the option's, not a fixed 1x";

    machine.modelId = "A1200"; // AGA: the A1200's filter
    EXPECT_NE(pkc::NativeLiveLines(machine).find("sound_filter_type=enhanced\n"),
              std::string::npos);
    machine.chipset = "ecs"; // the chipset option over the model's
    EXPECT_NE(pkc::NativeLiveLines(machine).find("sound_filter_type=standard\n"),
              std::string::npos);
    live.blits = "immediate";
    live.floppySoundAttenuation = 100;
    live.floppySoundEmptyMute = false;
    const std::string off = pkc::NativeLiveLines(machine);
    EXPECT_NE(off.find("immediate_blits=true\nwaiting_blits=disabled\n"), std::string::npos);
    EXPECT_NE(off.find("floppy1sound=0\nfloppy1soundvolume_disk=100\n"
                       "floppy1soundvolume_empty=100\n"),
              std::string::npos)
        << off;
    live.stereoSeparation = "75";
    live.collisionLevel = "most";
    (void)pkc::NativeLiveLines(machine, &unmapped);
    EXPECT_NE(unmapped.find("puae_sound_stereo_separation 75"), std::string::npos) << unmapped;
    EXPECT_NE(unmapped.find("puae_collision_level most"), std::string::npos) << unmapped;
}

// F75: Frame Skip shows one frame, then leaves `n` unshown; 0 shows them all.
TEST(NativeMachine, FrameSkipShowsOneFrameInNPlusOne)
{
    const auto pattern = [](int skip) {
        int skipped = 0;
        std::string shown;
        for (int i = 0; i < 7; ++i)
            shown += adm::AmigaEmulator::FrameSkipPresents(skip, skipped) ? 'x' : '.';
        return shown;
    };
    EXPECT_EQ(pattern(0), "xxxxxxx");
    EXPECT_EQ(pattern(1), ".x.x.x.");
    EXPECT_EQ(pattern(2), "..x..x.");
}

// F75: a disc's own NVRAM is named for the disc the launch .uae puts in the drive.
TEST(NativeMachine, EachDiscHasItsOwnNvram)
{
    using adm::AmigaEmulator;
    EXPECT_EQ(AmigaEmulator::CdImageName("scsi=true\ncdimage0=\"C:/CDs/Banshee (1994).cue\",\n"),
              "Banshee (1994)");
    EXPECT_EQ(AmigaEmulator::CdImageName("cdimage0=D:\\cd32\\Zool.iso,delay\n"), "Zool");
    EXPECT_EQ(AmigaEmulator::CdImageName("cdimage0=\\\\nas\\cds\\Zool.iso,\n"), "Zool");
    EXPECT_EQ(AmigaEmulator::CdImageName("cdimage0=a.iso\ncdimage0=\"C:/x/b|c?.cue\",\n"), "b_c_");
    EXPECT_EQ(AmigaEmulator::CdImageName("cpu_model=68020\n"), "");
    const std::filesystem::path dir = "nv";
    EXPECT_EQ(AmigaEmulator::NvramPath(dir, false, "Zool"), dir / "Zool.cd32.nvr");
    EXPECT_EQ(AmigaEmulator::NvramPath(dir, true, "Zool"), dir / "Zool.cdtv.nvr");
}

TEST(NativeMachine, TheNvramCarriesOverFromPuaes)
{
    const auto dir = std::filesystem::temp_directory_path() / "pk_nvram_carry_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto write = [&](const char* name, const std::string& text) {
        std::ofstream(dir / name, std::ios::binary) << text;
    };
    auto read = [&](const char* name) {
        std::ifstream in(dir / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    EXPECT_EQ(adm::AmigaEmulator::NvramPath(dir, false), dir / "cd32.nvr");
    EXPECT_FALSE(std::filesystem::exists(dir / "cd32.nvr")) << "nothing to carry";

    write("puae_libretro.nvr", "cd32 settings");
    write("puae_libretro_cdtv.nvr", "cdtv settings");
    EXPECT_EQ(adm::AmigaEmulator::NvramPath(dir, false), dir / "cd32.nvr");
    EXPECT_EQ(read("cd32.nvr"), "cd32 settings");
    EXPECT_EQ(adm::AmigaEmulator::NvramPath(dir, true), dir / "cdtv.nvr");
    EXPECT_EQ(read("cdtv.nvr"), "cdtv settings");

    // Once there, the machine's own file stays.
    write("cd32.nvr", "newer");
    (void)adm::AmigaEmulator::NvramPath(dir, false);
    EXPECT_EQ(read("cd32.nvr"), "newer");
    std::filesystem::remove_all(dir);
}

// A profile's base .uae against the options (phase 5's B6, Adam's Q6): the file comes first
// and the machine's rows after it, so each key the options set is the options' (WinUAE takes a
// key's last row). What the options leave on auto, the file keeps; its drives stay.
TEST(NativeMachine, TheOptionsWinOverTheLaunchsUae)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = "C:/roms/kick34005.A500";
    machine.chipMemory = "1";
    machine.uaeText = "kickstart_rom_file=C:/other/kick.rom\ncpu_model=68020\nchipmem_size=4\n"
                      "bogomem_size=7\nfilesystem2=rw,DH0:Work:\"C:/work\",0\n";
    const std::string text = pkc::NativeMachineLines(machine);
    const auto last = [&](const std::string& key) {
        const size_t at = text.rfind("\n" + key + "=");
        if (at == std::string::npos)
            return std::string{};
        const size_t start = at + 1;
        return text.substr(start, text.find('\n', start) - start);
    };
    EXPECT_EQ(last("kickstart_rom_file"), "kickstart_rom_file=C:/roms/kick34005.A500") << text;
    EXPECT_EQ(last("cpu_model"), "cpu_model=68000");
    EXPECT_EQ(last("chipmem_size"), "chipmem_size=1");
    EXPECT_EQ(last("bogomem_size"), "bogomem_size=7") << "slow RAM on auto: the file's";
    EXPECT_NE(text.find("filesystem2=rw,DH0:Work:"), std::string::npos);
    EXPECT_EQ(text.rfind("; Peekaboo: the launch's .uae\n", 0), 0u) << "the file first";
}

// The picture: PuAE's options as peekaboo.picture.* keys, and WinUAE's buffer at the resolution
// and line mode PuAE starts with (Q4, Q5).
TEST(NativeMachine, ThePictureIsPuaesWindow)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    std::string unmapped = "x";
    const std::string text = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    for (const char* line :
         {"gfx_resolution=hires\n", "gfx_linemode=none\n", "gfx_center_horizontal=none\n",
          "peekaboo.picture.resolution=auto\n", "peekaboo.picture.vresolution=auto\n",
          "peekaboo.picture.crop=disabled\n", "peekaboo.picture.crop_mode=both\n",
          "peekaboo.picture.crop_delay=enabled\n", "peekaboo.picture.horizontal_pos=auto\n",
          "peekaboo.picture.vertical_pos=auto\n"})
        EXPECT_NE(text.find(line), std::string::npos) << line << " not in\n" << text;
    EXPECT_EQ(text.find("gfx_filter_autoscale"), std::string::npos);

    machine.picture.resolution = "superhires";
    machine.picture.vresolution = "double";
    machine.picture.crop = "small";
    machine.picture.cropMode = "16:9";
    machine.picture.horizontalPos = "-12";
    const std::string fine = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    EXPECT_NE(fine.find("gfx_resolution=superhires\n"), std::string::npos);
    EXPECT_NE(fine.find("gfx_linemode=double\n"), std::string::npos);
    EXPECT_NE(fine.find("peekaboo.picture.crop=small\n"), std::string::npos);
    EXPECT_NE(fine.find("peekaboo.picture.crop_mode=16:9\n"), std::string::npos);
    EXPECT_NE(fine.find("peekaboo.picture.horizontal_pos=-12\n"), std::string::npos);

    // Lores is never line-doubled (PuAE's rule).
    machine.picture.resolution = "lores";
    EXPECT_NE(pkc::NativeMachineLines(machine).find("gfx_linemode=none\n"), std::string::npos);

    // A value the core doesn't take is left out and named; the core's default holds.
    machine.picture.crop = "sideways";
    machine.picture.verticalPos = "up";
    const std::string odd = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "puae_crop sideways, puae_vertical_pos up");
    EXPECT_EQ(odd.find("peekaboo.picture.crop="), std::string::npos);

    // The live push carries the keys alone.
    const std::string keys = pkc::NativePictureKeys(pkc::NativePicture{});
    EXPECT_EQ(keys.find("gfx_"), std::string::npos);
    EXPECT_EQ(keys.rfind("peekaboo.picture.", 0), 0u);

    // A launch's own gfx_ lines come first; the options' after them win (Q6).
    machine.picture = pkc::NativePicture{};
    machine.uaeText = "gfx_resolution=lores\n";
    const std::string own = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_LT(own.find("gfx_resolution=lores"), own.find("gfx_resolution=hires"));
}

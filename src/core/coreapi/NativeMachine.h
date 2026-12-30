#pragma once

// NativeMachine.h - the machine as .uae lines, for a native core (the WinUAE fork). PuAE is told
// the machine through its puae_* options and the content it boots; a native core takes a .uae
// text instead. Phase 1's table (winuae-migration.md) starts here, with only what a first boot
// needs: the Kickstart, the chipset and CPU of each model preset, the memory, the floppy drives
// and the disk in DF0. The rest of the host's options (RTG, CD, hard drives, the chipset and
// display settings) are phase 1's.

#include <array>
#include <string>
#include <string_view>

namespace adm::pkc {

// The picture, as the host's PuAE options say (puae_video_resolution, puae_video_vresolution,
// puae_crop, puae_crop_mode, puae_crop_delay, puae_horizontal_pos, puae_vertical_pos), in PuAE's
// values: the core hands over PuAE's window of the frame, cropped and centred as PuAE does, so
// that screenshots, the raster overlay and the sprite boxes land where they do on PuAE.
struct NativePicture
{
    std::string resolution = "auto";  // auto (hires, super-hires when the screen is), lores, ...
    std::string vresolution = "auto"; // auto (single, double when the screen is laced), ...
    std::string crop = "disabled";
    std::string cropMode = "both";
    std::string cropDelay = "enabled";
    std::string horizontalPos = "auto"; // auto or -40..40
    std::string verticalPos = "auto";   // auto or -26..70
};

// The options a running machine takes (F75), in the values EmulatorOptions.cpp gives them:
// written at configure, and sent again through apply_config when one changes. An empty value
// writes no row (WinUAE's default, or the launch .uae's, stands).
struct NativeLive
{
    std::string collisionLevel;   // puae_collision_level: none, sprites, playfields, full
    std::string blits;            // puae_immediate_blits: false, waiting, immediate
    std::string stereoSeparation; // puae_sound_stereo_separation: "0%" .. "100%"
    std::string interpolation;    // puae_sound_interpol: none, anti, sinc, rh, crux
    std::string soundFilter;      // puae_sound_filter: emulated, off, on
    std::string soundFilterType;  // puae_sound_filter_type: auto (the chipset's), standard, ...
    std::string cdVolume;         // puae_sound_volume_cd: "0%" .. "100%"
    std::string floppySpeed;      // puae_floppy_speed: 100, 200, 400, 800, 0 (turbo)
    // The drive sounds (puae_floppy_sound): an attenuation, 100 silent; -1 writes no row.
    int floppySoundAttenuation = -1;
    bool floppySoundEmptyMute = false; // puae_floppy_sound_empty_mute: an empty drive is silent
};

struct NativeMachine
{
    std::string modelId;       // AmigaModelInfo::id: "A500", "A1200", ...
    std::string kickstartPath; // empty: the core's own (WinUAE's built-in AROS ROM)
    // A CD32's: its extended ROM (empty when the Kickstart is the 1 MB combined dump) and the
    // NVRAM file. Empty: none.
    std::string extendedRomPath, flashPath;
    // The freezer cartridge: "hrtmon" (WinUAE's built-in one), a ROM image's path, or empty
    // for none. Mapped at power-on, as PuAE's puae_cartridge (patch 1600).
    std::string cartridge;
    // The preset's memory, in the units PuAE and .uae share (chipmem_size: 512 KB blocks,
    // bogomem_size: 256 KB blocks, fastmem_size: MB). Empty: the core's default.
    std::string chipMemory, slowMemory, fastMemory;
    // The RTG board, as PuAE's puae_gfxcard_size (MB, "0" or empty: none) and _type (uaegfx's
    // "ZorroII"/"ZorroIII" or an emulated card's name, WinUAE's gfxboard config names).
    std::string rtgSize, rtgType;
    // Zorro III Fast RAM, PuAE's puae_z3mem_size in MB ("0" too); empty: auto, the model's. As
    // PuAE, any value takes the CPU off 24-bit addressing.
    std::string z3Memory;
    // The MMU, PuAE's puae_mmu_model: "full" or "ec" on a 68030 or later (core-api.md F52 (c));
    // anything else, PuAE's "auto" too, leaves the rows' none.
    std::string mmuModel;
    // The chipset revisions (PuAE's 1190, the finishing run's part D1): empty for auto, else
    // WinUAE's names, which are the options' own.
    std::string chipset, chipsetCompatible, agnusModel, agnusSize, deniseModel;
    // The CPU's emulation (PuAE's puae_cpu_compatibility, the finishing run's part D3): "normal",
    // "compatible" or "memory" write PuAE's four rows; empty (the option's default, "exact")
    // keeps the model row's.
    std::string cpuCompatibility;
    // The network (PuAE's 1230/1240, the finishing run's part E3): bsdsocket.library, the A2065 on
    // SLIRP's NAT ("slirp" or "slirp_inbound"; empty for none) and uaenet.device. Power-on rows.
    bool bsdsocket = false;
    std::string a2065;
    bool sana2 = false;
    // The options a power-on reads (F75), the host's values; empty, or the option's auto, keeps
    // the model row's. cpuModel 68000..68060; fpuModel "0" (none), 68881, 68882 or "cpu" (a
    // 68040's or 68060's own); videoStandard PAL or NTSC ("PAL auto": the row's); soundBoard
    // toccata, prelude, prelude1200, uaesnd_z2 or uaesnd_z3 ("disabled": none); cdSpeed 100
    // (real) or 0 (turbo).
    std::string cpuModel, fpuModel, videoStandard, soundBoard, cdSpeed;
    bool flickerFixer = false; // puae_gfx_flickerfixer: WinUAE's scandoubler
    NativeLive live;
    std::array<int, 4> floppyTypes{0, -1, -1, -1}; // -1 none, 0 3.5" DD, 1 3.5" HD
    std::string df0;                               // a floppy image to boot, or empty
    NativePicture picture;
    // A .uae the host wrote for this launch (HostMountService: hard drives, host directories,
    // a CD image, WHDLoad's volumes), given after the machine's lines so that it wins, as the
    // content .uae does on PuAE. Empty: none.
    std::string uaeText;
};

// The .uae text. `unmapped` (optional) is set to what the table has no row for, empty if
// nothing.
std::string NativeMachineLines(const NativeMachine& machine, std::string* unmapped = nullptr);

// The rows of machine.live, for configure (NativeMachineLines writes them) and for apply_config
// while the machine runs. A value the table has no row for is left out and named in `unmapped`.
std::string NativeLiveLines(const NativeMachine& machine, std::string* unmapped = nullptr);

// The CPU the machine gets: machine.cpuModel's, else the model row's (68000 .. 68060), 0 for a
// model with no row.
int NativeCpuModel(const NativeMachine& machine);

// The picture's peekaboo.picture.* lines, for configure and for apply_config while the machine
// runs. A value the core doesn't take is left out (its default holds) and named in `unmapped`.
std::string NativePictureKeys(const NativePicture& picture, std::string* unmapped = nullptr);

// The Kickstart file the model preset names (PuAE's names, in the ROM folder), or empty.
std::string_view NativeKickstartName(std::string_view modelId);

// A path a floppy drive takes (ADF, ADZ, DMS, IPF, SCP, FDI), not a hard drive or a .uae.
bool IsFloppyImagePath(std::string_view path);

// A .uae configuration file.
bool IsUaeConfigPath(std::string_view path);

} // namespace adm::pkc

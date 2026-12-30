#include "NativeMachine.h"

#include <algorithm>
#include <cctype>
#include <initializer_list>

namespace adm::pkc {
namespace {

struct ModelRow
{
    std::string_view id;
    std::string_view kickstart; // as SelectModelPreset names it
    std::string_view lines;     // chipset and CPU
    bool cd = false;            // a CD machine: no floppy drives, an extended ROM, NVRAM
};

// The 68000 machines run cycle-exact, as pkc_run's A500 does; the rest are left at WinUAE's
// "compatible" CPU. Only the A500 rows are checked against a boot so far.
#define PKC_CPU_68000_CE                                                                           \
    "cpu_type=68000\ncpu_model=68000\ncpu_speed=real\ncpu_compatible=true\n"                       \
    "cpu_cycle_exact=true\ncpu_memory_cycle_exact=true\nblitter_cycle_exact=true\n"
#define PKC_CPU_EC020                                                                              \
    "cpu_type=68ec020\ncpu_model=68020\ncpu_24bit_addressing=true\ncpu_compatible=true\n"
#define PKC_CPU_030                                                                                \
    "cpu_type=68030\ncpu_model=68030\nfpu_model=68882\ncpu_24bit_addressing=false\n"               \
    "cpu_compatible=true\n"
#define PKC_CPU_040                                                                                \
    "cpu_type=68040\ncpu_model=68040\nfpu_model=68040\ncpu_24bit_addressing=false\n"               \
    "cpu_compatible=true\n"
#define PKC_CD32                                                                                   \
    "chipset=aga\nchipset_compatible=CD32\ncd32cd=true\ncd32c2p=true\ncd32nvram=true\n"            \
    "chipmem_size=4\n" PKC_CPU_EC020

const ModelRow kRows[] = {
    {"A500OG", "kick34005.A500", "chipset=ocs\nchipset_compatible=A500\n" PKC_CPU_68000_CE},
    {"A500", "kick34005.A500", "chipset=ocs\nchipset_compatible=A500\n" PKC_CPU_68000_CE},
    {"A2000OG", "kick34005.A500", "chipset=ocs\nchipset_compatible=A2000\n" PKC_CPU_68000_CE},
    {"A500+", "kick37175.A500", "chipset=ecs\nchipset_compatible=A500+\n" PKC_CPU_68000_CE},
    {"A2000", "kick37175.A500", "chipset=ecs\nchipset_compatible=A2000\n" PKC_CPU_68000_CE},
    {"A600", "kick37350.A600", "chipset=ecs\nchipset_compatible=A600\n" PKC_CPU_68000_CE},
    {"A1200OG", "kick40068.A1200", "chipset=aga\nchipset_compatible=A1200\n" PKC_CPU_EC020},
    {"A1200", "kick40068.A1200", "chipset=aga\nchipset_compatible=A1200\n" PKC_CPU_EC020},
    {"A4030", "kick40068.A4000", "chipset=aga\nchipset_compatible=A4000\n" PKC_CPU_030},
    {"A4040", "kick40068.A4000", "chipset=aga\nchipset_compatible=A4000\n" PKC_CPU_040},
    {"A4040RTG", "kick40068.A4000", "chipset=aga\nchipset_compatible=A4000\n" PKC_CPU_040},
    // PuAE's CD32: a 68EC020 with 2 MB of Chip RAM and no drives. chipset_compatible=CD32
    // applies WinUAE's CD32 chipset defaults; the CD32 parts (Akiko's CD drive, its chunky to
    // planar converter, the NVRAM) are named after it, so that they are on whatever it did.
    // PuAE's CDTV: Kickstart 1.3 with the CDTV's extended ROM, an ECS Agnus, 1 MB of Chip RAM,
    // the CD drive and its NVRAM, and no floppy drive (PuAE's floppy0type=-1).
    {"CDTV", "kick34005.A500",
     "chipset=ecs_agnus\nchipset_compatible=CDTV\ncdtvcd=true\ncdtvram=true\nchipmem_size=2\n"
     "bogomem_size=0\n" PKC_CPU_68000_CE,
     true},
    {"CD32", "kick40060.CD32", PKC_CD32, true},
    // PuAE's CD32FR: the same CD32 with 8 MB of Fast RAM, which the preset's fastmem_size adds.
    {"CD32FR", "kick40060.CD32", PKC_CD32, true},
};

#undef PKC_CPU_68000_CE
#undef PKC_CPU_EC020
#undef PKC_CPU_030
#undef PKC_CPU_040
#undef PKC_CD32

const ModelRow* FindRow(std::string_view id)
{
    for (const ModelRow& row : kRows)
        if (row.id == id)
            return &row;
    return nullptr;
}

std::string Lower(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

} // namespace

std::string_view NativeKickstartName(std::string_view modelId)
{
    const ModelRow* row = FindRow(modelId);
    return row ? row->kickstart : std::string_view{};
}

bool IsFloppyImagePath(std::string_view path)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos)
        return false;
    const std::string ext = Lower(path.substr(dot + 1));
    return ext == "adf" || ext == "adz" || ext == "dms" || ext == "ipf" || ext == "scp" ||
           ext == "fdi";
}

bool IsUaeConfigPath(std::string_view path)
{
    const size_t dot = path.find_last_of('.');
    return dot != std::string_view::npos && Lower(path.substr(dot + 1)) == "uae";
}

namespace {

void AddMissing(std::string& missing, const std::string& what)
{
    if (!missing.empty())
        missing += ", ";
    missing += what;
}

bool OneOf(const std::string& value, std::initializer_list<const char*> values)
{
    for (const char* v : values)
        if (value == v)
            return true;
    return false;
}

// "auto" or a whole number (PuAE takes one out of range as 0).
bool IsPosition(const std::string& value)
{
    if (value == "auto")
        return true;
    size_t i = (!value.empty() && value[0] == '-') ? 1 : 0;
    if (i == value.size() || value.size() - i > 4)
        return false;
    for (; i < value.size(); ++i)
        if (value[i] < '0' || value[i] > '9')
            return false;
    return true;
}

// WinUAE draws its buffer at the resolution and line mode PuAE starts with; the core cuts PuAE's
// window from it (od-peekaboo/picture.cpp) and changes both when an auto option follows the
// screen.
std::string PictureLines(const NativeMachine& machine, std::string& missing)
{
    const NativePicture& p = machine.picture;
    std::string resolution = p.resolution == "auto" ? "hires" : p.resolution;
    if (!OneOf(resolution, {"lores", "hires", "superhires"}))
        resolution = "hires";
    const bool doubled = p.vresolution == "double" && resolution != "lores";
    std::string text = "; Peekaboo: the picture, PuAE's window of the frame\n";
    text += "gfx_resolution=" + resolution + "\n";
    text += std::string("gfx_linemode=") + (doubled ? "double" : "none") + "\n";
    text += "gfx_center_horizontal=none\ngfx_center_vertical=none\n";
    text += NativePictureKeys(p, &missing);
    return text;
}

// The number after `key` in a model row's lines (cpu_model=, fpu_model=), 0 if none.
int RowNumber(std::string_view lines, std::string_view key)
{
    const size_t at = lines.find(key);
    int n = 0;
    for (size_t i = at == std::string_view::npos ? lines.size() : at + key.size();
         i < lines.size() && std::isdigit(static_cast<unsigned char>(lines[i])); ++i)
        n = n * 10 + (lines[i] - '0');
    return n;
}

// "70%" as 70; -1 for anything else.
int Percent(const std::string& value)
{
    if (value.size() < 2 || value.back() != '%')
        return -1;
    int n = 0;
    for (size_t i = 0; i + 1 < value.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(value[i])))
            return -1;
        n = n * 10 + (value[i] - '0');
    }
    return n <= 100 ? n : -1;
}

// The power-on rows the options name (F75), after the model row's, which they change.
std::string PowerOnLines(const NativeMachine& machine, const ModelRow* row, std::string& missing)
{
    std::string text;
    // The CPU, and with it the FPU: WinUAE's cpu_model= row clears the FPU, so one always
    // follows an override. A 68000 or 68010 has 24 address lines and a 68030 or later 32; a
    // 68020 keeps the row's (the A1200's 68EC020: 24). Left on auto, the FPU follows the row's:
    // a 68040 or 68060 its own, a 68020 or 68030 a 68882, a 68000 none.
    const int rowCpu = row ? RowNumber(row->lines, "cpu_model=") : 0;
    const int rowFpu = row ? RowNumber(row->lines, "fpu_model=") : 0;
    const int cpu = NativeCpuModel(machine);
    if (!OneOf(machine.cpuModel,
               {"", "auto", "68000", "68010", "68020", "68030", "68040", "68060"}))
        AddMissing(missing, "puae_cpu_model " + machine.cpuModel);
    const bool cpuChanged = cpu != 0 && cpu != rowCpu;
    if (cpuChanged) {
        text += "cpu_model=" + std::to_string(cpu) + "\n";
        if (cpu <= 68010)
            text += "cpu_24bit_addressing=true\n";
        else if (cpu >= 68030)
            text += "cpu_24bit_addressing=false\n";
    }
    const std::string& fpu = machine.fpuModel;
    if (fpu == "0" || fpu == "68881" || fpu == "68882") {
        text += "fpu_model=" + fpu + "\n";
    } else if (fpu == "cpu" && cpu >= 68040) {
        text += "fpu_model=" + std::to_string(cpu) + "\n";
    } else if (cpuChanged && rowFpu != 0) {
        if (cpu >= 68040)
            text += "fpu_model=" + std::to_string(cpu) + "\n";
        else if (cpu >= 68020)
            text += "fpu_model=68882\n";
    } else if (!fpu.empty() && fpu != "auto" && fpu != "cpu") {
        AddMissing(missing, "puae_fpu_model " + fpu);
    }
    // PAL or NTSC; "PAL auto" leaves the row's (and the launch .uae's) standard.
    if (machine.videoStandard == "PAL")
        text += "ntsc=false\n";
    else if (machine.videoStandard == "NTSC")
        text += "ntsc=true\n";
    else if (!machine.videoStandard.empty() && machine.videoStandard != "PAL auto")
        AddMissing(missing, "puae_video_standard " + machine.videoStandard);
    // A sound card is an expansion board, named as WinUAE's own rows name it.
    if (OneOf(machine.soundBoard, {"toccata", "prelude", "prelude1200", "uaesnd_z2", "uaesnd_z3"}))
        text += machine.soundBoard + "_rom_file=:ENABLED\n";
    else if (!machine.soundBoard.empty() && machine.soundBoard != "disabled")
        AddMissing(missing, "puae_sound_board " + machine.soundBoard);
    if (machine.flickerFixer)
        text += "gfx_flickerfixer=true\n";
    if (machine.cdSpeed == "100" || machine.cdSpeed == "0")
        text += "cd_speed=" + machine.cdSpeed + "\n";
    else if (!machine.cdSpeed.empty())
        AddMissing(missing, "puae_cd_speed " + machine.cdSpeed);
    return text;
}

} // namespace

int NativeCpuModel(const NativeMachine& machine)
{
    for (const char* model : {"68000", "68010", "68020", "68030", "68040", "68060"})
        if (machine.cpuModel == model)
            return std::stoi(model);
    const ModelRow* row = FindRow(machine.modelId);
    return row ? RowNumber(row->lines, "cpu_model=") : 0;
}

std::string NativeLiveLines(const NativeMachine& machine, std::string* unmapped)
{
    const NativeLive& live = machine.live;
    std::string text;
    std::string missing;
    const auto bad = [&](const char* option, const std::string& value) {
        if (!value.empty())
            AddMissing(missing, std::string(option) + " " + value);
    };
    if (OneOf(live.collisionLevel, {"none", "sprites", "playfields", "full"}))
        text += "collision_level=" + live.collisionLevel + "\n";
    else
        bad("puae_collision_level", live.collisionLevel);
    // PuAE's one option is WinUAE's two: the blitter done at once, or the CPU held on a blit it
    // hasn't waited for.
    if (live.blits == "false")
        text += "immediate_blits=false\nwaiting_blits=disabled\n";
    else if (live.blits == "waiting")
        text += "immediate_blits=false\nwaiting_blits=automatic\n";
    else if (live.blits == "immediate")
        text += "immediate_blits=true\nwaiting_blits=disabled\n";
    else
        bad("puae_immediate_blits", live.blits);
    // 0% to 100% in tens; WinUAE's 0 to 10.
    if (const int separation = Percent(live.stereoSeparation); separation >= 0)
        text += "sound_stereo_separation=" + std::to_string(separation / 10) + "\n";
    else
        bad("puae_sound_stereo_separation", live.stereoSeparation);
    if (OneOf(live.interpolation, {"none", "anti", "sinc", "rh", "crux"}))
        text += "sound_interpol=" + live.interpolation + "\n";
    else
        bad("puae_sound_interpol", live.interpolation);
    if (OneOf(live.soundFilter, {"emulated", "off", "on"}))
        text += "sound_filter=" + live.soundFilter + "\n";
    else
        bad("puae_sound_filter", live.soundFilter);
    // Auto: the chipset's, as WinUAE's quickstart configurations have it (an AGA machine the
    // A1200's enhanced filter, the rest the A500's).
    if (live.soundFilterType == "auto") {
        const ModelRow* row = FindRow(machine.modelId);
        const bool aga = machine.chipset.empty()
                             ? row && row->lines.find("chipset=aga\n") != std::string_view::npos
                             : machine.chipset == "aga";
        text += std::string("sound_filter_type=") + (aga ? "enhanced" : "standard") + "\n";
    } else if (OneOf(live.soundFilterType, {"standard", "enhanced"})) {
        text += "sound_filter_type=" + live.soundFilterType + "\n";
    } else {
        bad("puae_sound_filter_type", live.soundFilterType);
    }
    // A level; WinUAE's row is an attenuation.
    if (const int volume = Percent(live.cdVolume); volume >= 0)
        text += "sound_volume_cd=" + std::to_string(100 - volume) + "\n";
    else
        bad("puae_sound_volume_cd", live.cdVolume);
    if (OneOf(live.floppySpeed, {"100", "200", "400", "800", "0"}))
        text += "floppy_speed=" + live.floppySpeed + "\n";
    else
        bad("puae_floppy_speed", live.floppySpeed);
    // The drive sounds, WinUAE's built-in A500 set in every drive (floppyNsound=1); silent, none.
    // An empty drive's seek noise follows the disk's level unless it is muted.
    if (live.floppySoundAttenuation >= 0) {
        const int level = std::min(live.floppySoundAttenuation, 100);
        for (int i = 0; i < 4; ++i) {
            const std::string n = std::to_string(i);
            text += "floppy" + n + "sound=" + (level >= 100 ? "0" : "1") + "\n";
            text += "floppy" + n + "soundvolume_disk=" + std::to_string(level) + "\n";
            text += "floppy" + n +
                    "soundvolume_empty=" + std::to_string(live.floppySoundEmptyMute ? 100 : level) +
                    "\n";
        }
    }
    if (unmapped && !missing.empty()) {
        if (!unmapped->empty())
            *unmapped += ", ";
        *unmapped += missing;
    }
    return text;
}

std::string NativeMachineLines(const NativeMachine& machine, std::string* unmapped)
{
    // The launch's .uae first: a profile's base file, then the rows HostMountService adds
    // (drives, directories, a CD image). The machine's rows after it win, as PuAE's options
    // do over a .uae (it skips the file's model, Kickstart and memory rows when an option
    // names them, and writes its overrides after the file): the file is the base and the
    // options change it (phase 5's B6, Adam's Q6). An option left on auto writes no row, so
    // the file's stands.
    std::string text;
    if (!machine.uaeText.empty()) {
        text = "; Peekaboo: the launch's .uae\n" + machine.uaeText;
        if (text.back() != '\n')
            text += '\n';
    }
    text += "; Peekaboo: the machine (" + machine.modelId + ")\nuse_gui=no\n";
    if (!machine.kickstartPath.empty())
        text += "kickstart_rom_file=" + machine.kickstartPath + "\n";
    if (!machine.extendedRomPath.empty())
        text += "kickstart_ext_rom_file=" + machine.extendedRomPath + "\n";
    if (!machine.flashPath.empty())
        text += "flash_file=" + machine.flashPath + "\n";
    if (machine.cartridge == "hrtmon")
        text += "cart_internal=hrtmon\n";
    else if (!machine.cartridge.empty())
        text += "cart_file=" + machine.cartridge + "\n";
    std::string missing;
    const ModelRow* row = FindRow(machine.modelId);
    if (row)
        text += row->lines;
    else
        AddMissing(missing, "model " + machine.modelId);
    text += PowerOnLines(machine, row, missing);
    if (!machine.chipMemory.empty())
        text += "chipmem_size=" + machine.chipMemory + "\n";
    if (!machine.slowMemory.empty())
        text += "bogomem_size=" + machine.slowMemory + "\n";
    if (!machine.fastMemory.empty())
        text += "fastmem_size=" + machine.fastMemory + "\n";
    // The MMU (core-api.md F52 (c)): "full" or "ec" for the row's CPU, if a 68030 or later.
    // WinUAE takes mmu_model= as 68030 or 68ec030; with it, m68k_run() takes the MMU loops.
    if (row && (machine.mmuModel == "full" || machine.mmuModel == "ec")) {
        const int cpu = NativeCpuModel(machine); // the option's CPU, else the row's
        if (cpu >= 68030)
            text += std::string("mmu_model=") + (machine.mmuModel == "ec" ? "68ec0" : "680") +
                    std::to_string(cpu % 100) + "\n";
    }
    // The CPU's emulation, as PuAE writes it for the option's other values (the CPU test mode
    // needs "compatible": the 68000 prefetch table).
    if (machine.cpuCompatibility == "normal" || machine.cpuCompatibility == "compatible" ||
        machine.cpuCompatibility == "memory") {
        const bool normal = machine.cpuCompatibility == "normal";
        const bool memory = machine.cpuCompatibility == "memory";
        text += std::string("cpu_compatible=") + (normal ? "false" : "true") +
                "\ncpu_cycle_exact=false\ncpu_memory_cycle_exact=" + (memory ? "true" : "false") +
                "\nblitter_cycle_exact=" + (memory ? "true" : "false") + "\n";
    }
    // The network, PuAE's rows (1230/1240): bsdsocket.library and uaenet.device turn on the UAE
    // Boot ROM; the A2065's _rom_file row is what makes the parser list the driver names before
    // it reads the options.
    if (machine.bsdsocket)
        text += "bsdsocket_emu=true\n";
    if (machine.a2065 == "slirp" || machine.a2065 == "slirp_inbound")
        text += "a2065_rom_file=:ENABLED\na2065_rom_options=" + machine.a2065 + "\n";
    if (machine.sana2)
        text += "sana2=true\n";
    if (!machine.z3Memory.empty()) {
        text += "z3mem_size=" + machine.z3Memory + "\n";
        text += "cpu_24bit_addressing=false\n";
    }
    if (!machine.rtgSize.empty() && machine.rtgSize != "0") {
        const std::string type = machine.rtgType.empty() ? "ZorroIII" : machine.rtgType;
        text += "gfxcard_size=" + machine.rtgSize + "\ngfxcard_type=" + type + "\n";
        // A Zorro III board, uaegfx or a card ("..._Z3", "MerlinZ3", "RainbowIII"), needs the
        // 32-bit address space, as Z3 Fast RAM does (PuAE's 1350 and 1730): on an A1200's
        // 24-bit 68EC020 WinUAE would put the board nowhere.
        if (type == "ZorroIII" || type == "RainbowIII" || type.find("Z3") != std::string::npos)
            text += "cpu_24bit_addressing=false\n";
    }
    int drives = 0;
    for (size_t i = 0; i < machine.floppyTypes.size(); ++i) {
        int type = machine.floppyTypes[i] < 0 ? -1 : machine.floppyTypes[i] == 1 ? 1 : 0;
        if (row && row->cd)
            type = -1; // PuAE's CD32 has none, whatever the host's drive settings say
        text += "floppy" + std::to_string(i) + "type=" + std::to_string(type) + "\n";
        if (type >= 0)
            drives = static_cast<int>(i) + 1;
    }
    text += "nr_floppies=" + std::to_string(drives) + "\n";
    if (!machine.df0.empty() && !(row && row->cd))
        text += "floppy0=" + machine.df0 + "\n";
    text += "sound_output=exact\nsound_channels=stereo\nsound_frequency=44100\n";
    // The options a running machine takes, sent again on a change (NativeLiveLines).
    text += NativeLiveLines(machine, &missing);
    text += PictureLines(machine, missing);
    // The chipset revisions (PuAE's 1190) after the launch's rows, as PuAE puts its overrides
    // after the content's: chipset_compatible= first, since WinUAE applies the bundle as it reads
    // the row, then chipset=, then the models, which the fork puts back after each bundle.
    std::string revisions;
    const auto revision = [&](const char* key, const std::string& value) {
        if (!value.empty())
            revisions += std::string(key) + "=" + value + "\n";
    };
    revision("chipset_compatible", machine.chipsetCompatible);
    revision("chipset", machine.chipset);
    revision("agnusmodel", machine.agnusModel);
    revision("agnussize", machine.agnusSize);
    revision("denisemodel", machine.deniseModel);
    if (!revisions.empty())
        text += "; Peekaboo: the chipset revisions\n" + revisions;
    if (unmapped)
        *unmapped = missing;
    return text;
}

std::string NativePictureKeys(const NativePicture& picture, std::string* unmapped)
{
    std::string missing;
    std::string text;
    const auto key = [&](const char* name, const std::string& value, bool ok, const char* option) {
        if (ok)
            text += std::string("peekaboo.picture.") + name + "=" + value + "\n";
        else
            AddMissing(missing, std::string(option) + " " + value);
    };
    key("resolution", picture.resolution,
        OneOf(picture.resolution, {"auto", "lores", "hires", "superhires"}),
        "puae_video_resolution");
    key("vresolution", picture.vresolution,
        OneOf(picture.vresolution, {"auto", "single", "double"}), "puae_video_vresolution");
    key("crop", picture.crop,
        OneOf(picture.crop, {"disabled", "minimum", "smaller", "small", "medium", "large", "larger",
                             "maximum", "auto"}),
        "puae_crop");
    key("crop_mode", picture.cropMode,
        OneOf(picture.cropMode, {"both", "vertical", "horizontal", "16:9", "16:10", "4:3", "5:4"}),
        "puae_crop_mode");
    key("crop_delay", picture.cropDelay, OneOf(picture.cropDelay, {"enabled", "disabled"}),
        "puae_crop_delay");
    key("horizontal_pos", picture.horizontalPos, IsPosition(picture.horizontalPos),
        "puae_horizontal_pos");
    key("vertical_pos", picture.verticalPos, IsPosition(picture.verticalPos), "puae_vertical_pos");
    if (unmapped && !missing.empty()) {
        if (!unmapped->empty())
            *unmapped += ", ";
        *unmapped += missing;
    }
    return text;
}

} // namespace adm::pkc

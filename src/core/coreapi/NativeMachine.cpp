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

} // namespace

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
    if (!machine.chipMemory.empty())
        text += "chipmem_size=" + machine.chipMemory + "\n";
    if (!machine.slowMemory.empty())
        text += "bogomem_size=" + machine.slowMemory + "\n";
    if (!machine.fastMemory.empty())
        text += "fastmem_size=" + machine.fastMemory + "\n";
    // The MMU (core-api.md F52 (c)): "full" or "ec" for the row's CPU, if a 68030 or later.
    // WinUAE takes mmu_model= as 68030 or 68ec030; with it, m68k_run() takes the MMU loops.
    if (row && (machine.mmuModel == "full" || machine.mmuModel == "ec")) {
        const std::string_view lines = row->lines;
        const size_t at = lines.find("cpu_model=");
        int cpu = 0;
        for (size_t i = at == std::string_view::npos ? lines.size() : at + 10;
             i < lines.size() && std::isdigit(static_cast<unsigned char>(lines[i])); ++i)
            cpu = cpu * 10 + (lines[i] - '0');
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
    text += "nr_floppies=" + std::to_string(drives) + "\nfloppy_speed=100\n";
    if (!machine.df0.empty() && !(row && row->cd))
        text += "floppy0=" + machine.df0 + "\n";
    text += "sound_output=exact\nsound_channels=stereo\nsound_frequency=44100\n";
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

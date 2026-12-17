#include "GuruDecode.h"

#include <fmt/format.h>

namespace adm::core::guru {

namespace {

struct AlertName
{
    const char* name;
    uint32_t code;
    const char* comment;
};

// Generated from exec/alerts.i (Includes Release 40.13) by the ten-gaps work, Dec 2026.
// name, code, the include's own comment
const AlertName kAlertNames[] = {
    {"ACPU_BusErr", 0x80000002u, "Hardware bus fault/access error"},
    {"ACPU_AddressErr", 0x80000003u, "Illegal address access (ie: odd)"},
    {"ACPU_InstErr", 0x80000004u, "Illegal instruction"},
    {"ACPU_DivZero", 0x80000005u, "Divide by zero"},
    {"ACPU_CHK", 0x80000006u, "Check instruction error"},
    {"ACPU_TRAPV", 0x80000007u, "TrapV instruction error"},
    {"ACPU_PrivErr", 0x80000008u, "Privilege violation error"},
    {"ACPU_Trace", 0x80000009u, "Trace error"},
    {"ACPU_LineA", 0x8000000Au, "Line 1010 Emulator error"},
    {"ACPU_LineF", 0x8000000Bu, "Line 1111 Emulator error"},
    {"ACPU_Format", 0x8000000Eu, "Stack frame format error"},
    {"ACPU_Spurious", 0x80000018u, "Spurious interrupt error"},
    {"ACPU_AutoVec1", 0x80000019u, "AutoVector Level 1 interrupt error"},
    {"ACPU_AutoVec2", 0x8000001Au, "AutoVector Level 2 interrupt error"},
    {"ACPU_AutoVec3", 0x8000001Bu, "AutoVector Level 3 interrupt error"},
    {"ACPU_AutoVec4", 0x8000001Cu, "AutoVector Level 4 interrupt error"},
    {"ACPU_AutoVec5", 0x8000001Du, "AutoVector Level 5 interrupt error"},
    {"ACPU_AutoVec6", 0x8000001Eu, "AutoVector Level 6 interrupt error"},
    {"ACPU_AutoVec7", 0x8000001Fu, "AutoVector Level 7 interrupt error"},
    {"AN_ExecLib", 0x01000000u, ""},
    {"AN_ExcptVect", 0x01000001u, "68000 exception vector checksum (obs.)"},
    {"AN_BaseChkSum", 0x01000002u, "Execbase checksum bad (obs.)"},
    {"AN_LibChkSum", 0x01000003u, "Library checksum failure"},
    {"AN_MemCorrupt", 0x81000005u, "Corrupt memory list detected in FreeMem"},
    {"AN_IntrMem", 0x81000006u, "No memory for interrupt servers"},
    {"AN_InitAPtr", 0x01000007u, "InitStruct() of an APTR source (obs.)"},
    {"AN_SemCorrupt", 0x01000008u, "A semaphore is in an illegal state"},
    {"AN_FreeTwice", 0x01000009u, "Freeing memory that is already free"},
    {"AN_BogusExcpt", 0x8100000Au, "Illegal 68k exception taken (obs.)"},
    {"AN_IOUsedTwice", 0x0100000Bu, "Attempt to reuse active IORequest"},
    {"AN_MemoryInsane", 0x0100000Cu, "Sanity check on memory list failed"},
    {"AN_IOAfterClose", 0x0100000Du, "IO attempted on closed IORequest"},
    {"AN_StackProbe", 0x0100000Eu, "Stack appears to extend out of range"},
    {"AN_BadFreeAddr", 0x0100000Fu, "Memory header not located. [ Usually an"},
    {"AN_BadSemaphore", 0x01000010u, "An attempt was made to use the old"},
    {"AN_BadQuickInt", 0x810000FFu, "A quick interrupt has happened to an"},
    {"AN_GraphicsLib", 0x02000000u, ""},
    {"AN_GfxNoMem", 0x82010000u, "graphics out of memory"},
    {"AN_GfxNoMemMspc", 0x82010001u, "MonitorSpec alloc, no memory"},
    {"AN_LongFrame", 0x82010006u, "long frame, no memory"},
    {"AN_ShortFrame", 0x82010007u, "short frame, no memory"},
    {"AN_TextTmpRas", 0x02010009u, "text, no memory for TmpRas"},
    {"AN_BltBitMap", 0x8201000Au, "BltBitMap, no memory"},
    {"AN_RegionMemory", 0x8201000Bu, "regions, memory not available"},
    {"AN_MakeVPort", 0x82010030u, "MakeVPort, no memory"},
    {"AN_GfxNewError", 0x0200000Cu, ""},
    {"AN_GfxFreeError", 0x0200000Du, ""},
    {"AN_GfxNoLCM", 0x82011234u, "emergency memory not available"},
    {"AN_ObsoleteFont", 0x02000401u, "unsupported font description used"},
    {"AN_LayersLib", 0x03000000u, ""},
    {"AN_LayersNoMem", 0x83010000u, "layers out of memory"},
    {"AN_Intuition", 0x04000000u, ""},
    {"AN_GadgetType", 0x84000001u, "unknown gadget type"},
    {"AN_BadGadget", 0x04000001u, "Recovery form of AN_GadgetType"},
    {"AN_CreatePort", 0x84010002u, "create port, no memory"},
    {"AN_ItemAlloc", 0x04010003u, "item plane alloc, no memory"},
    {"AN_SubAlloc", 0x04010004u, "sub alloc, no memory"},
    {"AN_PlaneAlloc", 0x84010005u, "plane alloc, no memory"},
    {"AN_ItemBoxTop", 0x84000006u, "item box top < RelZero"},
    {"AN_OpenScreen", 0x84010007u, "open screen, no memory"},
    {"AN_OpenScrnRast", 0x84010008u, "open screen, raster alloc, no memory"},
    {"AN_SysScrnType", 0x84000009u, "open sys screen, unknown type"},
    {"AN_AddSWGadget", 0x8401000Au, "add SW gadgets, no memory"},
    {"AN_OpenWindow", 0x8401000Bu, "open window, no memory"},
    {"AN_BadState", 0x8400000Cu, "Bad State Return entering Intuition"},
    {"AN_BadMessage", 0x8400000Du, "Bad Message received by IDCMP"},
    {"AN_WeirdEcho", 0x8400000Eu, "Weird echo causing incomprehension"},
    {"AN_NoConsole", 0x8400000Fu, "couldn't open the Console Device"},
    {"AN_NoISem", 0x04000010u, "Intuition skipped obtaining a sem"},
    {"AN_ISemOrder", 0x04000011u, "Intuition obtained a sem in bad order"},
    {"AN_MathLib", 0x05000000u, ""},
    {"AN_DOSLib", 0x07000000u, ""},
    {"AN_StartMem", 0x07010001u, "no memory at startup"},
    {"AN_EndTask", 0x07000002u, "EndTask didn't"},
    {"AN_QPktFail", 0x07000003u, "Qpkt failure"},
    {"AN_AsyncPkt", 0x07000004u, "Unexpected packet received"},
    {"AN_FreeVec", 0x07000005u, "Freevec failed"},
    {"AN_DiskBlkSeq", 0x07000006u, "Disk block sequence error"},
    {"AN_BitMap", 0x07000007u, "Bitmap corrupt"},
    {"AN_KeyFree", 0x07000008u, "Key already free"},
    {"AN_BadChkSum", 0x07000009u, "Invalid checksum"},
    {"AN_DiskError", 0x0700000Au, "Disk Error"},
    {"AN_KeyRange", 0x0700000Bu, "Key out of range"},
    {"AN_BadOverlay", 0x0700000Cu, "Bad overlay"},
    {"AN_BadInitFunc", 0x0700000Du, "Invalid init packet for cli/shell"},
    {"AN_FileReclosed", 0x0700000Eu, "A filehandle was closed more than once"},
    {"AN_RAMLib", 0x08000000u, ""},
    {"AN_BadSegList", 0x08000001u, "overlays are illegal for library segments"},
    {"AN_IconLib", 0x09000000u, ""},
    {"AN_ExpansionLib", 0x0A000000u, ""},
    {"AN_BadExpansionFree", 0x0A000001u, "Freeed free region"},
    {"AN_DiskfontLib", 0x0B000000u, ""},
    {"AN_AudioDev", 0x10000000u, ""},
    {"AN_ConsoleDev", 0x11000000u, ""},
    {"AN_NoWindow", 0x11000001u, "Console can't open initial window"},
    {"AN_GamePortDev", 0x12000000u, ""},
    {"AN_KeyboardDev", 0x13000000u, ""},
    {"AN_TrackDiskDev", 0x14000000u, ""},
    {"AN_TDCalibSeek", 0x14000001u, "calibrate: seek error"},
    {"AN_TDDelay", 0x14000002u, "delay: error on timer wait"},
    {"AN_TimerDev", 0x15000000u, ""},
    {"AN_TMBadReq", 0x15000001u, "bad request"},
    {"AN_TMBadSupply", 0x15000002u, "power supply -- no 50/60hz ticks"},
    {"AN_CIARsrc", 0x20000000u, ""},
    {"AN_DiskRsrc", 0x21000000u, ""},
    {"AN_DRHasDisk", 0x21000001u, "get unit: already has disk"},
    {"AN_DRIntNoAct", 0x21000002u, "interrupt: no active unit"},
    {"AN_MiscRsrc", 0x22000000u, ""},
    {"AN_BootStrap", 0x30000000u, ""},
    {"AN_BootError", 0x30000001u, "boot code returned an error"},
    {"AN_Workbench", 0x31000000u, ""},
    {"AN_NoFonts", 0xB1000001u, ""},
    {"AN_WBBadStartupMsg1", 0x31000001u, ""},
    {"AN_WBBadStartupMsg2", 0x31000002u, ""},
    {"AN_WBBadIOMsg", 0x31000003u, "Hacker code?"},
    {"AN_WBReLayoutToolMenu", 0xB1010009u, "GadTools broke?"},
    {"AN_DiskCopy", 0x32000000u, ""},
    {"AN_GadTools", 0x33000000u, ""},
    {"AN_UtilityLib", 0x34000000u, ""},
    {"AN_Unknown", 0x35000000u, ""},
};

// AG_*: the general error, bits 16-23
const AlertName kGeneralErrors[] = {
    {"AG_NoMemory", 0x00010000u, ""},
    {"AG_MakeLib", 0x00020000u, ""},
    {"AG_OpenLib", 0x00030000u, ""},
    {"AG_OpenDev", 0x00040000u, ""},
    {"AG_OpenRes", 0x00050000u, ""},
    {"AG_IOError", 0x00060000u, ""},
    {"AG_NoSignal", 0x00070000u, ""},
    {"AG_BadParm", 0x00080000u, ""},
    {"AG_CloseLib", 0x00090000u, "Usually too many closes"},
    {"AG_CloseDev", 0x000A0000u, "or a mismatched close"},
    {"AG_ProcCreate", 0x000B0000u, "Process creation failed"},
};

// AO_*: the object a general error concerns, in the low word
const AlertName kObjects[] = {
    {"AO_ExecLib", 0x00008001u, ""},      {"AO_GraphicsLib", 0x00008002u, ""},
    {"AO_LayersLib", 0x00008003u, ""},    {"AO_Intuition", 0x00008004u, ""},
    {"AO_MathLib", 0x00008005u, ""},      {"AO_DOSLib", 0x00008007u, ""},
    {"AO_RAMLib", 0x00008008u, ""},       {"AO_IconLib", 0x00008009u, ""},
    {"AO_ExpansionLib", 0x0000800Au, ""}, {"AO_DiskfontLib", 0x0000800Bu, ""},
    {"AO_UtilityLib", 0x0000800Cu, ""},   {"AO_KeyMapLib", 0x0000800Du, ""},
    {"AO_AudioDev", 0x00008010u, ""},     {"AO_ConsoleDev", 0x00008011u, ""},
    {"AO_GamePortDev", 0x00008012u, ""},  {"AO_KeyboardDev", 0x00008013u, ""},
    {"AO_TrackDiskDev", 0x00008014u, ""}, {"AO_TimerDev", 0x00008015u, ""},
    {"AO_CIARsrc", 0x00008020u, ""},      {"AO_DiskRsrc", 0x00008021u, ""},
    {"AO_MiscRsrc", 0x00008022u, ""},     {"AO_BootStrap", 0x00008030u, ""},
    {"AO_Workbench", 0x00008031u, ""},    {"AO_DiskCopy", 0x00008032u, ""},
    {"AO_GadTools", 0x00008033u, ""},     {"AO_Unknown", 0x00008035u, ""},
};

// Subsystem ids (bits 24-30) and the AO_ objects (low byte, with $8000 set) share one numbering.
struct Subsystem
{
    uint32_t id;
    const char* name;
};
const Subsystem kSubsystems[] = {
    {0x01, "exec.library"},
    {0x02, "graphics.library"},
    {0x03, "layers.library"},
    {0x04, "intuition.library"},
    {0x05, "math library"},
    {0x07, "dos.library"},
    {0x08, "ramlib"},
    {0x09, "icon.library"},
    {0x0A, "expansion.library"},
    {0x0B, "diskfont.library"},
    {0x0C, "utility.library"},
    {0x0D, "keymap.library"},
    {0x10, "audio.device"},
    {0x11, "console.device"},
    {0x12, "gameport.device"},
    {0x13, "keyboard.device"},
    {0x14, "trackdisk.device"},
    {0x15, "timer.device"},
    {0x20, "cia.resource"},
    {0x21, "disk.resource"},
    {0x22, "misc.resource"},
    {0x30, "bootstrap"},
    {0x31, "Workbench"},
    {0x32, "DiskCopy"},
    {0x33, "gadtools.library"},
    {0x34, "utility.library"},
    {0x35, "unknown"},
};

const char* SubsystemName(uint32_t id)
{
    for (const auto& s : kSubsystems)
        if (s.id == id)
            return s.name;
    return nullptr;
}

const char* GeneralText(uint32_t general)
{
    switch (general) {
        case 0x01:
            return "out of memory";
        case 0x02:
            return "could not make a library";
        case 0x03:
            return "could not open a library";
        case 0x04:
            return "could not open a device";
        case 0x05:
            return "could not open a resource";
        case 0x06:
            return "I/O error";
        case 0x07:
            return "no signal bit free";
        case 0x08:
            return "bad parameter";
        case 0x09:
            return "library closed too often";
        case 0x0A:
            return "device closed too often, or a mismatched close";
        case 0x0B:
            return "process creation failed";
        default:
            return nullptr;
    }
}

} // namespace

Decoded Decode(uint32_t code)
{
    Decoded d;
    d.code = code;
    d.deadEnd = (code & 0x80000000u) != 0;
    const uint32_t id = (code >> 24) & 0x7Fu;
    const uint32_t general = (code >> 16) & 0xFFu;
    const uint32_t specific = code & 0xFFFFu;

    if (id == 0 && general == 0) {
        // A CPU exception: the vector number, with or without the dead-end bit.
        d.cpu = true;
        d.subsystem = "CPU";
        for (const auto& a : kAlertNames)
            if (a.code == (code | 0x80000000u) && std::string(a.name).rfind("ACPU_", 0) == 0) {
                d.name = a.name;
                d.description = a.comment;
            }
        if (d.name.empty() && specific != 0)
            d.description = fmt::format("CPU exception vector {}", specific);
        return d;
    }

    if (const char* s = SubsystemName(id))
        d.subsystem = s;
    if (general != 0) {
        if (const char* g = GeneralText(general))
            d.general = g;
        else
            d.general = fmt::format("general error ${:02X}", general);
        if (specific & 0x8000u)
            if (const char* o = SubsystemName(specific & 0xFFu))
                d.object = o;
    }
    // The specific numbers: exact, then without the dead-end bit (alerts.h gives each in the
    // form exec raises it, but a program may raise the other).
    for (int pass = 0; pass < 2 && d.name.empty(); ++pass) {
        const uint32_t want = pass == 0 ? code : (code ^ 0x80000000u);
        for (const auto& a : kAlertNames) {
            if (a.code == want && (a.code & 0x00FFFFFFu) != 0 &&
                std::string(a.name).rfind("AN_", 0) == 0) {
                d.name = a.name;
                d.description = a.comment;
                break;
            }
        }
    }
    // A general error is named by its parts, as alerts.h builds it: AN_x|AG_y|AO_z.
    if (d.name.empty() && general != 0) {
        for (const auto& g : kGeneralErrors)
            if (((g.code >> 16) & 0xFFu) == general)
                d.name = g.name;
        for (const auto& ob : kObjects)
            if (!d.name.empty() && ob.code == specific)
                d.name += std::string("|") + ob.name;
    }
    return d;
}

std::string Decoded::Summary() const
{
    std::string s = fmt::format("${:08X} {}", code, deadEnd ? "dead end" : "recoverable");
    s += " - " +
         (subsystem.empty() ? fmt::format("subsystem ${:02X}", (code >> 24) & 0x7Fu) : subsystem);
    std::string what;
    if (!general.empty())
        what = general + (object.empty() ? "" : " (" + object + ")");
    if (!description.empty())
        what += (what.empty() ? "" : "; ") + description;
    if (what.empty())
        what = fmt::format("error ${:04X}", code & 0xFFFFu);
    s += ": " + what;
    if (!name.empty())
        s += " (" + name + ")";
    return s;
}

} // namespace adm::core::guru

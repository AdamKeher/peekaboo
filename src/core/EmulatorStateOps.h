#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "EmulatorStateStore.h"
#include "UssState.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

/**
 * @brief Save/restore of whole machine snapshots, shared by the MCP tools and the console.
 *
 * The store itself only keeps bytes. Deciding whether a snapshot may be taken or applied
 * needs the emulator too — is a game loaded, does the core build match, was the same
 * document mounted — and those checks are the whole value of the operation: applying a
 * snapshot from a different core or disk yields a machine that is broken in ways which are
 * very hard to read back from the debugger. Keeping them here means the console and the
 * MCP tools cannot drift into disagreeing about what is safe.
 */
struct StateOpResult
{
    bool ok = false;
    std::string error;   // why nothing happened; empty when ok
    std::string warning; // it happened, but with a caveat worth reporting
    // Save only: true when the snapshot is the core's capture at the start of the current
    // frame (beam vpos 0), which restores exactly; false when it was serialized where the
    // machine stands, mid-field (no frame boundary yet, or a core without the capture).
    bool frameStart = false;
    EmulatorStateStore::StateInfo info;
};

// The PuAE core Peekaboo ran before its WinUAE core wrote a state as a bare UAE savestate
// stream ("ASF " first; the WinUAE core's start "PKWS") and numbered itself 1.x (the WinUAE
// core starts at 2.0.0). No other core can load one: a named state, a session's snapshot and
// its frame history, or a scenario's seed. These let a caller say so, rather than "the core
// rejected the snapshot".
bool IsPuaeState(const std::vector<uint8_t>& blob);
bool IsPuaeCoreVersion(const std::string& coreVersion);
// The end of the sentence a refusal starts with what was refused ("snapshot 'x'").
extern const char* const kPuaeStateRefusal;

// Snapshot the running machine under `name`. What is saved is the machine at the start of
// the current frame (beam vpos 0), not where it is paused - see StateOpResult::frameStart.
// `document` is the path of the currently
// mounted document, recorded so a later restore can refuse a mismatched disk. With
// `persist`, the snapshot is also written to the store's directory; a disk failure there
// is reported as a warning, not an error, because the in-memory copy is still usable.
StateOpResult SaveEmulatorState(AmigaEmulator& emu, EmulatorStateStore& store,
                                const std::string& name, const std::string& document, bool persist);

// The picture a snapshot carries: the screen as last presented, scaled to at most
// `maxWidth` pixels across, as PNG. Empty when there is no frame yet. GL thread only (it reads
// the display texture back, or the in-memory frame without one).
std::vector<uint8_t> MakeStateThumbnailPng(const AmigaEmulator& emu, int maxWidth = 320);

// Restore the snapshot called `name` onto the running machine. A restore that is refused has
// disturbed nothing.
StateOpResult LoadEmulatorState(AmigaEmulator& emu, EmulatorStateStore& store,
                                const std::string& name, const std::string& document);

// A UAE state file (.uss) - WinUAE's, FS-UAE's or this core's - restored onto the running
// machine. The state carries its own CPU, chipset and memory, and the core puts the machine
// back to them; the Kickstart it names is used where its path exists on this PC, otherwise one
// with the same CRC from the ROM folder (GetSystemDirectory), otherwise the running one stays.
// The state is then kept as the persisted snapshot `name`, so load_state and the Save States
// window reach it again. `notes` says what was found and what is missing (ROMs, disk images,
// host filesystems of the PC that saved it).
struct UssImportResult : StateOpResult
{
    UssInfo uss;
    std::vector<std::string> notes;
};
UssImportResult ImportUssState(AmigaEmulator& emu, EmulatorStateStore& store,
                               const std::filesystem::path& file, const std::string& name);

// A snapshot name for an imported file: its stem, with what a name cannot hold replaced.
std::string UssSnapshotName(const std::filesystem::path& file);

} // namespace adm::core

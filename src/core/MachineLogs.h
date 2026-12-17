#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "AmigaEmulator.h"
#include "LogSnapshots.h"

namespace adm::core {

class BlitProfiler;
class DiskProfiler;
class RegWriteProfiler;

/**
 * @brief The machine's per-run logs - blitter, register writes, disk DMA - and the snapshots the
 * console and the MCP tools read from them.
 *
 * Owned by whatever runs the machine: the application (whose Blitter, Register Operations and
 * Disk I/O windows draw these same profilers) and peekaboo-headless. Harvest() takes what the
 * core recorded during the run that just ended; both hosts call it once per core run, so a log
 * reads the same whichever program is asking.
 */
class MachineLogs
{
public:
    // `emulator` answers the machine's emulator, or null when there is none.
    explicit MachineLogs(std::function<AmigaEmulator*()> emulator);
    ~MachineLogs();
    MachineLogs(const MachineLogs&) = delete;
    MachineLogs& operator=(const MachineLogs&) = delete;

    BlitProfiler* Blit() const { return m_blit.get(); }
    RegWriteProfiler* Reg() const { return m_reg.get(); }
    DiskProfiler* Disk() const { return m_disk.get(); }
    LogSnapshots& Snapshots() { return m_snapshots; }
    const LogSnapshots& Snapshots() const { return m_snapshots; }

    // After a core run: this run's blits and register writes replace the last run's; the disk
    // traffic accumulates (it is session-scoped).
    void Harvest(AmigaEmulator& emu);
    // The machine stopped: nothing of its last frame is current any more.
    void OnMachineStopped();

private:
    std::function<AmigaEmulator*()> m_emulator;
    std::unique_ptr<BlitProfiler> m_blit;
    std::unique_ptr<RegWriteProfiler> m_reg;
    std::unique_ptr<DiskProfiler> m_disk;
    std::vector<AmigaEmulator::RegWriteEvent> m_regWriteBuf;
    LogSnapshots m_snapshots;
};

// Fills the log hooks of a core::McpHost (or any host with the same field names) from `logs`.
template <typename Host> void WireLogHostHooks(Host& host, MachineLogs* logs)
{
    host.getBlitLog = [logs](int limit) { return logs->Snapshots().MakeBlitLogSnapshot(limit); };
    host.blitProfiler = [logs]() -> const BlitProfiler* { return logs->Blit(); };
    host.getRegLog = [logs](int limit) { return logs->Snapshots().MakeRegLogSnapshot(limit); };
    host.getDiskLog = [logs](const DiskLogQuery& q) {
        return logs->Snapshots().MakeDiskLogSnapshot(q);
    };
    host.getAudioStats = [logs]() { return logs->Snapshots().MakeAudioLogSnapshot(); };
    host.audioRecord = [logs](const AudioRecordRequest& r) {
        return logs->Snapshots().ApplyAudioRecordRequest(r);
    };
}

} // namespace adm::core

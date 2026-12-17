#include "MachineLogs.h"

#include "BlitProfiler.h"
#include "DiskProfiler.h"
#include "RegWriteProfiler.h"

namespace adm::core {

MachineLogs::MachineLogs(std::function<AmigaEmulator*()> emulator)
    : m_emulator(std::move(emulator)), m_blit(std::make_unique<BlitProfiler>()),
      m_reg(std::make_unique<RegWriteProfiler>()), m_disk(std::make_unique<DiskProfiler>())
{
    m_snapshots.Init(m_emulator, m_blit.get(), m_reg.get(), m_disk.get());
}

MachineLogs::~MachineLogs() = default;

void MachineLogs::Harvest(AmigaEmulator& emu)
{
    m_blit->Update(&emu);

    if (m_regWriteBuf.empty())
        m_regWriteBuf.resize(AmigaEmulator::kMaxRegWriteEvents);
    const int n = emu.GetRegWriteEvents(m_regWriteBuf.data(), AmigaEmulator::kMaxRegWriteEvents);
    m_reg->UpdateFromEvents(m_regWriteBuf.data(), n);

    // Session-scoped, so this accumulates rather than rebuilding per frame.
    m_disk->Update(
        emu.GetDiskDmaEvents(), emu.GetDiskDmaEventCount(),
        [&emu](uint32_t off, uint32_t len, uint8_t* out) {
            return emu.GetDiskDmaPayload(off, len, out);
        },
        static_cast<uint32_t>(emu.GetTotalFrameCount()), emu.GetFrameStartCycle());

    // Flag the transfers whose track landed in the backing image. After the ingest above, so
    // this run's writes are already recorded.
    const int wcount = emu.GetDiskWriteEventCount();
    const auto* wevents = emu.GetDiskWriteEvents();
    for (int i = 0; i < wcount; ++i)
        m_disk->MarkPersisted(wevents[i].drive, wevents[i].track);
}

void MachineLogs::OnMachineStopped() { m_blit->Clear(); }

} // namespace adm::core

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/Machine.h"

namespace adm::headless {

// What peekaboo-headless adds to the machine (core::Machine, the same one the application has):
// the one disk image that boots in DF0, the machine presets by id, and a machine nobody is
// listening to. It is also the only thing that advances frames - Step() once per main-loop turn,
// as the application's emulator window steps once per redraw.
class HeadlessHost
{
public:
    HeadlessHost();

    core::Machine& Machine() { return m_machine; }

    // A machine preset by id (A500, A1200, ...). A running machine is restarted as it. False
    // for an unknown id.
    bool SelectModel(const std::string& id);

    // The document: one disk image, read here and booted from DF0 by Start(). Replaces the
    // previous one; a running machine keeps the disk it booted until it is started again.
    bool LoadDocument(const std::string& path, std::string& outError);
    bool HasDocument() const { return !m_documentPath.empty(); }
    // Forgets the document. A floppy is ejected from DF0 if the machine is running, as closing
    // a disk's document does in the application; the machine stays on.
    void CloseDocument();
    const std::string& DocumentPath() const { return m_documentPath; }
    // The document's bytes as read, and its lowercase extension ("adf", "adz", "dms" ...).
    const std::vector<uint8_t>& DocumentData() const { return m_documentData; }
    const std::string& DocumentExtension() const { return m_documentExt; }

    // Loads the core if it is not loaded and boots: the document from DF0 when there is one,
    // else to the Kickstart screen.
    bool Start();

    // One turn of the main loop: advances the machine if it is running and not paused, pauses
    // it if a breakpoint fired or a RunUntilFrame target was reached, and keeps the breakpoints
    // in step with the core. Returns whether it ran, so the caller knows not to sleep on a
    // machine that is at full speed.
    bool Step();

private:
    core::Machine m_machine;

    std::string m_documentPath;
    std::vector<uint8_t> m_documentData;
    std::string m_documentExt;
};

// Fills the execution-control and breakpoint hooks that the console's ArHost and the MCP
// server's McpHost share, through the core templates the application uses, and the ones that
// start, stop and frame-step this machine.
template <typename Host> void WireHeadlessHostHooks(Host& host, HeadlessHost& headless)
{
    core::Machine* machine = &headless.Machine();
    core::WireMachineHostHooks(host, machine);

    host.stepFrame = [machine]() { machine->Run().StepFrame(); };
    host.endFrame = [machine]() { machine->Run().EndFrame(); };
    host.getFrameCount = [machine]() -> uint64_t {
        return machine->Emulator().GetTotalFrameCount();
    };
    host.startEmulator = [&headless]() { headless.Start(); };
    host.stopEmulator = [machine]() {
        if (machine->IsRunning())
            machine->Stop();
    };
}

} // namespace adm::headless

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/Disassembler.h"

namespace adm::core {
class MemoryAnnotations;
} // namespace adm::core

namespace adm::headless {

class HeadlessHost;

// The Action Replay style console with no terminal: core::ArCommandInterpreter wired to the
// machine, as ui::ARConsoleView wires it to the emulator window, with its output captured as
// text. It is what exec_console and the console-backed MCP tools (load_memory_file,
// save_memory_file, run_from_address ...) run on.
//
// The hooks that reach the emulator and the breakpoints are the ones the application's console
// window uses (core/ArHostWiring.h, core/BreakpointModel.h). Hooks ARConsoleView takes from the
// application's other windows are left unset, which the interpreter reports as unavailable: the
// profiler, the blitter / register / disk logs, frame history, hard drives and the
// machine-configuration commands. File dialogs are never opened; a command that would ask for a
// file needs its path given.
class HeadlessConsole
{
public:
    // LOAD: loads a document the way the rest of the program does (main.cpp's
    // LoadHeadlessDocument, which the load_document tool takes too). False, with why in `error`.
    using DocumentLoader = std::function<bool(const std::string& path, std::string& error)>;

    HeadlessConsole(HeadlessHost* headless, core::MemoryAnnotations* annotations,
                    DocumentLoader loadDocument);

    // Runs one console line and returns what it printed. An interactive mode a command enters
    // (M's hex editor, A's assembler) stays entered for the next line, as in the window.
    std::string RunCommandCapture(const std::string& cmd);

    // The machine stopped by itself: lets the interpreter consume what stopped it.
    void OnDebugBreak();

    // DIR, XFD and RIP's disk and tools (the loaded disk's, core/MountedDisk).
    void SetRipHost(core::ArRipHost rip) { m_ripHost = std::move(rip); }
    // A command that started a tool job (XFD, RIP) prints again when the job ends: while
    // ToolJobsPending(), those lines collect for TakeLateOutput(), as in the console window.
    bool ToolJobsPending() const { return m_interp && m_interp->PendingToolJobs() > 0; }
    std::string TakeLateOutput();

    // Names and descriptions for a $DFF000 byte offset, from assets/custom_registers.json.
    std::string CustomRegisterName(uint32_t offset) const;
    std::string CustomRegisterDescription(uint32_t offset) const;

private:
    void LoadCustomRegisterNames();
    void BuildInterpreter();
    void RefreshMemoryRegions();

    HeadlessHost* m_headless;
    core::MemoryAnnotations* m_annotations;
    DocumentLoader m_loadDocument;

    core::ArMemoryAccess m_mem;
    core::Disassembler m_disassembler;
    std::unique_ptr<core::ArCommandInterpreter> m_interp;

    nlohmann::json m_customRegsDef;
    std::map<uint32_t, std::string> m_customRegNames;
    std::map<uint32_t, std::string> m_customRegDesc;

    // While a command runs, every line the interpreter emits is appended here.
    std::string* m_captureSink = nullptr;
    core::ArRipHost m_ripHost;
    // Lines a captured command printed after it returned (see TakeLateOutput)
    std::string m_lateOutput;
    bool m_collectLate = false;
};

} // namespace adm::headless

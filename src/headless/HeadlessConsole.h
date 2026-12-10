#pragma once

#include <map>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/Disassembler.h"

namespace adm::core {
class EmulatorStateStore;
class MemoryAnnotations;
} // namespace adm::core

namespace adm::headless {

class HeadlessMachine;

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
    HeadlessConsole(HeadlessMachine* machine, core::EmulatorStateStore* states,
                    core::MemoryAnnotations* annotations);

    // Runs one console line and returns what it printed. An interactive mode a command enters
    // (M's hex editor, A's assembler) stays entered for the next line, as in the window.
    std::string RunCommandCapture(const std::string& cmd);

    // The machine stopped by itself: lets the interpreter consume what stopped it.
    void OnDebugBreak();

    // Names and descriptions for a $DFF000 byte offset, from assets/custom_registers.json.
    std::string CustomRegisterName(uint32_t offset) const;
    std::string CustomRegisterDescription(uint32_t offset) const;

private:
    void LoadCustomRegisterNames();
    void BuildInterpreter();
    void RefreshMemoryRegions();

    HeadlessMachine* m_machine;
    core::EmulatorStateStore* m_states;
    core::MemoryAnnotations* m_annotations;

    core::ArMemoryAccess m_mem;
    core::Disassembler m_disassembler;
    std::unique_ptr<core::ArCommandInterpreter> m_interp;

    nlohmann::json m_customRegsDef;
    std::map<uint32_t, std::string> m_customRegNames;
    std::map<uint32_t, std::string> m_customRegDesc;

    // While a command runs, every line the interpreter emits is appended here.
    std::string* m_captureSink = nullptr;
};

} // namespace adm::headless

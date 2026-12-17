#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace adm::core {

/**
 * @brief An IEEE 1364 value change dump (VCD), written as it goes - for GTKWave and friends.
 *
 * Declare the variables first (in scopes), then Begin() writes the header. From there each
 * moment is staged with Set / SetX / SetZ and closed with Emit(time), which writes a `#time`
 * line and the variables whose value changed - nothing at all when none did. The first Emit
 * writes every variable's value in a $dumpvars block.
 *
 * Times are integers in the header's timescale and must not go backwards: an Emit at an
 * earlier time than the last is written at the last time instead (and counted).
 */
class VcdWriter
{
public:
    VcdWriter() = default;
    ~VcdWriter();
    VcdWriter(const VcdWriter&) = delete;
    VcdWriter& operator=(const VcdWriter&) = delete;

    struct Header
    {
        std::string date;      // free text; empty: left out
        std::string version;   // the program that wrote the file
        std::string comment;   // free text, may run over several lines
        std::string timescale; // "1ps", "1ns" ...
        std::string topScope;  // the module everything is declared in
    };

    // Declarations: a variable belongs to the scope open when it is added (nested in the top
    // scope). Returns the variable's index, for Set.
    void PushScope(const std::string& name);
    void PopScope();
    int AddWire(const std::string& name, int width);

    // Opens the file and writes the header, up to $enddefinitions. Every scope pushed must have
    // been popped.
    bool Begin(const std::filesystem::path& path, const Header& header, std::string& error);

    // Stage a value for the next Emit. A value wider than the variable is cut to its width.
    void Set(int var, uint64_t value);
    void SetX(int var); // unknown
    void SetZ(int var); // undriven

    // Writes the staged changes at `time`. `stamp`: write the `#time` line even when nothing
    // changed - the end of a dump, so its last values have a width.
    void Emit(uint64_t time, bool stamp = false);
    // A $comment at the current point of the dump.
    void Comment(const std::string& text);

    // Flushes and closes. False when a write failed somewhere along the way.
    bool Close(std::string& error);

    [[nodiscard]] bool IsOpen() const { return m_out.is_open(); }
    [[nodiscard]] size_t VarCount() const { return m_vars.size(); }
    [[nodiscard]] uint64_t BytesWritten() const { return m_bytes + m_buffer.size(); }
    [[nodiscard]] uint64_t LastTime() const { return m_lastTime; }
    [[nodiscard]] uint64_t TimesClamped() const { return m_clamped; }
    [[nodiscard]] uint64_t Emits() const { return m_emits; }

    // The short identifier a variable is written with: base 94 over '!'..'~'.
    static std::string IdentifierFor(int index);

private:
    enum class State : uint8_t { Value, X, Z };
    struct Var
    {
        std::string name;
        std::string id;
        int width = 1;
        int scope = 0; // index into m_scopes
        uint64_t value = 0;
        State state = State::X;
        uint64_t staged = 0;
        State stagedState = State::X;
        bool dirty = false;
    };
    struct Scope
    {
        std::string name;
        int parent = -1;
    };

    void Stage(int var, uint64_t value, State state);
    void AppendValue(const Var& v);
    void FlushBuffer();

    std::vector<Scope> m_scopes;
    std::vector<int> m_scopeStack;
    std::vector<Var> m_vars;
    std::vector<int> m_dirty;
    std::ofstream m_out;
    std::string m_buffer;
    uint64_t m_bytes = 0;
    uint64_t m_lastTime = 0;
    uint64_t m_clamped = 0;
    uint64_t m_emits = 0;
    bool m_dumpedVars = false;
    bool m_timeWritten = false;
    bool m_failed = false;
};

} // namespace adm::core

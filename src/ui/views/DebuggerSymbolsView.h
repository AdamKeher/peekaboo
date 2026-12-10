#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "../../core/ProgramSymbols.h"

namespace adm::ui {

struct AddressActionContext;

/**
 * @brief The Symbols window: every symbol of the program being debugged, searchable.
 *
 * ELF symbols of every kind (functions, data objects, assembler labels), the HUNK_SYMBOL
 * entries of a plain hunk executable loaded here, and the user's own labels, each at its
 * address in this run. The address is the shared hyperlink: left-click goes to the
 * Disassembly (code) or Memory (data) window, right-click opens the usual address menu with
 * breakpoints and watchpoints. Double-clicking a row does the left-click.
 *
 * Owns nothing but its filter and sort: DebuggerView collects the symbols and owns the hunk
 * symbol set, and feeds the list in before every Draw().
 */
class DebuggerSymbolsView
{
public:
    void Draw();

    bool* GetOpenPtr() { return &m_open; }
    bool IsOpen() const { return m_open; }
    void Open() { m_open = true; }
    void Restore(bool open)
    {
        m_open = open;
        if (open)
            m_noFocus = true;
    }

    void SetAddressContext(const AddressActionContext* ctx) { m_addrCtx = ctx; }

    /// The list to show, sorted by address, and what it came from ("a.elf", "demo (hunks)").
    /// `generation` changes whenever the list does, so the filtered view is rebuilt only then.
    void SetSymbols(const std::vector<core::ProgramSymbol>* symbols, std::string source,
                    uint64_t generation)
    {
        m_symbols = symbols;
        m_source = std::move(source);
        if (generation != m_generation) {
            m_generation = generation;
            m_viewDirty = true;
        }
    }

    /// Whether an executable's HUNK_SYMBOL table is loaded, and whether it was found in memory.
    void SetHunkState(bool loaded, bool placed)
    {
        m_hunkLoaded = loaded;
        m_hunkPlaced = placed;
    }

    // "Load Executable..." asks for a file; "Locate" walks the running process's seglist
    // again; "Unload" drops the table.
    std::function<void()> onLoadExecutable;
    std::function<void()> onLocate;
    std::function<void()> onUnloadExecutable;

private:
    void RebuildView();
    void Navigate(const core::ProgramSymbol& sym);

    bool m_open = false;
    bool m_noFocus = false;
    const AddressActionContext* m_addrCtx = nullptr;

    const std::vector<core::ProgramSymbol>* m_symbols = nullptr;
    std::string m_source;
    uint64_t m_generation = ~0ull;
    bool m_hunkLoaded = false;
    bool m_hunkPlaced = false;

    core::SymbolFilter m_filter;
    char m_filterText[128] = {};
    // Indices into *m_symbols that pass the filter, in the table's sort order.
    std::vector<size_t> m_view;
    bool m_viewDirty = true;
    int m_sortColumn = 1; // address
    bool m_sortAscending = true;
    int m_selected = -1; // index into *m_symbols
};

} // namespace adm::ui

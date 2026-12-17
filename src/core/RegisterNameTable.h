#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace adm::core {

/**
 * @brief Custom-register names and descriptions from assets/custom_registers.json.
 *
 * The register log's names, for the Register Operations window and for the snapshots the console
 * and the MCP tools hand out: one table, so the window, the application and peekaboo-headless
 * name a write alike. Loaded on first use (relative to the working directory, as every asset is)
 * and cached per offset.
 */
class RegisterNameTable
{
public:
    // The register's short name ("BPLCON0"); "-" for an offset the table does not know.
    const std::string& Name(uint16_t offset) const;
    // Its one-line description; empty when the table has none.
    const std::string& Description(uint16_t offset) const;
    // Whether the table marks it as a colour register.
    bool IsColor(uint16_t offset) const;

private:
    struct Entry
    {
        bool resolved = false;
        std::string name;
        std::string description;
        bool isColor = false;
    };
    static constexpr int kSlots = 256; // $000-$1FE, word registers
    const Entry& Lookup(uint16_t offset) const;
    mutable std::array<Entry, kSlots> m_entries{};
};

} // namespace adm::core

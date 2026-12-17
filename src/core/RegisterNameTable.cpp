#include "RegisterNameTable.h"

#include <cstdio>
#include <fstream>

#include <nlohmann/json.hpp>

namespace adm::core {

namespace {
const std::string kUnknownName = "-";

// Parsed once per process: the file is ~60 KB and every table reads the same one.
const nlohmann::json& Definitions()
{
    static const nlohmann::json defs = [] {
        std::ifstream f("assets/custom_registers.json");
        if (!f.is_open())
            return nlohmann::json::object();
        nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
        return j.is_object() ? j : nlohmann::json::object();
    }();
    return defs;
}
} // namespace

const RegisterNameTable::Entry& RegisterNameTable::Lookup(uint16_t offset) const
{
    Entry& e = m_entries[static_cast<size_t>((offset >> 1) & (kSlots - 1))];
    if (e.resolved)
        return e;
    e.resolved = true;

    char hex[16];
    std::snprintf(hex, sizeof(hex), "%03X", static_cast<unsigned>(offset & 0x1FEu));
    const auto& defs = Definitions();
    const auto it = defs.find(hex);
    if (it == defs.end() || !it->is_object())
        return e;
    if (it->contains("name") && (*it)["name"].is_string())
        e.name = (*it)["name"].get<std::string>();
    if (it->contains("description") && (*it)["description"].is_string())
        e.description = (*it)["description"].get<std::string>();
    if (it->contains("is_color") && (*it)["is_color"].is_boolean())
        e.isColor = (*it)["is_color"].get<bool>();
    return e;
}

const std::string& RegisterNameTable::Name(uint16_t offset) const
{
    const Entry& e = Lookup(offset);
    return e.name.empty() ? kUnknownName : e.name;
}

const std::string& RegisterNameTable::Description(uint16_t offset) const
{
    return Lookup(offset).description;
}

bool RegisterNameTable::IsColor(uint16_t offset) const { return Lookup(offset).isColor; }

} // namespace adm::core

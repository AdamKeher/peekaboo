#include "core/CoreWords.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

using adm::core::CoreWords;

namespace {

// What the host says for each message written for PuAE (the WinUAE migration's phase 1, item 12).
const std::vector<std::pair<std::string, std::string>> kNativeWords = {
    {"Error: Copper stepping needs core 1.112.0 or later",
     "Error: Copper stepping isn't in this core"},
    {"Error: chipset checks need core 1.114.0 or later",
     "Error: chipset checks aren't in this core"},
    {"Needs core 1.108.0 or later.", "Not in this core."},
    {"this core cannot change PCMCIA cards (needs core 1.135.0)",
     "this core cannot change PCMCIA cards"},
    {"Error: the loaded core has no fault injection (PuAE 1.131.2 or later)",
     "Error: the loaded core has no fault injection"},
    {"Error: this PuAE core has no host serial port (core 1.89.0 or later)",
     "Error: this core has no host serial port"},
    {"No chipset check report: is a machine running on core 1.114.0 or later?",
     "No chipset check report: is a machine running?"},
    {"Host mounts: PuAE accepted generated config 'x.uae'",
     "Host mounts: the core accepted generated config 'x.uae'"},
    {"Error: the loaded PuAE core predates the register-log patch - rebuild it.",
     "Error: the loaded core has no register-log patch."},
    {"Note: this PuAE core has no protection hooks - rebuild it with scripts/build_puae, or "
     "locks will have no effect.",
     "Note: this core has no protection hooks."},
    {"Core has no Paula tap - peak/rms columns read 0 (rebuild PuAE).",
     "Core has no Paula tap - peak/rms columns read 0."},
    {"Error: FloppyBridge unavailable (core older than PuAE 1.36.0?)",
     "Error: FloppyBridge unavailable"},
    {"This PuAE core cannot identify ROMs - rebuild it (needs core 1.96.0).",
     "This core cannot identify ROMs."},
    // Nothing to do.
    {"Breakpoint 1 at $00FC0000", "Breakpoint 1 at $00FC0000"},
};

} // namespace

TEST(CoreWords, TheCoreIsToldWhatItLacks)
{
    for (const auto& [puae, native] : kNativeWords)
        EXPECT_EQ(CoreWords(puae), native) << puae;
}

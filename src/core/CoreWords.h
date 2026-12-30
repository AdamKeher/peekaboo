#pragma once

#include <string>

namespace adm::core {

// How the host words what the loaded core lacks (the WinUAE migration's phase 1, item 12).
// Whether a core lacks something is always its caps' answer (the Has*() calls); this only
// words it. Messages written for PuAE name the core version that added a feature ("needs core
// 1.112.0 or later", "(PuAE 1.131.2 or later)", "rebuild it with scripts/build_puae"). The
// core is told what it lacks instead, with no PuAE version and no rebuild hint. (Until phase
// 5's cutover a PuAE core kept the messages as written.)

// Whether CoreWords would change `text`: cheap, for paths that emit many lines.
bool CoreWordsApply(const std::string& text);

// `text` without PuAE's versions and rebuild hints ("Copper stepping needs core 1.112.0 or
// later" -> "Copper stepping isn't in this core").
std::string CoreWords(const std::string& text);

} // namespace adm::core

#pragma once

// UTF-8 <-> ISO-8859-1, for text that crosses to and from the Amiga (its clipboard, its
// console): the Amiga's character set is ISO-8859-1.

#include <string>

namespace adm::core {

// Code points past U+00FF become '?'; a malformed sequence becomes one '?' per byte.
std::string Utf8ToLatin1(const std::string& utf8);
std::string Latin1ToUtf8(const std::string& latin1);

} // namespace adm::core

#pragma once

#include <cstdint>
#include <vector>

#include "ByteStream.h"
#include "FrameInput.h"

namespace adm::core {

// One frame's input, as bytes. This is the encoding FrameHistory writes inside its timeline
// entries and scenario files write in their INPT chunk. Neither container versions a record
// on its own: each carries one version for the whole stream (FrameHistory::kSerialVersion,
// ScenarioFile::kVersion) and hands it to ReadFrameInput, so a change here means a version
// bump on BOTH containers.
//
// Version 1 (the layout both have always written):
//   joypad[0]      uint16
//   joypad[1]      uint16
//   mouseDeltaX    int16 (as uint16)
//   mouseDeltaY    int16 (as uint16)
//   mouseButtons   uint8
//   keysDown       uint32 count, then count x uint16
//   keyEvents      uint32 count, then count x { uint16 key, uint8 down }
//
// Version 2 appends the analog sticks and the light pen:
//   portFlags      uint8: bit 0 the analog axes follow, bit 1 a light pen follows; the rest 0
//   analog         (bit 0) Amiga port 0's four axes, then port 1's, int16 each (as uint16)
//   pen            (bit 1) u, v: IEEE-754 doubles (their bits as uint64), each 0..1; then
//                  uint8: bit 0 trigger, bit 1 inside, the rest 0
// Axes that are all zero are left out, so a frame nothing analog touched costs one byte.
// A version 1 record reads back with every axis zero and no pen.
constexpr uint32_t kFrameInputVersion = 2;

// Writes one record in kFrameInputVersion's layout.
void WriteFrameInput(std::vector<uint8_t>& out, const FrameInput& in);

// Reads one record written in `version`'s layout (1 .. kFrameInputVersion; anything else is
// refused). Returns false on a truncated or implausible stream, having consumed an
// unspecified amount of it — callers treat a false as fatal to the whole stream. The count
// fields are checked against what is actually left before they are trusted, so a corrupt
// length cannot make this reserve gigabytes; a pen off the picture's 0..1 or not a number
// is refused, since the replay would hand it to the core.
bool ReadFrameInput(ByteReader& r, FrameInput& out, uint32_t version);

} // namespace adm::core

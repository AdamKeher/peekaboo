#pragma once

// A MIDI keyboard for tests, with no device and no driver: the core library's winmm input calls
// are pointed at stand-ins, and a message sent here reaches the core through the callback it gave
// midiInOpen(), as a device's would.

#include <cstdint>

namespace adm::test {

// Points the loaded core's midiIn* imports here. False where the core has none (not Windows).
bool InstallFakeMidiInput(void* library);

// The core has opened the device and started it since InstallFakeMidiInput().
bool FakeMidiInputStarted();

// One short message, packed as winmm packs it: status | data1 << 8 | data2 << 16.
void SendFakeMidi(uint32_t message);

} // namespace adm::test

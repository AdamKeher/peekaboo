#pragma once

namespace adm::core {

// Sleeps the calling thread for `seconds`, to within about a millisecond. Windows' Sleep() is
// as coarse as the system timer (15.6 ms unless something raised it), so there it waits on a
// high-resolution waitable timer instead (Windows 10 1803 and later; a plain one before).
// The main loop's pace when no display paces it (main.cpp).
void SleepPrecise(double seconds);

} // namespace adm::core

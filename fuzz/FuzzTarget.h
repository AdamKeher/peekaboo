#pragma once

// One fuzz target per file reader, written once and built two ways:
//
// - PEEKABOO_LIBFUZZER (the Linux clang build, PEEKABOO_FUZZ=ON): the target is the binary's
//   LLVMFuzzerTestOneInput, one executable per target, with ASan + UBSan.
// - otherwise (every platform's normal build): the target registers itself by name with the
//   corpus-replay driver (fuzz_replay), which runs it over the checked-in seeds and every
//   crasher kept so far. That is how the bugs fuzzing found stay fixed on Windows too.
//
// A target returns 0. It must not leak, keep state between inputs, or write anywhere but a
// temporary file of its own.

#include <cstddef>
#include <cstdint>

namespace adm::fuzz {

using TargetFn = int (*)(const uint8_t* data, size_t size);

/// Adds a target to the replay driver's table. Returns true so it can initialise a static.
bool RegisterTarget(const char* name, TargetFn fn);

} // namespace adm::fuzz

#if defined(PEEKABOO_LIBFUZZER)
#define PEEKABOO_FUZZ_TARGET(name)                                                                 \
    extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
#else
#define PEEKABOO_FUZZ_TARGET(name)                                                                 \
    static int PeekabooFuzz_##name(const uint8_t* data, size_t size);                              \
    [[maybe_unused]] static const bool kPeekabooFuzzRegistered_##name =                            \
        ::adm::fuzz::RegisterTarget(#name, &PeekabooFuzz_##name);                                  \
    static int PeekabooFuzz_##name(const uint8_t* data, size_t size)
#endif

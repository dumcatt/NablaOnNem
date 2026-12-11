#pragma once
#include <cstddef>
#include <cstdint>

// Finds the NablaOnNem hook points in a loaded soundvoltex.dll without fixed
// addresses, so the bridge keeps working across game updates. Everything is
// derived from data the compiler keeps stable between builds: RTTI class
// names, std::function thunks, the import table and the x64 unwind table.
namespace resolver {

struct Targets {
    uintptr_t ufcApiCreate = 0;  // bmio::api::SoundVoltexLedUfc factory
    uintptr_t kfcPull = 0;       // bmio::api::SoundVoltexLedKfc pull
    uintptr_t popPull = 0;       // bmio::api::SoundVoltexPopLedKfc pull
    uintptr_t kfcOutputVt = 0;   // AcioBi2a SoundVoltexLedKfcImpl Output vtable
    uintptr_t popOutputVt = 0;   // AcioBi2a SoundVoltexPopLedKfcImpl Output vtable
    size_t ufcBufOff[3] = {};    // frame buffers inside the UFC api object
};

using LogFn = void (*)(const char* fmt, ...);

// Returns true when every target was found exactly once. All addresses are
// absolute (module base already added).
bool Resolve(uintptr_t moduleBase, Targets& out, LogFn log);

} // namespace resolver

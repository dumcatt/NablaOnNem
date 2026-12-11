#pragma once
#include <cstdint>

namespace hook {

// Installs an inline x64 detour on `target` redirecting to `detour`.
// On success, `*origOut` receives a callable trampoline invoking the original function.
bool InstallHook(void* target, void* detour, void** origOut);

// Restores all installed hooks and frees trampoline pages.
void RemoveAllHooks();

// Decodes the length of a single x64 instruction at `code`. Returns 0 on unsupported/invalid opcodes.
int DecodeInstructionLength(const uint8_t* code);

} // namespace hook

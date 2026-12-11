#include "hook.h"
#include <windows.h>
#include <cstring>
#include <vector>

namespace hook {

namespace {

struct InstalledHook {
    uint8_t* target = nullptr;
    uint8_t* trampoline = nullptr;
    uint8_t origBytes[32]{};
    size_t stolenLen = 0;
};

std::vector<InstalledHook> g_hooks;

bool IsRex(uint8_t b) { return b >= 0x40 && b <= 0x4F; }

bool IsLegacyPrefix(uint8_t b) {
    switch (b) {
    case 0x26: case 0x2E: case 0x36: case 0x3E:
    case 0x64: case 0x65: case 0x66: case 0x67:
    case 0xF0: case 0xF2: case 0xF3:
        return true;
    default:
        return false;
    }
}

int ModRmTailLen(const uint8_t* p, bool addr16) {
    uint8_t modrm = *p;
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t rm = modrm & 7;
    if (mod == 3) return 1;
    if (addr16) {
        if (mod == 0 && rm == 6) return 3;
        if (mod == 1) return 2;
        if (mod == 2) return 3;
        return 1;
    }
    int len = 1;
    if (rm == 4) {
        uint8_t sib = p[1];
        len += 1;
        uint8_t base = sib & 7;
        if (mod == 0 && base == 5) len += 4;
    } else if (mod == 0 && rm == 5) {
        len += 4;
    }
    if (mod == 1) len += 1;
    else if (mod == 2) len += 4;
    return len;
}

void* AllocNearPage(void* target) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t base = reinterpret_cast<uintptr_t>(target);
    const uintptr_t minAddr = (base > 0x70000000ULL) ? (base - 0x70000000ULL) : 0x10000ULL;
    const uintptr_t maxAddr = base + 0x70000000ULL;

    uintptr_t probe = (base & ~(gran - 1));
    for (int i = 0; i < 4096; ++i) {
        uintptr_t lo = (probe > static_cast<uintptr_t>(i) * gran) ? (probe - static_cast<uintptr_t>(i) * gran) : 0;
        if (lo >= minAddr) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(lo), gran, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
        uintptr_t hi = probe + static_cast<uintptr_t>(i) * gran;
        if (hi <= maxAddr) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(hi), gran, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
    }
    return nullptr;
}

void WriteAbsJump(uint8_t* dst, uint64_t addr) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    std::memcpy(dst + 6, &addr, sizeof(addr));
}

} // namespace

int DecodeInstructionLength(const uint8_t* code) {
    int i = 0;
    bool op66 = false;
    bool addr67 = false;
    bool rexW = false;

    while (i < 4 && IsLegacyPrefix(code[i])) {
        if (code[i] == 0x66) op66 = true;
        if (code[i] == 0x67) addr67 = true;
        ++i;
    }
    if (IsRex(code[i])) {
        rexW = (code[i] & 0x08) != 0;
        ++i;
    }

    uint8_t op = code[i++];
    if (op == 0x0F) {
        uint8_t op2 = code[i++];
        if (op2 >= 0x80 && op2 <= 0x8F) return i + 4; // Jcc rel32
        if (op2 == 0x1F || op2 == 0x10 || op2 == 0x11 || op2 == 0x28 || op2 == 0x29 ||
            op2 == 0x2E || op2 == 0x2F || (op2 >= 0x40 && op2 <= 0x4F) ||
            op2 == 0xAF || op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) {
            return i + ModRmTailLen(code + i, addr67);
        }
        return 0;
    }

    // Single-byte push/pop/ret/nop/int3
    if ((op >= 0x50 && op <= 0x5F) || op == 0x90 || op == 0xC3 || op == 0xCC) {
        return i;
    }
    // Short branches / rel8
    if ((op >= 0x70 && op <= 0x7F) || op == 0xEB) return i + 1;
    // Near call/jmp rel32
    if (op == 0xE8 || op == 0xE9) return i + 4;
    // Mov reg, imm64 / imm32
    if (op >= 0xB8 && op <= 0xBF) {
        return i + (rexW ? 8 : (op66 ? 2 : 4));
    }
    if (op >= 0xB0 && op <= 0xB7) return i + 1;

    // Group 1 / ALU / MOV / LEA / TEST / XCHG with ModRM
    if ((op <= 0x3B && (op & 7) <= 3) || op == 0x63 ||
        op == 0x84 || op == 0x85 || (op >= 0x88 && op <= 0x8D) || op == 0x8F || op == 0xFF) {
        return i + ModRmTailLen(code + i, addr67);
    }
    // ModRM + imm8
    if (op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6) {
        return i + ModRmTailLen(code + i, addr67) + 1;
    }
    // ModRM + imm32/16
    if (op == 0x81 || op == 0xC7) {
        return i + ModRmTailLen(code + i, addr67) + (op66 ? 2 : 4);
    }
    // F6 / F7 (test/not/neg/mul/div)
    if (op == 0xF6 || op == 0xF7) {
        uint8_t reg = (code[i] >> 3) & 7;
        int mlen = ModRmTailLen(code + i, addr67);
        if (reg == 0 || reg == 1) {
            return i + mlen + (op == 0xF6 ? 1 : (op66 ? 2 : 4));
        }
        return i + mlen;
    }
    // AL/RAX immediate ops
    if (op == 0x04 || op == 0x0C || op == 0x14 || op == 0x1C ||
        op == 0x24 || op == 0x2C || op == 0x34 || op == 0x3C || op == 0xA8) {
        return i + 1;
    }
    if (op == 0x05 || op == 0x0D || op == 0x15 || op == 0x1D ||
        op == 0x25 || op == 0x2D || op == 0x35 || op == 0x3D || op == 0xA9) {
        return i + (op66 ? 2 : 4);
    }
    return 0;
}

bool InstallHook(void* targetPtr, void* detourPtr, void** origOut) {
    if (!targetPtr || !detourPtr) return false;
    uint8_t* target = reinterpret_cast<uint8_t*>(targetPtr);

    size_t stolen = 0;
    while (stolen < 5) {
        int len = DecodeInstructionLength(target + stolen);
        if (len <= 0 || stolen + len > 24) return false;
        stolen += static_cast<size_t>(len);
    }

    uint8_t* tramp = reinterpret_cast<uint8_t*>(AllocNearPage(target));
    if (!tramp) return false;

    // Copy & relocate instructions into trampoline.
    // Put trampoline entry at tramp+0, and detour relay (if needed) after tramp+64.
    size_t srcOff = 0;
    size_t dstOff = 0;
    while (srcOff < stolen) {
        int len = DecodeInstructionLength(target + srcOff);
        const uint8_t* src = target + srcOff;

        // Check for E8/E9 rel32
        int pfx = 0;
        while (pfx < 4 && IsLegacyPrefix(src[pfx])) ++pfx;
        if (IsRex(src[pfx])) ++pfx;

        if (src[pfx] == 0xE8 || src[pfx] == 0xE9) {
            int32_t rel = 0;
            std::memcpy(&rel, src + pfx + 1, 4);
            intptr_t absTarget = reinterpret_cast<intptr_t>(src + len) + rel;
            intptr_t newRel = absTarget - reinterpret_cast<intptr_t>(tramp + dstOff + len);
            if (newRel < INT32_MIN || newRel > INT32_MAX) {
                VirtualFree(tramp, 0, MEM_RELEASE);
                return false;
            }
            std::memcpy(tramp + dstOff, src, static_cast<size_t>(len));
            int32_t rel32 = static_cast<int32_t>(newRel);
            std::memcpy(tramp + dstOff + pfx + 1, &rel32, 4);
            dstOff += static_cast<size_t>(len);
        } else {
            // Check for ModRM RIP-relative [rip + disp32] (mod==0 && rm==5)
            std::memcpy(tramp + dstOff, src, static_cast<size_t>(len));
            uint8_t op = src[pfx];
            int modrmOff = -1;
            if (op == 0x0F) {
                uint8_t op2 = src[pfx + 1];
                if (!(op2 >= 0x80 && op2 <= 0x8F)) modrmOff = pfx + 2;
            } else if ((op <= 0x3B && (op & 7) <= 3) || op == 0x63 ||
                       op == 0x81 || op == 0x83 || op == 0x84 || op == 0x85 ||
                       (op >= 0x88 && op <= 0x8D) || op == 0x8F || op == 0xC6 ||
                       op == 0xC7 || op == 0xF6 || op == 0xF7 || op == 0xFF) {
                modrmOff = pfx + 1;
            }
            if (modrmOff >= 0 && modrmOff + 5 <= len) {
                uint8_t modrm = src[modrmOff];
                if (((modrm >> 6) & 3) == 0 && (modrm & 7) == 5) {
                    int32_t disp = 0;
                    std::memcpy(&disp, src + modrmOff + 1, 4);
                    intptr_t absMem = reinterpret_cast<intptr_t>(src + len) + disp;
                    intptr_t newDisp = absMem - reinterpret_cast<intptr_t>(tramp + dstOff + len);
                    if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                        VirtualFree(tramp, 0, MEM_RELEASE);
                        return false;
                    }
                    int32_t disp32 = static_cast<int32_t>(newDisp);
                    std::memcpy(tramp + dstOff + modrmOff + 1, &disp32, 4);
                }
            }
            dstOff += static_cast<size_t>(len);
        }
        srcOff += static_cast<size_t>(len);
    }

    WriteAbsJump(tramp + dstOff, reinterpret_cast<uint64_t>(target + stolen));

    // Place an absolute jump relay at tramp + 64 so the 5-byte E9 jump at target always reaches detour.
    uint8_t* relay = tramp + 64;
    WriteAbsJump(relay, reinterpret_cast<uint64_t>(detourPtr));

    intptr_t detourRel = reinterpret_cast<intptr_t>(relay) - reinterpret_cast<intptr_t>(target + 5);
    if (detourRel < INT32_MIN || detourRel > INT32_MAX) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    InstalledHook rec{};
    rec.target = target;
    rec.trampoline = tramp;
    rec.stolenLen = stolen;
    std::memcpy(rec.origBytes, target, stolen);

    DWORD oldProt = 0;
    if (!VirtualProtect(target, stolen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    target[0] = 0xE9;
    int32_t rel32 = static_cast<int32_t>(detourRel);
    std::memcpy(target + 1, &rel32, 4);
    for (size_t i = 5; i < stolen; ++i) target[i] = 0x90;
    VirtualProtect(target, stolen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), target, stolen);
    FlushInstructionCache(GetCurrentProcess(), tramp, 128);

    g_hooks.push_back(rec);
    if (origOut) *origOut = tramp;
    return true;
}

void RemoveAllHooks() {
    for (auto it = g_hooks.rbegin(); it != g_hooks.rend(); ++it) {
        DWORD oldProt = 0;
        if (VirtualProtect(it->target, it->stolenLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(it->target, it->origBytes, it->stolenLen);
            VirtualProtect(it->target, it->stolenLen, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), it->target, it->stolenLen);
        }
        if (it->trampoline) VirtualFree(it->trampoline, 0, MEM_RELEASE);
    }
    g_hooks.clear();
}

} // namespace hook

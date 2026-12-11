// NablaOnNem probe build.
//
// Goal: find out whether KFC7 (soundvoltex.dll 0x694cd6fa) still produces
// Valkyrie (UFC) tape LED data when the "Force BIO2 (KFC) IO in Valkyrie mode"
// patch is on, and what reaches the BIO2/BI2A LED queues.
//
// It only observes: every hook calls straight through to the original.
//
// Hook points (RVAs in soundvoltex.dll, KFC7 0x694cd6fa):
//   0x5ade80  bmio::api::SoundVoltexLedUfc factory  (out shared_ptr*, IHal*)
//             object is 0xF80 bytes; three 428-colour RGB frame buffers at
//             +0x060, +0x564, +0xA68 (1284 bytes each), field at +0xF70.
//   0x5ae080  UFC LED api pull    (called by the UFC HAL each IO tick)
//   0x5ae480  KFC (BI2A RGB) LED api pull (called by the BI2A HAL)
//   0x5ae7f0  PopKfc (button lamp) LED api pull (called by the BI2A HAL)
//             the api queue's pending count is at this+0x80
//   0x619050  UFC HAL tape LED write (calls AIO_IOB2_BI2X_UFC::SetTapeLedData)
// IAT hooks in soundvoltex.dll on libaio-iob2_video.dll:
//   AIO_IOB2_BI2X_UFC::SetTapeLedData / SetPlayerButtonLamp
//
// The newest UFC frame is also mirrored into the "sdvxrgb" shared memory
// (same layout as hlcm0/sdvx-rgb) so its viewer/hid_send can show it.

#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "hook.h"

namespace {

constexpr DWORD kExpectedTimestamp = 0x694cd6fa;

constexpr uintptr_t RVA_UFC_API_CREATE = 0x5ade80;
constexpr uintptr_t RVA_UFC_API_PULL = 0x5ae080;
constexpr uintptr_t RVA_KFC_API_PULL = 0x5ae480;
constexpr uintptr_t RVA_POP_API_PULL = 0x5ae7f0;
constexpr uintptr_t RVA_UFC_HAL_TAPE = 0x619050;
constexpr uintptr_t RVA_BIO2_PATCH = 0x586c35; // 87 05 = stock, A7 0C = Force BIO2

constexpr size_t kUfcBufOff[3] = {0x60, 0x564, 0xA68};
constexpr size_t kUfcBufLen = 0x504; // 428 RGB
constexpr size_t kUfcFieldF70 = 0xF70;
constexpr size_t kApiQueueCount = 0x80;

// sdvx-rgb strip layout (index into the 428-colour buffer)
constexpr int kStripStart[10] = {0, 74, 86, 98, 154, 210, 304, 316, 328, 342};
constexpr int kStripLen[10] = {74, 12, 12, 56, 56, 94, 12, 12, 14, 86};
constexpr const char* kStripName[10] = {
    "title", "spk_UL", "spk_UR", "wing_L", "wing_R",
    "panel", "spk_LL", "spk_LR", "woofer", "v_unit"};

uintptr_t g_sv = 0;
HANDLE g_thread = nullptr;
volatile bool g_stop = false;

// ---------------------------------------------------------------- logging
CRITICAL_SECTION g_logCs;

void Log(const char* fmt, ...) {
    EnterCriticalSection(&g_logCs);
    FILE* f = nullptr;
    fopen_s(&f, "nablaonnem_probe.log", "a");
    if (f) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        std::fprintf(f, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(f, fmt, ap);
        va_end(ap);
        std::fputc('\n', f);
        std::fclose(f);
    }
    LeaveCriticalSection(&g_logCs);
}

// Copy memory that may have been freed by the game without crashing.
bool SafeCopy(void* dst, const void* src, size_t len) {
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint64_t SafeReadU64(uintptr_t addr, bool* ok) {
    uint64_t v = 0;
    *ok = SafeCopy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
    return v;
}

uintptr_t VtableRva(const void* obj) {
    bool ok = false;
    uintptr_t vt = static_cast<uintptr_t>(SafeReadU64(reinterpret_cast<uintptr_t>(obj), &ok));
    if (!ok || vt < g_sv) return 0;
    return vt - g_sv;
}

// ---------------------------------------------------------------- counters
struct PullStats {
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> callsWithPending{0};
    std::atomic<uint64_t> pendingTotal{0};
    std::atomic<uintptr_t> lastThis{0};
    std::atomic<uintptr_t> lastHal{0};
    std::atomic<uintptr_t> lastOutput{0};
};

PullStats g_ufcPull, g_kfcPull, g_popPull;
std::atomic<uint64_t> g_halTapeCalls{0};
std::atomic<uint64_t> g_iatTapeCalls[10];
std::atomic<uint64_t> g_iatButtonCalls{0};
std::atomic<uint32_t> g_iatButtonState{0};
std::atomic<uintptr_t> g_ufcApi{0};
std::atomic<uint64_t> g_ufcApiCreates{0};

// ---------------------------------------------------------------- hooks
using PullFn = void(__fastcall*)(void* self, void* hal, void* output);
PullFn g_origUfcPull = nullptr, g_origKfcPull = nullptr, g_origPopPull = nullptr;

void RecordPull(PullStats& s, void* self, void* hal, void* output) {
    s.calls++;
    s.lastThis = reinterpret_cast<uintptr_t>(self);
    s.lastHal = reinterpret_cast<uintptr_t>(hal);
    s.lastOutput = reinterpret_cast<uintptr_t>(output);
    bool ok = false;
    uint64_t pending = SafeReadU64(reinterpret_cast<uintptr_t>(self) + kApiQueueCount, &ok);
    if (ok && pending) {
        s.callsWithPending++;
        s.pendingTotal += pending;
    }
}

void __fastcall UfcPullHook(void* self, void* hal, void* output) {
    RecordPull(g_ufcPull, self, hal, output);
    g_origUfcPull(self, hal, output);
}
void __fastcall KfcPullHook(void* self, void* hal, void* output) {
    RecordPull(g_kfcPull, self, hal, output);
    g_origKfcPull(self, hal, output);
}
void __fastcall PopPullHook(void* self, void* hal, void* output) {
    RecordPull(g_popPull, self, hal, output);
    g_origPopPull(self, hal, output);
}

using UfcCreateFn = void**(__fastcall*)(void** outShared, void* hal);
UfcCreateFn g_origUfcCreate = nullptr;

void** __fastcall UfcCreateHook(void** outShared, void* hal) {
    void** r = g_origUfcCreate(outShared, hal);
    void* obj = outShared ? outShared[0] : nullptr;
    g_ufcApi = reinterpret_cast<uintptr_t>(obj);
    g_ufcApiCreates++;
    Log("UFC LED api created: obj=%p hal=%p (hal null => no UFC board attached)", obj, hal);
    return r;
}

using HalTapeFn = void(__fastcall*)(void* self, uint32_t index, const void* data, size_t count);
HalTapeFn g_origHalTape = nullptr;

void __fastcall HalTapeHook(void* self, uint32_t index, const void* data, size_t count) {
    g_halTapeCalls++;
    g_origHalTape(self, index, data, count);
}

// IAT hooks on AIO_IOB2_BI2X_UFC member functions (thiscall == fastcall on x64).
using IatTapeFn = void(__fastcall*)(void* self, uint32_t index, const void* data);
using IatButtonFn = void(__fastcall*)(void* self, uint32_t index, bool on);
IatTapeFn g_origIatTape = nullptr;
IatButtonFn g_origIatButton = nullptr;

void __fastcall IatTapeHook(void* self, uint32_t index, const void* data) {
    if (index < 10) g_iatTapeCalls[index]++;
    g_origIatTape(self, index, data);
}
void __fastcall IatButtonHook(void* self, uint32_t index, bool on) {
    g_iatButtonCalls++;
    if (index < 32) {
        uint32_t bit = 1u << index;
        if (on) g_iatButtonState |= bit;
        else g_iatButtonState &= ~bit;
    }
    g_origIatButton(self, index, on);
}

bool PatchIat(HMODULE mod, const char* dll, const char* func, void* detour, void** orig) {
    auto base = reinterpret_cast<uint8_t*>(mod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), dll) != 0) continue;
        auto names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            auto ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<char*>(ibn->Name), func) != 0) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return false;
            *orig = reinterpret_cast<void*>(slots->u1.Function);
            slots->u1.Function = reinterpret_cast<ULONGLONG>(detour);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- install
struct HookSpec {
    const char* name;
    uintptr_t rva;
    const char* prologue; // hex, must match before hooking
    void* detour;
    void** orig;
};

bool PrologueMatches(uintptr_t addr, const char* hex) {
    size_t n = std::strlen(hex) / 2;
    auto nib = [](char c) -> unsigned {
        return (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : 0;
    };
    for (size_t i = 0; i < n; ++i) {
        unsigned v = (nib(hex[i * 2]) << 4) | nib(hex[i * 2 + 1]);
        if (reinterpret_cast<const uint8_t*>(addr)[i] != static_cast<uint8_t>(v)) return false;
    }
    return true;
}

void InstallAll(HMODULE sv) {
    HookSpec specs[] = {
        {"UfcApiCreate", RVA_UFC_API_CREATE, "488bc4488948085657415441564157",
         reinterpret_cast<void*>(&UfcCreateHook), reinterpret_cast<void**>(&g_origUfcCreate)},
        {"UfcApiPull", RVA_UFC_API_PULL, "488bc456574154415641574881ecb000",
         reinterpret_cast<void*>(&UfcPullHook), reinterpret_cast<void**>(&g_origUfcPull)},
        {"KfcApiPull", RVA_KFC_API_PULL, "40565741564883ec3048c7442420feff",
         reinterpret_cast<void*>(&KfcPullHook), reinterpret_cast<void**>(&g_origKfcPull)},
        {"PopApiPull", RVA_POP_API_PULL, "40565741564883ec3048c7442420feff",
         reinterpret_cast<void*>(&PopPullHook), reinterpret_cast<void**>(&g_origPopPull)},
        {"UfcHalTape", RVA_UFC_HAL_TAPE, "405556415641574881ec58030000",
         reinterpret_cast<void*>(&HalTapeHook), reinterpret_cast<void**>(&g_origHalTape)},
    };
    for (auto& s : specs) {
        uintptr_t addr = g_sv + s.rva;
        if (!PrologueMatches(addr, s.prologue)) {
            Log("hook %-14s rva=0x%llx SKIPPED: prologue mismatch", s.name, (unsigned long long)s.rva);
            continue;
        }
        bool ok = hook::InstallHook(reinterpret_cast<void*>(addr), s.detour, s.orig);
        Log("hook %-14s rva=0x%llx %s", s.name, (unsigned long long)s.rva, ok ? "ok" : "FAILED");
    }

    const char* aio = "libaio-iob2_video.dll";
    bool t = PatchIat(sv, aio, "?SetTapeLedData@AIO_IOB2_BI2X_UFC@@QEAAXIPEBX@Z",
                      reinterpret_cast<void*>(&IatTapeHook), reinterpret_cast<void**>(&g_origIatTape));
    bool b = PatchIat(sv, aio, "?SetPlayerButtonLamp@AIO_IOB2_BI2X_UFC@@QEAAXI_N@Z",
                      reinterpret_cast<void*>(&IatButtonHook), reinterpret_cast<void**>(&g_origIatButton));
    Log("IAT SetTapeLedData %s, SetPlayerButtonLamp %s", t ? "ok" : "FAILED", b ? "ok" : "FAILED");
}

// ---------------------------------------------------------------- monitor
uint8_t* g_shm = nullptr;

uint64_t Fnv(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

void LogPull(const char* name, PullStats& s, uint64_t& prevCalls) {
    uint64_t c = s.calls.load();
    uintptr_t out = s.lastOutput.load();
    Log("  %-6s pull: +%llu calls (total %llu), calls with queued cmds %llu, queued total %llu, "
        "this=%p hal=%p output=%p output_vt=0x%llx",
        name, (unsigned long long)(c - prevCalls), (unsigned long long)c,
        (unsigned long long)s.callsWithPending.load(), (unsigned long long)s.pendingTotal.load(),
        (void*)s.lastThis.load(), (void*)s.lastHal.load(), (void*)out,
        (unsigned long long)(out ? VtableRva(reinterpret_cast<void*>(out)) : 0));
    prevCalls = c;
}

DWORD WINAPI Monitor(LPVOID) {
    static uint8_t buf[3][kUfcBufLen];
    uint64_t lastHash[3] = {0, 0, 0};
    uint64_t changes[3] = {0, 0, 0};
    uint64_t nonZeroFrames = 0;
    int newest = -1;
    uint64_t prevUfc = 0, prevKfc = 0, prevPop = 0;
    DWORD lastReport = GetTickCount();

    while (!g_stop) {
        Sleep(16);
        uintptr_t obj = g_ufcApi.load();
        if (obj) {
            for (int i = 0; i < 3; ++i) {
                if (!SafeCopy(buf[i], reinterpret_cast<void*>(obj + kUfcBufOff[i]), kUfcBufLen)) {
                    Log("UFC api object %p no longer readable; dropping it", (void*)obj);
                    g_ufcApi = 0;
                    break;
                }
                uint64_t h = Fnv(buf[i], kUfcBufLen);
                if (h != lastHash[i]) {
                    lastHash[i] = h;
                    changes[i]++;
                    newest = i;
                    bool any = false;
                    for (size_t k = 0; k < kUfcBufLen && !any; ++k) any = buf[i][k] != 0;
                    if (any) nonZeroFrames++;
                }
            }
            if (g_shm && newest >= 0) std::memcpy(g_shm, buf[newest], kUfcBufLen);
        }

        if (GetTickCount() - lastReport < 2000) continue;
        lastReport = GetTickCount();

        const uint8_t* pb = reinterpret_cast<const uint8_t*>(g_sv + RVA_BIO2_PATCH);
        Log("---- report ---- (BIO2 patch bytes now: %02x %02x)", pb[0], pb[1]);
        uint64_t iat[10];
        uint64_t iatSum = 0;
        for (int i = 0; i < 10; ++i) iatSum += (iat[i] = g_iatTapeCalls[i].load());
        Log("  UFC HAL tape writes %llu, IAT SetTapeLedData %llu, IAT SetPlayerButtonLamp %llu (state 0x%08x)",
            (unsigned long long)g_halTapeCalls.load(), (unsigned long long)iatSum,
            (unsigned long long)g_iatButtonCalls.load(), g_iatButtonState.load());
        LogPull("UFC", g_ufcPull, prevUfc);
        LogPull("KFC", g_kfcPull, prevKfc);
        LogPull("POP", g_popPull, prevPop);

        if (!obj) {
            Log("  UFC api object: none (created %llu times)", (unsigned long long)g_ufcApiCreates.load());
            continue;
        }
        bool ok1 = false, ok2 = false;
        uint64_t f70 = SafeReadU64(obj + kUfcFieldF70, &ok1);
        uint64_t b8 = SafeReadU64(obj + 8, &ok2);
        Log("  UFC api %p: buffer changes [%llu %llu %llu], non-zero frames %llu, +0xF70=0x%llx, +0x8=0x%02x",
            (void*)obj, (unsigned long long)changes[0], (unsigned long long)changes[1],
            (unsigned long long)changes[2], (unsigned long long)nonZeroFrames,
            (unsigned long long)f70, (unsigned)(b8 & 0xff));
        if (newest >= 0) {
            char line[512];
            int pos = 0;
            for (int s = 0; s < 10; ++s) {
                unsigned r = 0, g = 0, bl = 0;
                for (int k = 0; k < kStripLen[s]; ++k) {
                    const uint8_t* px = buf[newest] + (kStripStart[s] + k) * 3;
                    r += px[0]; g += px[1]; bl += px[2];
                }
                int n = kStripLen[s];
                pos += std::snprintf(line + pos, sizeof(line) - pos, "%s=%02x%02x%02x ",
                                     kStripName[s], r / n, g / n, bl / n);
            }
            Log("  newest buffer #%d avg RGB: %s", newest, line);
        }
    }
    return 0;
}

DWORD WINAPI InitWorker(LPVOID) {
    Log("NablaOnNem probe loaded, waiting for soundvoltex.dll...");
    HMODULE sv = nullptr;
    while (!g_stop && !(sv = GetModuleHandleA("soundvoltex.dll"))) Sleep(10);
    if (g_stop) return 0;
    g_sv = reinterpret_cast<uintptr_t>(sv);

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_sv);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_sv + dos->e_lfanew);
    DWORD ts = nt->FileHeader.TimeDateStamp;
    Log("soundvoltex.dll @ %p, TimeDateStamp 0x%08x", sv, ts);
    if (ts != kExpectedTimestamp) {
        Log("Unsupported build (expected 0x%08x); probe disabled.", kExpectedTimestamp);
        return 1;
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(g_sv + RVA_BIO2_PATCH);
    const char* mode = (p[0] == 0xA7 && p[1] == 0x0C) ? "ON (BIO2/BI2A forced)"
                     : (p[0] == 0x87 && p[1] == 0x05) ? "off (UFC)" : "unknown bytes";
    Log("Force BIO2 patch at rva 0x%llx: %02x %02x => %s (patches applied after this point are not seen)",
        (unsigned long long)RVA_BIO2_PATCH, p[0], p[1], mode);

    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                    static_cast<DWORD>(kUfcBufLen), L"sdvxrgb");
    if (map) g_shm = static_cast<uint8_t*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, kUfcBufLen));
    Log("sdvxrgb shared memory %s", g_shm ? "ready" : "unavailable");

    InstallAll(sv);
    return Monitor(nullptr);
}

} // namespace

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        InitializeCriticalSection(&g_logCs);
        g_thread = CreateThread(nullptr, 0, InitWorker, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop = true;
    }
    return TRUE;
}

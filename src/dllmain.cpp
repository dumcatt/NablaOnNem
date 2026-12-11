// NablaOnNem: restore BIO2/BI2A RGB lights in SDVX7 (KFC7 and later) Valkyrie mode.
//
// With the "Force BIO2 (KFC) IO in Valkyrie mode" patch, KFC7 still renders
// the Valkyrie (UFC) tape LED frames, but it has no code left that feeds the
// BI2A RGB zones, so they stay dark. This DLL takes the Valkyrie frame,
// averages each strip and hands the colours to the game's own BI2A LED
// output on the game's IO thread. Nothing here calls into spice, so it works
// with real IO (libacio) as well as with emulated IO.
//
// Hook points are found at startup by resolver.cpp (RTTI, std::function
// thunks, imports, unwind data), so no build-specific addresses are used.
// RVAs below are from KFC7 0x694cd6fa / update 0x6adae954, for reference:
//   0x5ade80 / 0x6288f0  bmio::api::SoundVoltexLedUfc factory (out shared_ptr*, IHal*)
//             object: three 428-colour RGB frame buffers at +0x060/+0x564/+0xA68
//   0x5ae480 / 0x628ef0  bmio::api::SoundVoltexLedKfc pull (this, hal, Output*),
//             called by the BI2A HAL every IO tick (~180 Hz)
//   Output vtable 0x8f2fc8 / 0x987ca8, slot 1 = SetRgb(zone, const uint8_t rgb[3]):
//             zone 0 wing upper  -> ac_io_bi2a_control_led_bright 28..30
//             zone 1 wing lower  -> 31..33
//             zone 2 woofer      -> 0, 1, 3
//             zone 3 controller  -> 4..6
//             zone 4 generator   -> 18..20
//   0x5ae7f0 / 0x629260  bmio::api::SoundVoltexPopLedKfc pull (this, hal, Output*)
//   Output vtable 0x8f3008 / 0x987c90, slot 1 = SetLamp(index, bool):
//             0 POP -> 24, 1 title left -> 25, 2 title right -> 26

#include <windows.h>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "hook.h"
#include "resolver.h"

namespace {

resolver::Targets g_t;
constexpr size_t kApiQueueCount = 0x80; // pending-command count in a bmio api object
constexpr size_t kUfcBufLen = 428 * 3;

const char* kConfigFile = "nablaonnem.ini";
const char* kLogFile = "nablaonnem.log";

// ---------------------------------------------------------------- sources
// Valkyrie strips, named like spice-sdvxio's leds.<name>_avg_<r|g|b>_pin keys.
struct Strip {
    const char* key;
    int start;
    int count;
};
constexpr Strip kStrips[] = {
    {"title_avg", 0, 74},
    {"upper_left_speaker_avg", 74, 12},
    {"upper_right_speaker_avg", 86, 12},
    {"left_wing_avg", 98, 56},
    {"right_wing_avg", 154, 56},
    {"control_panel_avg", 210, 94},
    {"lower_left_speaker_avg", 304, 12},
    {"lower_right_speaker_avg", 316, 12},
    {"woofer_avg", 328, 14},
    {"v_unit_avg", 342, 86},
};
constexpr int kStripCount = static_cast<int>(sizeof(kStrips) / sizeof(kStrips[0]));

// ---------------------------------------------------------------- outputs
// spice-sdvxio's PWM pins, one number per RGB output instead of per channel:
//   pins 0-2 -> 0, 3-5 -> 1, 6-8 -> 2, 9-11 -> 3, 12-14 -> 4, 15-17 -> 5, 18-19 -> 6
struct Output {
    const char* name;
    int zone; // BI2A zone the output lands on
};
constexpr Output kOutputs[] = {
    {"wing_left_up", 0},
    {"wing_right_up", 0},
    {"wing_left_low", 1},
    {"wing_right_low", 1},
    {"woofer", 2},
    {"controller", 3},
    {"generator", 4},
};
constexpr int kOutputCount = static_cast<int>(sizeof(kOutputs) / sizeof(kOutputs[0]));
constexpr int kZoneCount = 5;
constexpr const char* kZoneName[kZoneCount] = {"wing upper", "wing lower", "woofer", "controller", "generator"};

// Same assignments as the example in spice-sdvxio.md, consolidated.
constexpr int kDefaultMap[kStripCount] = {
    -1, // title_avg
    -1, // upper_left_speaker_avg
    -1, // upper_right_speaker_avg
    0,  // left_wing_avg      (pins 0 1 2)
    -1, // right_wing_avg
    5,  // control_panel_avg  (pins 15 16 17)
    -1, // lower_left_speaker_avg
    -1, // lower_right_speaker_avg
    4,  // woofer_avg         (pins 12 13 14)
    2,  // v_unit_avg         (pins 6 7 8)
};

// A source is a run of LEDs from one strip (the whole strip for "_avg" keys)
// that is averaged and sent to every zone in zoneMask.
struct Source {
    int strip;
    int first; // index inside the strip
    int count;
    uint32_t zoneMask;
};
std::vector<Source> g_sources;
uint32_t g_activeZones = 0;
int g_brightness = 100;   // percent
int g_refreshMs = 1000;   // resend unchanged colours this often

// Lamps on the PopLed output that are forced on (index = SetLamp index).
constexpr int kLampCount = 3;
constexpr const char* kLampKey[kLampCount] = {"pop_always_on", "title_left_always_on", "title_right_always_on"};
bool g_lampOn[kLampCount] = {true, true, true};

// ---------------------------------------------------------------- state
uintptr_t g_sv = 0;
CRITICAL_SECTION g_logCs;
std::atomic<uintptr_t> g_ufcApi{0};
int g_bufIndex = 0;
uint8_t g_prevBuf[3][kUfcBufLen];
uint8_t g_lastSent[kZoneCount][3];
bool g_sentOnce[kZoneCount] = {};
DWORD g_lastRefresh = 0;
bool g_loggedFirstSend = false;

void Log(const char* fmt, ...) {
    EnterCriticalSection(&g_logCs);
    FILE* f = nullptr;
    fopen_s(&f, kLogFile, "a");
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

bool SafeCopy(void* dst, const void* src, size_t len) {
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------- config
std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

int ParseOutput(const std::string& tok) {
    bool numeric = !tok.empty();
    for (size_t i = 0; i < tok.size(); ++i)
        if (!(std::isdigit(static_cast<unsigned char>(tok[i])) || (i == 0 && tok[i] == '-'))) numeric = false;
    if (numeric) {
        int v = std::atoi(tok.c_str());
        return (v >= 0 && v < kOutputCount) ? v : -1;
    }
    for (int i = 0; i < kOutputCount; ++i)
        if (_stricmp(tok.c_str(), kOutputs[i].name) == 0) return i;
    return -2; // unknown
}

void WriteDefaultConfig() {
    FILE* f = nullptr;
    fopen_s(&f, kConfigFile, "w");
    if (!f) return;
    std::fputs(
        "# NablaOnNem LED mapping (spice-sdvxio layout, one entry per RGB output)\n"
        "#\n"
        "# leds.<valkyrie strip>_avg=<outputs>      average of the whole strip\n"
        "# leds.<valkyrie strip>[i]=<outputs>       single LED i (0 = first, last = last)\n"
        "# leds.<valkyrie strip>[i-j]=<outputs>     average of LEDs i..j (e.g. [0-9], [40-last])\n"
        "# Strip lengths: title 74, upper/lower_left/right_speaker 12, left/right_wing 56,\n"
        "#   control_panel 94, woofer 14, v_unit 86\n"
        "# Outputs, by number or name (several separated by spaces, -1 = off):\n"
        "#   0 wing_left_up    (spice-sdvxio pins 0 1 2)\n"
        "#   1 wing_right_up   (pins 3 4 5)\n"
        "#   2 wing_left_low   (pins 6 7 8)\n"
        "#   3 wing_right_low  (pins 9 10 11)\n"
        "#   4 woofer          (pins 12 13 14)\n"
        "#   5 controller      (pins 15 16 17)\n"
        "#   6 generator       (pins 18 19)\n"
        "# On BIO2 the left and right wings are one zone: wing_left_up and\n"
        "# wing_right_up drive the same upper wing light, likewise for low.\n"
        "# If several strips feed one light, the brightest value per channel wins.\n"
        "\n",
        f);
    for (int s = 0; s < kStripCount; ++s)
        std::fprintf(f, "leds.%s=%d\n", kStrips[s].key, kDefaultMap[s]);
    std::fputs(
        "\n"
        "# Overall brightness in percent (0-100)\n"
        "brightness=100\n"
        "# Resend unchanged colours every N ms (0 = only on change)\n"
        "refresh_ms=1000\n"
        "\n"
        "# Keep these lamps switched on (1) or leave them to the game (0)\n"
        "pop_always_on=1\n"
        "title_left_always_on=1\n"
        "title_right_always_on=1\n",
        f);
    std::fclose(f);
}

void ApplyMapping(int strip, int first, int count, int output) {
    if (output < 0) return;
    uint32_t bit = 1u << kOutputs[output].zone;
    g_activeZones |= bit;
    for (auto& src : g_sources)
        if (src.strip == strip && src.first == first && src.count == count) {
            src.zoneMask |= bit;
            return;
        }
    g_sources.push_back({strip, first, count, bit});
}

// Parses an LED index inside a strip: a number, "last", or a negative number
// counting from the end (-1 = last). Returns -1 when invalid.
int ParseLedIndex(const std::string& s, int stripLen) {
    std::string t = Trim(s);
    if (t.empty()) return -1;
    if (_stricmp(t.c_str(), "last") == 0) return stripLen - 1;
    char* end = nullptr;
    long v = std::strtol(t.c_str(), &end, 10);
    if (*end != '\0') return -1;
    if (v < 0) v += stripLen;
    return (v >= 0 && v < stripLen) ? static_cast<int>(v) : -1;
}

// Parses "<strip>_avg" or "<strip>[i]" / "<strip>[i-j]".
bool ParseSourceKey(const std::string& name, int* strip, int* first, int* count) {
    size_t br = name.find('[');
    std::string base = br == std::string::npos ? name : name.substr(0, br);
    if (br == std::string::npos) {
        for (int s = 0; s < kStripCount; ++s)
            if (base == kStrips[s].key) {
                *strip = s;
                *first = 0;
                *count = kStrips[s].count;
                return true;
            }
        return false;
    }
    if (name.back() != ']') return false;
    *strip = -1;
    for (int s = 0; s < kStripCount; ++s) {
        std::string key = kStrips[s].key; // "<strip>_avg"
        if (base == key.substr(0, key.size() - 4)) *strip = s;
    }
    if (*strip < 0) return false;
    int len = kStrips[*strip].count;
    std::string range = name.substr(br + 1, name.size() - br - 2);
    // a '-' after the first character separates a range ("0-9", "40-last", "-3--1")
    size_t dash = range.find('-', 1);
    int a, b;
    if (dash == std::string::npos) {
        a = b = ParseLedIndex(range, len);
    } else {
        a = ParseLedIndex(range.substr(0, dash), len);
        b = ParseLedIndex(range.substr(dash + 1), len);
    }
    if (a < 0 || b < 0) return false;
    if (a > b) std::swap(a, b);
    *first = a;
    *count = b - a + 1;
    return true;
}

void LoadConfig() {
    FILE* f = nullptr;
    fopen_s(&f, kConfigFile, "r");
    if (!f) {
        WriteDefaultConfig();
        Log("%s not found; wrote defaults", kConfigFile);
        for (int s = 0; s < kStripCount; ++s) ApplyMapping(s, 0, kStrips[s].count, kDefaultMap[s]);
        return;
    }
    char lineBuf[512];
    int lineNo = 0;
    while (std::fgets(lineBuf, sizeof(lineBuf), f)) {
        ++lineNo;
        std::string line = Trim(lineBuf);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));

        if (key == "brightness") {
            g_brightness = std::atoi(val.c_str());
            if (g_brightness < 0) g_brightness = 0;
            if (g_brightness > 100) g_brightness = 100;
            continue;
        }
        if (key == "refresh_ms") {
            g_refreshMs = std::atoi(val.c_str());
            if (g_refreshMs < 0) g_refreshMs = 0;
            continue;
        }
        bool lampKey = false;
        for (int i = 0; i < kLampCount; ++i)
            if (key == kLampKey[i]) {
                g_lampOn[i] = std::atoi(val.c_str()) != 0;
                lampKey = true;
            }
        if (lampKey) continue;
        if (key.rfind("leds.", 0) != 0) {
            Log("config line %d: unknown key '%s'", lineNo, key.c_str());
            continue;
        }
        std::string name = key.substr(5);
        int strip = -1, first = 0, count = 0;
        if (!ParseSourceKey(name, &strip, &first, &count)) {
            Log("config line %d: unknown strip or bad LED index '%s'", lineNo, name.c_str());
            continue;
        }
        size_t pos = 0;
        while (pos < val.size()) {
            size_t end = val.find_first_of(" \t,", pos);
            if (end == std::string::npos) end = val.size();
            std::string tok = val.substr(pos, end - pos);
            pos = end + 1;
            if (tok.empty()) continue;
            int out = ParseOutput(tok);
            if (out == -2) Log("config line %d: unknown output '%s'", lineNo, tok.c_str());
            else ApplyMapping(strip, first, count, out);
        }
    }
    std::fclose(f);
}

void LogConfig() {
    for (int z = 0; z < kZoneCount; ++z) {
        std::string from;
        for (const auto& src : g_sources) {
            if (!(src.zoneMask & (1u << z))) continue;
            if (!from.empty()) from += ", ";
            std::string key = kStrips[src.strip].key;
            if (src.first == 0 && src.count == kStrips[src.strip].count) {
                from += key;
            } else {
                from += key.substr(0, key.size() - 4) + "[" + std::to_string(src.first);
                if (src.count > 1) from += "-" + std::to_string(src.first + src.count - 1);
                from += "]";
            }
        }
        Log("  %-10s <- %s", kZoneName[z], from.empty() ? "(off)" : from.c_str());
    }
    Log("  brightness %d%%, refresh %d ms", g_brightness, g_refreshMs);
    Log("  always on: pop %s, title left %s, title right %s", g_lampOn[0] ? "yes" : "no",
        g_lampOn[1] ? "yes" : "no", g_lampOn[2] ? "yes" : "no");
}

// ---------------------------------------------------------------- bridge
using SetRgbFn = void(__fastcall*)(void* self, int zone, const uint8_t* rgb);
using PullFn = void(__fastcall*)(void* self, void* hal, void* output);
using UfcCreateFn = void**(__fastcall*)(void** outShared, void* hal);
PullFn g_origKfcPull = nullptr;
UfcCreateFn g_origUfcCreate = nullptr;

void** __fastcall UfcCreateHook(void** outShared, void* hal) {
    void** r = g_origUfcCreate(outShared, hal);
    void* obj = outShared ? outShared[0] : nullptr;
    g_ufcApi = reinterpret_cast<uintptr_t>(obj);
    std::memset(g_prevBuf, 0, sizeof(g_prevBuf));
    g_bufIndex = 0;
    Log("Valkyrie LED frame source: %p (UFC board %s)", obj, hal ? "attached" : "absent");
    return r;
}

// Picks the frame buffer the game wrote most recently; returns false when the
// source object is gone.
bool ReadFrame(uint8_t* frame) {
    uintptr_t obj = g_ufcApi.load();
    if (!obj) return false;
    static uint8_t cur[3][kUfcBufLen];
    for (int i = 0; i < 3; ++i) {
        if (!SafeCopy(cur[i], reinterpret_cast<void*>(obj + g_t.ufcBufOff[i]), kUfcBufLen)) {
            g_ufcApi = 0;
            Log("Valkyrie LED frame source %p is gone", (void*)obj);
            return false;
        }
        if (std::memcmp(cur[i], g_prevBuf[i], kUfcBufLen) != 0) {
            std::memcpy(g_prevBuf[i], cur[i], kUfcBufLen);
            g_bufIndex = i;
        }
    }
    std::memcpy(frame, cur[g_bufIndex], kUfcBufLen);
    return true;
}

void ComputeZones(const uint8_t* frame, uint8_t zones[kZoneCount][3]) {
    std::memset(zones, 0, kZoneCount * 3);
    for (const auto& src : g_sources) {
        unsigned sum[3] = {0, 0, 0};
        int base = kStrips[src.strip].start + src.first;
        for (int k = 0; k < src.count; ++k) {
            const uint8_t* px = frame + (base + k) * 3;
            sum[0] += px[0];
            sum[1] += px[1];
            sum[2] += px[2];
        }
        uint8_t avg[3];
        for (int c = 0; c < 3; ++c)
            avg[c] = static_cast<uint8_t>(sum[c] / src.count * g_brightness / 100);
        for (int z = 0; z < kZoneCount; ++z) {
            if (!(src.zoneMask & (1u << z))) continue;
            for (int c = 0; c < 3; ++c)
                if (avg[c] > zones[z][c]) zones[z][c] = avg[c];
        }
    }
}

void __fastcall KfcPullHook(void* self, void* hal, void* output) {
    g_origKfcPull(self, hal, output);
    if (!output) return;

    uintptr_t vt = *reinterpret_cast<uintptr_t*>(output);
    if (vt != g_t.kfcOutputVt) return;
    auto setRgb = reinterpret_cast<SetRgbFn*>(vt)[1];

    static uint8_t frame[kUfcBufLen];
    if (!ReadFrame(frame)) return;
    uint8_t zones[kZoneCount][3];
    ComputeZones(frame, zones);

    DWORD now = GetTickCount();
    bool refresh = g_refreshMs > 0 && now - g_lastRefresh >= static_cast<DWORD>(g_refreshMs);
    if (refresh) g_lastRefresh = now;

    for (int z = 0; z < kZoneCount; ++z) {
        if (!(g_activeZones & (1u << z))) continue;
        if (!refresh && g_sentOnce[z] && std::memcmp(g_lastSent[z], zones[z], 3) == 0) continue;
        setRgb(output, z, zones[z]);
        std::memcpy(g_lastSent[z], zones[z], 3);
        g_sentOnce[z] = true;
    }
    if (!g_loggedFirstSend) {
        g_loggedFirstSend = true;
        Log("Bridge running: first colours sent to the BI2A output %p", output);
    }
}

using SetLampFn = void(__fastcall*)(void* self, int index, bool on);
PullFn g_origPopPull = nullptr;
DWORD g_lastLampRefresh = 0;
bool g_lampSentOnce = false;

// Runs on the game's IO thread right after the game applied its own lamp
// commands, so anything the game switched off is switched back on in the
// same tick.
void __fastcall PopPullHook(void* self, void* hal, void* output) {
    uint64_t pending = 0;
    SafeCopy(&pending, reinterpret_cast<uint8_t*>(self) + kApiQueueCount, sizeof(pending));
    g_origPopPull(self, hal, output);
    if (!output) return;
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(output);
    if (vt != g_t.popOutputVt) return;

    DWORD now = GetTickCount();
    bool refresh = !g_lampSentOnce || pending != 0 ||
                   (g_refreshMs > 0 && now - g_lastLampRefresh >= static_cast<DWORD>(g_refreshMs));
    if (!refresh) return;
    g_lastLampRefresh = now;

    auto setLamp = reinterpret_cast<SetLampFn*>(vt)[1];
    for (int i = 0; i < kLampCount; ++i)
        if (g_lampOn[i]) setLamp(output, i, true);
    if (!g_lampSentOnce) {
        g_lampSentOnce = true;
        Log("Lamps forced on via the BI2A lamp output %p", output);
    }
}

// The detour copies the first >= 5 bytes into a trampoline. That is only
// safe when none of them is a short or conditional branch, which hook.cpp
// cannot relocate; a future build that starts a function that way is refused
// instead of crashing.
bool PrologueHookable(uintptr_t addr) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
    size_t n = 0;
    while (n < 5) {
        int len = hook::DecodeInstructionLength(p + n);
        if (len <= 0) return false;
        size_t i = n;
        while (i < n + len && ((p[i] >= 0x40 && p[i] <= 0x4f) || p[i] == 0x66 || p[i] == 0x67 || p[i] == 0xf2 ||
                               p[i] == 0xf3))
            ++i;
        uint8_t op = p[i];
        if ((op >= 0x70 && op <= 0x7f) || op == 0xeb || op == 0xe3) return false;
        if (op == 0x0f && p[i + 1] >= 0x80 && p[i + 1] <= 0x8f) return false;
        n += static_cast<size_t>(len);
    }
    return true;
}

bool Install(uintptr_t addr, void* detour, void** orig, const char* name) {
    if (!PrologueHookable(addr)) {
        Log("%s: function at rva 0x%llx starts with code that can't be hooked", name,
            (unsigned long long)(addr - g_sv));
        return false;
    }
    if (!hook::InstallHook(reinterpret_cast<void*>(addr), detour, orig)) {
        Log("%s: hook failed", name);
        return false;
    }
    return true;
}

DWORD WINAPI InitWorker(LPVOID) {
    HMODULE sv = nullptr;
    while (!(sv = GetModuleHandleA("soundvoltex.dll"))) Sleep(10);
    g_sv = reinterpret_cast<uintptr_t>(sv);

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_sv);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_sv + dos->e_lfanew);
    Log("soundvoltex.dll @ %p, TimeDateStamp 0x%08x, SizeOfImage 0x%x", sv, nt->FileHeader.TimeDateStamp,
        nt->OptionalHeader.SizeOfImage);

    LoadConfig();
    Log("NablaOnNem loaded, mapping:");
    LogConfig();

    DWORD t0 = GetTickCount();
    if (!resolver::Resolve(g_sv, g_t, &Log)) {
        Log("Could not find the LED code in this soundvoltex.dll; lights stay off");
        return 1;
    }
    Log("Resolved in %lu ms", GetTickCount() - t0);

    // Install the source hook first so the frame object is captured before the
    // bridge can run.
    bool ok = Install(g_t.ufcApiCreate, reinterpret_cast<void*>(&UfcCreateHook),
                      reinterpret_cast<void**>(&g_origUfcCreate), "frame source hook") &&
              Install(g_t.kfcPull, reinterpret_cast<void*>(&KfcPullHook), reinterpret_cast<void**>(&g_origKfcPull),
                      "BI2A output hook");
    if (ok && (g_lampOn[0] || g_lampOn[1] || g_lampOn[2]))
        Install(g_t.popPull, reinterpret_cast<void*>(&PopPullHook), reinterpret_cast<void**>(&g_origPopPull),
                "BI2A lamp hook");
    Log(ok ? "Hooks installed" : "Hooks not installed; lights stay off");
    return ok ? 0 : 1;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        InitializeCriticalSection(&g_logCs);
        CreateThread(nullptr, 0, InitWorker, nullptr, 0, nullptr);
    }
    return TRUE;
}

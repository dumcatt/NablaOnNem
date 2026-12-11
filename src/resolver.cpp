#include "resolver.h"
#include <windows.h>
#include <cstring>
#include <vector>

namespace resolver {
namespace {

struct Image {
    uintptr_t base = 0;
    const uint8_t* p = nullptr;
    size_t size = 0;
    IMAGE_NT_HEADERS64* nt = nullptr;

    bool In(uintptr_t rva, size_t len) const { return rva + len <= size; }
    uint32_t U32(uintptr_t rva) const { uint32_t v; std::memcpy(&v, p + rva, 4); return v; }
    int32_t I32(uintptr_t rva) const { int32_t v; std::memcpy(&v, p + rva, 4); return v; }
    uint64_t U64(uintptr_t rva) const { uint64_t v; std::memcpy(&v, p + rva, 8); return v; }
    // Absolute pointer stored in the image -> RVA (0 if outside the image).
    uintptr_t PtrRva(uintptr_t rva) const {
        uint64_t v = U64(rva);
        return (v >= base && v < base + size) ? static_cast<uintptr_t>(v - base) : 0;
    }
};

// Every offset where needle occurs, from start.
std::vector<uintptr_t> FindAll(const Image& img, const void* needle, size_t len, uintptr_t from = 0,
                               uintptr_t to = 0) {
    std::vector<uintptr_t> hits;
    if (!to || to > img.size) to = img.size;
    const uint8_t* n = static_cast<const uint8_t*>(needle);
    const uint8_t* cur = img.p + from;
    const uint8_t* end = img.p + to;
    while (cur + len <= end) {
        const void* h = std::memchr(cur, n[0], static_cast<size_t>(end - cur - len + 1));
        if (!h) break;
        const uint8_t* hp = static_cast<const uint8_t*>(h);
        if (std::memcmp(hp, n, len) == 0) hits.push_back(static_cast<uintptr_t>(hp - img.p));
        cur = hp + 1;
    }
    return hits;
}

const IMAGE_SECTION_HEADER* Section(const Image& img, const char* name) {
    auto sec = IMAGE_FIRST_SECTION(img.nt);
    for (unsigned i = 0; i < img.nt->FileHeader.NumberOfSections; ++i)
        if (std::strncmp(reinterpret_cast<const char*>(sec[i].Name), name, 8) == 0) return &sec[i];
    return nullptr;
}

// Vtables (RVA of slot 0) of the class whose RTTI type name is exactly `name`.
std::vector<uintptr_t> VtablesOf(const Image& img, const char* name) {
    std::vector<uintptr_t> out;
    size_t nlen = std::strlen(name) + 1; // match the terminator too
    for (uintptr_t nameRva : FindAll(img, name, nlen)) {
        uint32_t td = static_cast<uint32_t>(nameRva - 0x10);
        for (uintptr_t ref : FindAll(img, &td, 4)) {
            if (ref < 12) continue;
            uintptr_t col = ref - 12;
            // _RTTICompleteObjectLocator: signature 1, pSelf == own RVA
            if (!img.In(col, 24) || img.U32(col) != 1 || img.U32(col + 20) != col) continue;
            uint64_t colVa = img.base + col;
            for (uintptr_t slot : FindAll(img, &colVa, 8)) out.push_back(slot + 8);
        }
    }
    return out;
}

// Vtables of std::function implementations whose RTTI name ends with suffix
// (the lambda's own name changes every build, its signature does not).
std::vector<uintptr_t> FuncImplVtables(const Image& img, const char* suffix) {
    std::vector<uintptr_t> out;
    const char* prefix = ".?AV?$_Func_impl_no_alloc@V<lambda_";
    size_t slen = std::strlen(suffix) + 1;
    for (uintptr_t hit : FindAll(img, suffix, slen)) {
        // walk back to the start of the type name
        uintptr_t start = hit;
        while (start > 0 && hit - start < 256 && img.p[start - 1] != 0) --start;
        if (std::strncmp(reinterpret_cast<const char*>(img.p + start), prefix, std::strlen(prefix)) != 0) continue;
        auto v = VtablesOf(img, reinterpret_cast<const char*>(img.p + start));
        out.insert(out.end(), v.begin(), v.end());
    }
    return out;
}

// _Do_call of the HAL-side lambdas: mov r8,[r8]; mov rdx,[rdx]; mov rcx,[rcx+8]; jmp pull
uintptr_t PullFromThunk(const Image& img, uintptr_t fn) {
    static const uint8_t pat[] = {0x4d, 0x8b, 0x00, 0x48, 0x8b, 0x12, 0x48, 0x8b, 0x49, 0x08, 0xe9};
    if (!img.In(fn, sizeof(pat) + 4) || std::memcmp(img.p + fn, pat, sizeof(pat)) != 0) return 0;
    return fn + sizeof(pat) + 4 + img.I32(fn + sizeof(pat));
}

// RVA of the IAT slot for module!func.
uintptr_t IatSlot(const Image& img, const char* module, const char* func) {
    auto& dir = img.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    auto imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(img.p + dir.VirtualAddress);
    for (; imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(img.p + imp->Name), module) != 0) continue;
        auto names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(img.p + imp->OriginalFirstThunk);
        for (size_t i = 0; names[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)) continue;
            auto ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(img.p + names[i].u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), func) == 0)
                return imp->FirstThunk + i * 8;
        }
    }
    return 0;
}

// Does the function at fn call/jump through the IAT slot within its first bytes?
bool UsesIat(const Image& img, uintptr_t fn, uintptr_t slot) {
    for (uintptr_t o = 0; o < 0x140 && img.In(fn + o, 6); ++o) {
        const uint8_t* c = img.p + fn + o;
        if (c[0] == 0xFF && (c[1] == 0x15 || c[1] == 0x25) && fn + o + 6 + img.I32(fn + o + 2) == slot)
            return true;
    }
    return false;
}

// Start of the function containing rva, from the unwind table.
uintptr_t FunctionStart(const Image& img, uintptr_t rva) {
    DWORD64 imageBase = 0;
    auto fe = RtlLookupFunctionEntry(img.base + rva, &imageBase, nullptr);
    while (fe) {
        auto unwind = reinterpret_cast<const uint8_t*>(img.base + fe->UnwindData);
        if (!(unwind[0] >> 3 & UNW_FLAG_CHAININFO)) return fe->BeginAddress;
        // chained entry: the primary RUNTIME_FUNCTION follows the unwind codes
        uint8_t codes = unwind[2];
        auto chained = reinterpret_cast<const RUNTIME_FUNCTION*>(unwind + 4 + ((codes + 1) & ~1) * 2);
        fe = const_cast<PRUNTIME_FUNCTION>(chained);
    }
    return 0;
}

template <typename T>
bool TakeUnique(const std::vector<T>& v, T& out) {
    if (v.empty()) return false;
    for (const auto& x : v)
        if (x != v[0]) return false;
    out = v[0];
    return true;
}

bool ResolveImpl(const Image& img, Targets& t, LogFn log) {
    bool ok = true;

    // ---- BI2A Output vtables: the one whose SetRgb/SetLamp calls libacio
    uintptr_t ledSlot = IatSlot(img, "libacio.dll", "ac_io_bi2a_control_led_bright");
    if (!ledSlot) {
        log("resolver: libacio!ac_io_bi2a_control_led_bright is not imported");
        return false;
    }
    struct { const char* cls; uintptr_t* out; const char* what; } outputs[] = {
        {".?AVSoundVoltexLedKfcImpl@AcioBi2a@acio@native@bmio@@", &t.kfcOutputVt, "BI2A RGB output vtable"},
        {".?AVSoundVoltexPopLedKfcImpl@AcioBi2a@acio@native@bmio@@", &t.popOutputVt, "BI2A lamp output vtable"},
    };
    for (auto& o : outputs) {
        std::vector<uintptr_t> found;
        for (uintptr_t vt : VtablesOf(img, o.cls)) {
            uintptr_t fn = img.PtrRva(vt + 8);
            if (fn && UsesIat(img, fn, ledSlot)) found.push_back(vt);
        }
        uintptr_t rva = 0;
        if (TakeUnique(found, rva)) {
            *o.out = img.base + rva;
            log("resolver: %-24s rva 0x%llx", o.what, (unsigned long long)rva);
        } else {
            log("resolver: %s not found (%zu candidates)", o.what, found.size());
            ok = false;
        }
    }

    // ---- api pull functions, via the HAL-side std::function thunks
    struct { const char* suffix; uintptr_t* out; const char* what; } pulls[] = {
        {"@@XPEAVISoundVoltexLedKfc@hal@bmio@@PEAUOutput@234@@std@@", &t.kfcPull, "BI2A RGB pull"},
        {"@@XPEAVISoundVoltexPopLedKfc@hal@bmio@@PEAUOutput@234@@std@@", &t.popPull, "BI2A lamp pull"},
    };
    for (auto& pl : pulls) {
        std::vector<uintptr_t> found;
        for (uintptr_t vt : FuncImplVtables(img, pl.suffix)) {
            uintptr_t doCall = img.PtrRva(vt + 16); // _Func_impl: _Copy, _Move, _Do_call
            uintptr_t target = doCall ? PullFromThunk(img, doCall) : 0;
            if (target) found.push_back(target);
        }
        uintptr_t rva = 0;
        if (TakeUnique(found, rva)) {
            *pl.out = img.base + rva;
            log("resolver: %-24s rva 0x%llx", pl.what, (unsigned long long)rva);
        } else {
            log("resolver: %s not found (%zu candidates)", pl.what, found.size());
            ok = false;
        }
    }

    // ---- Valkyrie LED api factory: the function that installs the
    //      SoundVoltexLedUfc vtable (lea reg,[rip+vtable])
    std::vector<uintptr_t> ufcVts = VtablesOf(img, ".?AVSoundVoltexLedUfc@api@bmio@@");
    std::vector<uintptr_t> ctors;
    if (const IMAGE_SECTION_HEADER* text = Section(img, ".text")) {
        uintptr_t a = text->VirtualAddress, end = a + text->Misc.VirtualSize;
        for (uintptr_t p = a; p + 7 <= end; ++p) {
            const uint8_t* c = img.p + p;
            if ((c[0] != 0x48 && c[0] != 0x4c) || c[1] != 0x8d || (c[2] & 0xc7) != 0x05) continue;
            uintptr_t target = p + 7 + img.I32(p + 3);
            for (uintptr_t vt : ufcVts)
                if (target == vt) {
                    uintptr_t fs = FunctionStart(img, p);
                    if (fs) ctors.push_back(fs);
                }
        }
    }
    uintptr_t ctor = 0;
    if (!TakeUnique(ctors, ctor)) {
        log("resolver: Valkyrie LED factory not found (%zu candidates)", ctors.size());
        return false;
    }
    t.ufcApiCreate = img.base + ctor;
    log("resolver: %-24s rva 0x%llx", "Valkyrie LED factory", (unsigned long long)ctor);

    // ---- frame buffers: each is cleared with memset(lea rbx,[rbp+off], 0, 0x504)
    int found = 0;
    for (uintptr_t o = 0; o < 0x300 && found < 3; ++o) {
        const uint8_t* c = img.p + ctor + o;
        if (!(c[0] == 0x41 && c[1] == 0xb8 && img.U32(ctor + o + 2) == 428 * 3)) continue; // mov r8d, 0x504
        size_t off = 0;
        for (int back = 4; back <= 16 && !off; ++back) {
            const uint8_t* l = c - back;
            if (l[0] == 0x48 && l[1] == 0x8d && l[2] == 0x5d) off = l[3];                      // lea rbx,[rbp+disp8]
            else if (l[0] == 0x48 && l[1] == 0x8d && l[2] == 0x9d) off = img.U32(ctor + o - back + 3); // disp32
        }
        if (off) t.ufcBufOff[found++] = off;
    }
    if (found != 3) {
        log("resolver: Valkyrie frame buffers not found (%d of 3)", found);
        return false;
    }
    log("resolver: %-24s +0x%zx +0x%zx +0x%zx", "Valkyrie frame buffers", t.ufcBufOff[0], t.ufcBufOff[1],
        t.ufcBufOff[2]);
    return ok;
}

bool ResolveGuarded(const Image& img, Targets& t, LogFn log, bool* crashed) {
    __try {
        return ResolveImpl(img, t, log);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *crashed = true;
        return false;
    }
}

} // namespace

bool Resolve(uintptr_t moduleBase, Targets& out, LogFn log) {
    Image img;
    img.base = moduleBase;
    img.p = reinterpret_cast<const uint8_t*>(moduleBase);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(moduleBase);
    img.nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(moduleBase + dos->e_lfanew);
    img.size = img.nt->OptionalHeader.SizeOfImage;
    bool crashed = false;
    bool ok = ResolveGuarded(img, out, log, &crashed);
    if (crashed) log("resolver: fault while scanning the module");
    return ok;
}

} // namespace resolver

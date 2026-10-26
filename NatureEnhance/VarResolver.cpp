#include "VarResolver.h"

#include "RunnerHook.h"
#include "xxhash.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <windows.h>

// Optimized front-end for the runner's shared variable-name resolver
// (sub_5263D8, RVA_VarNameResolve). Fifteen variable_* builtins funnel through
// it, and both of its lookup tiers are linear string scans, so the cost grows
// with every name the game knows. This file wraps the resolver with a
// byte-exact cache:
//
//   cache hit  -> id straight from the map (hash + memcmp, no scan)
//   cache miss -> the untouched original resolves (and interns) the name,
//                 the answer is cached, behavior identical to unhooked
//
// ABI of the hooked function, verified in IDA at the call pattern shared by
// all fifteen callers: the name arrives in EAX as a GM AnsiString char pointer
// ([ptr - 4] holds the byte length, no NUL guaranteed), the id returns in EAX,
// plain ret. Nothing else is live at the entry: the Delphi register convention
// makes ECX/EDX scratch for callers, and the C++ side preserves EBX/ESI/EDI
// itself. Ids are always >= 0 (0..9999 compile-time table, >= 100000 runtime
// intern list), which is why the detour stub needs no sentinel protocol - it
// simply delegates everything to the C++ resolver below.
//
// GM8 executes all GML on one thread (the debug bridge's eval runs on it
// too), so the cache needs no lock.

// Symbols referenced from inline assembly live at file scope with C linkage:
// C++ name decoration would make them unaddressable from __asm.
extern "C" void* g_varresThunkAsm = nullptr;

// Bridges the C++ side back into the original resolver. The original's ABI
// carries its argument in EAX, which no C++ calling convention expresses, so
// this naked thunk reloads it from the stack and tail-jumps through the
// thunk; the original's own ret returns straight to the C++ caller.
extern "C" __declspec(naked) int __cdecl varres_call_original(const char* name) {
    __asm {
        mov eax, [esp + 4]              ; name
        jmp dword ptr [g_varresThunkAsm]
    }
}

namespace varres {
namespace {

// push ebp / mov ebp,esp / push ecx / push ebx - the site's instruction
// boundary sits at 5 bytes, which is why this hook carries its own detour
// instead of gm80hook::InlineHook (whose fixed 9-byte prologue replay would
// cut into the following mov).
constexpr std::size_t kPrologueLen = 5;

constexpr std::uint64_t kHashSeed = 0x9E3779B97F4A7C15ULL;

std::uint8_t* g_target = nullptr;
unsigned char g_orig[kPrologueLen] = {};
std::uint8_t* g_thunk = nullptr;  // relocated prologue + jmp back to target+kPrologueLen

struct Entry {
    std::string name;
    int id;
};

std::unordered_map<xxh::hash64_t, Entry> g_cache;

// Install report for diagnosing a silent disable on a foreign runner build.
// Debug builds only - Release runs silently and just leaves the feature off.
#ifdef _DEBUG
void Log(const char* msg) {
    char dllPath[MAX_PATH] = "?";
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&Log), &self) && self)
        GetModuleFileNameA(self, dllPath, MAX_PATH);

    char path[MAX_PATH];
    std::snprintf(path, MAX_PATH, "%s", dllPath);
    char* slash = std::strrchr(path, '\\');
    if (!slash)
        return;
    std::strcpy(slash + 1, "varres.log");
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(h, msg, static_cast<DWORD>(std::strlen(msg)), &written, nullptr);
    WriteFile(h, "\r\n", 2, &written, nullptr);
    CloseHandle(h);
}
#else
inline void Log(const char*) {}
#endif

} // namespace

// 64-bit xxhash alone would be a safe cache key, but a collision must not be
// able to change behavior, so hits verify the bytes and fall back to the
// original on mismatch. The map only allocates on first sight of a name; the
// hot path is hash + one bucket probe + memcmp.
extern "C" int __cdecl varres_resolve(const char* name) {
    const std::uint32_t len = *reinterpret_cast<const std::uint32_t*>(name - 4);

    const xxh::hash64_t hash = xxh::xxhash<64>(name, len, kHashSeed);
    const auto it = g_cache.find(hash);
    if (it != g_cache.end()) {
        const Entry& entry = it->second;
        if (entry.name.size() == len && std::memcmp(entry.name.data(), name, len) == 0)
            return entry.id;
    }

    const int id = varres_call_original(name);
    g_cache.emplace(hash, Entry{std::string(name, len), id});
    return id;
}

// Detour entry written over the target's first 5 bytes. Balanced stack in,
// id in EAX out; everything else is delegated to varres_resolve.
extern "C" __declspec(naked) void varres_detour() {
    __asm {
        push eax
        call varres_resolve
        add esp, 4
        ret
    }
}

bool Install() {
    if (g_thunk)
        return true;

    std::uint8_t* target = gm80hook::base() + gm80hook::RVA_VarNameResolve;

    if (std::memcmp(target, gm80hook::SIG_VarNameResolve, sizeof(gm80hook::SIG_VarNameResolve)) != 0) {
        char text[256];
        std::snprintf(text, sizeof text, "varres: signature mismatch at rva 0x%X, feature disabled.",
                      gm80hook::RVA_VarNameResolve);
        Log(text);
        return false;
    }

    // Thunk: relocated prologue, then jump back past the detour.
    std::uint8_t* thunk = reinterpret_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!thunk)
        return false;
    std::memcpy(g_orig, target, kPrologueLen);
    std::memcpy(thunk, g_orig, kPrologueLen);
    const std::intptr_t backRel =
        reinterpret_cast<std::intptr_t>(target + kPrologueLen) -
        reinterpret_cast<std::intptr_t>(thunk + kPrologueLen + 5);
    thunk[kPrologueLen] = 0xE9;
    std::memcpy(thunk + kPrologueLen + 1, &backRel, 4);

    const std::intptr_t detourRel =
        reinterpret_cast<std::intptr_t>(&varres_detour) -
        reinterpret_cast<std::intptr_t>(target + 5);

    DWORD oldProtect = 0;
    if (!VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        VirtualFree(thunk, 0, MEM_RELEASE);
        return false;
    }
    target[0] = 0xE9;
    std::memcpy(target + 1, &detourRel, 4);
    VirtualProtect(target, 16, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), target, 16);

    g_target = target;
    g_thunk = thunk;
    g_varresThunkAsm = thunk;
    Log("varres: installed.");
    return true;
}

void Uninstall() {
    if (!g_thunk)
        return;

    // Restore the runner bytes first; the thunk page is deliberately left
    // allocated (same policy as the shared thunk pool): after the restore it
    // is unreachable dead code, and freeing it could only turn a straggler
    // call racing the restore into a fault.
    DWORD oldProtect = 0;
    if (VirtualProtect(g_target, 16, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        std::memcpy(g_target, g_orig, kPrologueLen);
        VirtualProtect(g_target, 16, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), g_target, 16);
    }
    g_target = nullptr;
    g_thunk = nullptr;
    g_varresThunkAsm = nullptr;
    Log("varres: uninstalled.");
}

} // namespace varres

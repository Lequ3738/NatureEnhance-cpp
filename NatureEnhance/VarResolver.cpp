#include "VarResolver.h"

#include "RunnerHook.h"
#include "xxhash.hpp"

#include <unordered_map>
#include <windows.h>

// variable_* 名字解析缓存：runner 的共享解析器两层都是线性查名，名字越多越慢。
// 这里按字节精确缓存结果，未命中仍走原函数，id 分配与大小写语义不变。GM8 单线程执行 GML，无需加锁。

// 内联汇编只能按 C 链接名取符号，C++ 名字修饰后取不到。
extern "C" void* g_varresThunkAsm = nullptr;

// 原函数参数走 EAX，C 调用约定表达不了，故从栈上取回再尾跳。
extern "C" __declspec(naked) int __cdecl varres_call_original(const char* name)
{
    __asm
    {
        mov eax, [esp + 4]              ; name
        jmp dword ptr [g_varresThunkAsm]
    }
}

namespace varres
{
    namespace
    {

        // 该点指令边界只有 5 字节，InlineHook 固定重放 9 字节会切进后续指令，故自带 detour。
        constexpr std::size_t kPrologueLen = 5;

        constexpr std::uint64_t kHashSeed = 0x9E3779B97F4A7C15ULL;

        std::uint8_t* g_target = nullptr;
        unsigned char g_orig[kPrologueLen] = {};
        std::uint8_t* g_thunk = nullptr;  // 搬移后的序言 + 跳回 target+5

        std::unordered_map<xxh::hash64_t, int> g_cache;

    } // namespace

    extern "C" int __cdecl varres_resolve(const char* name)
    {
        // 空 AnsiString 是空指针，取不到前缀长度；空名交回原解析器，避免解引用非法地址
        if (!name)
            return varres_call_original(name);
        const std::uint32_t len = *reinterpret_cast<const std::uint32_t*>(name - 4);
        if (len == 0)
            return varres_call_original(name);

        const xxh::hash64_t hash = xxh::xxhash<64>(name, len, kHashSeed);
        const auto it = g_cache.find(hash);
        if (it != g_cache.end())
            return it->second;

        const int id = varres_call_original(name);
        g_cache.emplace(hash, id);
        return id;
    }

    // detour 入口：id 从 EAX 返回，其余交给 varres_resolve。
    extern "C" __declspec(naked) void varres_detour()
    {
        __asm
        {
            push eax
            call varres_resolve
            add esp, 4
            ret
        }
    }

    bool Install()
    {
        if (g_thunk)
            return true;

        std::uint8_t* target = gm80hook::base() + gm80hook::RVA_VarNameResolve;

        // thunk：搬移序言后跳回 target+5。
        std::uint8_t* thunk = gm80hook::AllocThunk(kPrologueLen + 5);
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
        if (!VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;
        target[0] = 0xE9;
        std::memcpy(target + 1, &detourRel, 4);
        VirtualProtect(target, 16, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), target, 16);

        g_target = target;
        g_thunk = thunk;
        g_varresThunkAsm = thunk;
        gm80hook::LogLine("varres.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_thunk)
            return;

        // 先还原 runner 字节；thunk 页故意不释放，避免与还原竞争的在途调用跳进已释放页。
        DWORD oldProtect = 0;
        if (VirtualProtect(g_target, 16, PAGE_EXECUTE_READWRITE, &oldProtect))
        {
            std::memcpy(g_target, g_orig, kPrologueLen);
            VirtualProtect(g_target, 16, oldProtect, &oldProtect);
            // 16 是页内保护/刷新窗口，不是缓冲长度（分析器按 kPrologueLen 建模）
#pragma warning(suppress: 6385)
            FlushInstructionCache(GetCurrentProcess(), g_target, 16);
        }
        g_target = nullptr;
        g_thunk = nullptr;
        g_varresThunkAsm = nullptr;
        gm80hook::LogLine("varres.log", "uninstalled.");
    }

} // namespace varres

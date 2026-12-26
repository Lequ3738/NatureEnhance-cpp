#include "ArgCount.h"

#include "RunnerHook.h"

#include <cstdint>
#include <cstring>

#include <windows.h>

// 脚本实参个数查询：GM8.0 runner 在 GM80_ScriptCallWrapper 入口收到本次脚本调用的
// 实参个数，但只放在栈帧里，GML 侧读不到。这里在入口记录活动脚本调用的 argc，
// 返回时弹出，供 ArgumentCount / ArgumentCountSkip 查询；没有脚本帧时返回 0。

extern "C" {
    extern unsigned int g_ac_depth;
    extern unsigned int g_ac_argc[];
    extern void* g_ac_ret[];
    extern void* g_ac_wrapperThunk;
    extern void* g_ac_postHook;
}

namespace {

    constexpr unsigned int kMaxFrames = 2048;

    // 入口跳板：记录本次脚本调用的 argc，并把返回地址换成 ac_post_hook；
    // 原函数以 ret 0x10 返回，弹出 16 字节实参后落到 ac_post_hook。
    __declspec(naked) void ac_detour_entry()
    {
        __asm
        {
            pushfd
            pushad
            mov eax, dword ptr [g_ac_depth]
            cmp eax, 2048
            jae ac_entry_skip
            mov edx, dword ptr [esp + 0x34]
            mov ecx, dword ptr [esp + 0x24]
            mov dword ptr [g_ac_argc + eax*4], edx
            mov dword ptr [g_ac_ret + eax*4], ecx
            inc eax
            mov dword ptr [g_ac_depth], eax
            mov eax, dword ptr [g_ac_postHook]
            mov dword ptr [esp + 0x24], eax
        ac_entry_skip:
            popad
            popfd
            jmp dword ptr [g_ac_wrapperThunk]
        }
    }

    // 返回跳板：弹出本次脚本调用的 argc 记录，再跳回调用方的返回地址。
    __declspec(naked) void ac_post_hook()
    {
        __asm
        {
            pushfd
            push eax
            mov ecx, dword ptr [g_ac_depth]
            test ecx, ecx
            jz ac_post_empty
            dec ecx
            mov dword ptr [g_ac_depth], ecx
            pop eax
            popfd
            jmp dword ptr [g_ac_ret + ecx*4]
        ac_post_empty:
            pop eax
            popfd
            ret
        }
    }

    gm80hook::InlineHook g_hookWrapper;
    bool g_installed = false;

} // namespace

extern "C" {
    unsigned int g_ac_depth = 0;
    unsigned int g_ac_argc[kMaxFrames] = {};
    void* g_ac_ret[kMaxFrames] = {};
    void* g_ac_wrapperThunk = nullptr;
    void* g_ac_postHook = nullptr;
}

namespace argcount {

    bool Install()
    {
        if (g_installed)
            return true;

        std::uint8_t* const base = gm80hook::base();
        static const unsigned char kExpectedPrologue[9] = {
            0x55, 0x8B, 0xEC, 0x81, 0xC4, 0x6C, 0xFE, 0xFF, 0xFF
        };
        if (std::memcmp(base + gm80hook::RVA_ScriptCallWrap, kExpectedPrologue,
            sizeof kExpectedPrologue) != 0)
        {
            gm80hook::LogLine("argcount.log", "wrapper prologue mismatch, feature disabled.");
            return false;
        }

        static const unsigned char kExpectedRet[3] = { 0xC2, 0x10, 0x00 };
        if (std::memcmp(base + gm80hook::RVA_ScriptCallWrapRet, kExpectedRet,
            sizeof kExpectedRet) != 0)
        {
            gm80hook::LogLine("argcount.log", "wrapper epilogue mismatch, feature disabled.");
            return false;
        }

        g_ac_depth = 0;
        g_ac_postHook = reinterpret_cast<void*>(&ac_post_hook);
        if (!g_hookWrapper.install(gm80hook::RVA_ScriptCallWrap,
            reinterpret_cast<void*>(&ac_detour_entry)))
        {
            gm80hook::LogLine("argcount.log", "hook install failed.");
            return false;
        }
        g_ac_wrapperThunk = g_hookWrapper.target();
        g_installed = true;
        gm80hook::LogLine("argcount.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_installed)
            return;

        g_hookWrapper.uninstall();
        g_ac_depth = 0;
        g_installed = false;
        gm80hook::LogLine("argcount.log", "uninstalled.");
    }

} // namespace argcount

// 当前最内层脚本调用的实参个数；没有脚本帧（事件代码中直接调用）时返回 0。
extern "C" __declspec(dllexport) double __cdecl ArgumentCount()
{
    const unsigned int depth = g_ac_depth;
    if (depth == 0)
        return 0.0;
    return static_cast<double>(g_ac_argc[depth - 1]);
}

// 从最内层脚本帧向上跳过 skip 层后的实参个数；越界返回 0。
// GML 包装脚本 argument_count 传 1 以跳过自身帧。
extern "C" __declspec(dllexport) double __cdecl ArgumentCountSkip(double skip)
{
    const unsigned int depth = g_ac_depth;
    int skipFrames = static_cast<int>(skip);
    if (skipFrames < 0)
        skipFrames = 0;
    if (static_cast<unsigned int>(skipFrames) >= depth)
        return 0.0;
    return static_cast<double>(g_ac_argc[depth - 1 - static_cast<unsigned int>(skipFrames)]);
}

#include "FrameSortGuard.h"
#include "RunnerHook.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include <windows.h>

// 动画段排序守卫：GM80_RunFrame 的动画段按下标遍历房间实例数组并触发 Animation End，
// 而每次绘制进入 ScreenRegion 都会就地按 depth 排序同一数组。帧内新建的实例会让数组失序，
// 排序在遍历途中重排数组，导致部分实例一帧内被访问两次、整帧绘制两遍。
// 守卫在遍历前排一次序，动画段内屏蔽绘制入口的排序，帧末解除。

namespace framesort
{

    using gm80hook::base;


    static bool g_installed = false;

    // 动画段内为 1；守卫 stub 按绝对地址读它。runner 单线程，普通字节足够。
    static volatile unsigned char g_animGuard = 0;

    // begin stub 要调的排序函数。
    static void* g_sortEntry = nullptr;

    // 自发射 stub 与原调用字节（卸载时还原）。
    static std::uint8_t* g_stubGuard = nullptr;
    static std::uint8_t* g_stubBegin = nullptr;
    static std::uint8_t* g_stubEnd = nullptr;
    static unsigned char g_patchGuard[5] = {};
    static unsigned char g_patchBegin[5] = {};
    static unsigned char g_patchEnd[5] = {};

    // ---------------------------------------------------------------- 自发射 stub

    // 守卫 stub（17 字节）：cmp guard,0 / jne ret / mov ecx,sort / jmp ecx / ret。
    // 放行路径不动 eax（排序函数的房间参数）。
    static void emitGuardStub(std::uint8_t* s)
    {
        const std::uint32_t guardAddr =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&g_animGuard));
        const std::uint32_t sortAddr =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(g_sortEntry));

        s[0] = 0x80; // cmp byte ptr [guardAddr], 0
        s[1] = 0x3D;
        std::memcpy(s + 2, &guardAddr, 4);
        s[6] = 0x00;
        s[7] = 0x75; // jne +7 → ret（守卫已开，跳过排序）
        s[8] = 0x07;
        s[9] = 0xB9; // mov ecx, sortAddr
        std::memcpy(s + 10, &sortAddr, 4);
        s[14] = 0xFF; // jmp ecx（尾跳，排序的 ret 直接回调用方）
        s[15] = 0xE1;
        s[16] = 0xC3; // ret
    }

    // 帧函数调用点的 stub（18 字节）：保存寄存器、调 C 钩子、还原后尾跳原函数，
    // 原函数的 ret 仍回到帧函数。
    static void emitHookCallStub(std::uint8_t* s, void* hookFn, void* origFn)
    {
        const std::uint32_t hookAddr =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(hookFn));
        const std::uint32_t origAddr =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(origFn));

        s[0] = 0x60; // pushad
        s[1] = 0x9C; // pushfd
        s[2] = 0xB9; // mov ecx, hookAddr
        std::memcpy(s + 3, &hookAddr, 4);
        s[7] = 0xFF; // call ecx
        s[8] = 0xD1;
        s[9] = 0x9D;  // popfd
        s[10] = 0x61; // popad
        s[11] = 0xB9; // mov ecx, origAddr
        std::memcpy(s + 12, &origAddr, 4);
        s[16] = 0xFF; // jmp ecx
        s[17] = 0xE1;
    }

    // ---------------------------------------------------------------- 帧钩子

    // 排序函数从 eax 取房间，C 调用约定表达不了，改由 ecx 转入再尾跳。
    __declspec(naked) static void __fastcall callSortEax(void* /* room in ecx */)
    {
        __asm
        {
            mov eax, ecx
            jmp dword ptr [g_sortEntry]
        }
    }

    // 代替帧函数的相机推进调用：遍历前先排一次序，让动画段的每次绘制都看到最终深度序。
    static void beginAnimSection()
    {
        g_animGuard = 0;
        void* room = *reinterpret_cast<void* volatile*>(
            *reinterpret_cast<void* volatile*>(base() + gm80hook::RVA_CurRoomPtr));
        if (room)
            callSortEax(room);
        g_animGuard = 1;
    }

    // 代替帧函数的最后一个调用：动画段结束，绘制入口恢复排序。
    static void endAnimSection()
    {
        g_animGuard = 0;
    }

    // ---------------------------------------------------------------- 打补丁

    // 在调用点写入 call stub，written 留原字节供卸载还原。
    static bool patchCall(std::uint32_t rva, std::uint8_t* stub, unsigned char* written)
    {
        const std::intptr_t rel =
            reinterpret_cast<std::uint8_t*>(stub) - (base() + rva + 5);
        if (!gm80hook::Rel32Fits(rel))
            return false;

        written[0] = 0xE8;
        std::memcpy(written + 1, &rel, 4);
        return gm80hook::patchBytes(rva, written, 5);
    }

    bool Install()
    {
        if (g_installed)
            return true;

        g_sortEntry = base() + gm80hook::RVA_InstArraySort;

        g_stubGuard = gm80hook::AllocThunk(32);
        g_stubBegin = gm80hook::AllocThunk(32);
        g_stubEnd = gm80hook::AllocThunk(32);
        if (!g_stubGuard || !g_stubBegin || !g_stubEnd)
        {
            gm80hook::LogLine("framesort.log", "stub allocation failed, feature disabled.");
            return false;
        }

        emitGuardStub(g_stubGuard);
        emitHookCallStub(g_stubBegin, reinterpret_cast<void*>(&beginAnimSection),
            base() + gm80hook::RVA_ViewSpeedAdvance);
        emitHookCallStub(g_stubEnd, reinterpret_cast<void*>(&endAnimSection),
            base() + gm80hook::RVA_FrameEndFn);

        if (!patchCall(gm80hook::RVA_SortCallInScreenRegion, g_stubGuard, g_patchGuard))
            return false;
        if (!patchCall(gm80hook::RVA_FrameViewAdvanceCall, g_stubBegin, g_patchBegin))
        {
            gm80hook::patchBytes(gm80hook::RVA_SortCallInScreenRegion, g_patchGuard, 5);
            return false;
        }
        if (!patchCall(gm80hook::RVA_FrameEndCall, g_stubEnd, g_patchEnd))
        {
            gm80hook::patchBytes(gm80hook::RVA_FrameViewAdvanceCall, g_patchBegin, 5);
            gm80hook::patchBytes(gm80hook::RVA_SortCallInScreenRegion, g_patchGuard, 5);
            return false;
        }

        g_installed = true;
        gm80hook::LogLine("framesort.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_installed)
            return;
        // 按安装逆序还原。宿主可能在 runner 仍执行 GML 时释放本 DLL。
        gm80hook::patchBytes(gm80hook::RVA_FrameEndCall, g_patchEnd, 5);
        gm80hook::patchBytes(gm80hook::RVA_FrameViewAdvanceCall, g_patchBegin, 5);
        gm80hook::patchBytes(gm80hook::RVA_SortCallInScreenRegion, g_patchGuard, 5);
        g_animGuard = 0;
        g_installed = false;
    }

} // namespace framesort

#include "FastSlot.h"

#include "RunnerHook.h"

#include <cstdint>
#include <cstring>

#include <windows.h>

// RValue 槽操作快路径：GM8 每次 GML 调用都会用通用表驱动助手初始化、拷贝、清理
// 16 个 24 字节 RValue 实参槽。槽的实际类型固定是 RValue（+0 type、+8 double、
// +16 string），通用助手对每个槽都要解析字段描述符、memcpy 并调用字符串槽赋值/
// 清理；这里把 GM80_CallOpDispatch 与 GM80_ScriptCallWrapper 里的 9 个调用点换成
// RValue 专用实现：拷贝直接搬 24 字节，string 指针相同或为空时跳过引用计数操作；
// init/finalize 只处理 string 指针字段。所有助手保持原 Delphi 寄存器 ABI，类型
// 描述符或槽数不符时回退原函数。

// 内联汇编按 C 链接名取符号。
extern "C" {
    extern unsigned int g_fs_typeInfo;
    extern unsigned int g_fs_initCount;
    extern unsigned int g_fs_copyCount;
    extern unsigned int g_fs_finalizeCount;
    extern unsigned int g_fs_finalizeOneCount;
    extern unsigned int g_fs_stringOps;
    extern unsigned int g_fs_fallbacks;
    extern void* g_fs_origInit;
    extern void* g_fs_origCopy;
    extern void* g_fs_origFinalizeOne;
    extern void* g_fs_origFinalizeSlots;
    extern void* g_fs_strSlotSet;
    extern void* g_fs_lstrClr;
}

namespace {

    constexpr int kSlotCount = 16;
    constexpr int kSlotSize = 24;

    // 初始化 16 个 RValue 槽：原 sub_406448 对 RValue 数组只清零各槽的 string 指针。
    __declspec(naked) void fs_initSlots()
    {
        __asm
        {
            cmp edx, dword ptr [g_fs_typeInfo]
            jne fs_init_fallback
            cmp ecx, 16
            jne fs_init_fallback
            inc dword ptr [g_fs_initCount]
            mov edx, eax
            mov ecx, 16
        fs_init_loop:
            mov dword ptr [edx + 16], 0
            add edx, 24
            dec ecx
            jnz fs_init_loop
            ret
        fs_init_fallback:
            inc dword ptr [g_fs_fallbacks]
            jmp dword ptr [g_fs_origInit]
        }
    }

    // 拷贝单个 RValue 槽：0..15 与 20..23 原样搬，+16 的 string 指针不同才走原
    // GM80_LStrArrSlotSet 做引用计数转移；相同或都为空时原路径净效果为零。
    __declspec(naked) void fs_copyRValue()
    {
        __asm
        {
            cmp ecx, dword ptr [g_fs_typeInfo]
            jne fs_copy_fallback
            inc dword ptr [g_fs_copyCount]
            cmp eax, edx
            je fs_copy_done
            mov ecx, dword ptr [edx]
            mov dword ptr [eax], ecx
            mov ecx, dword ptr [edx + 4]
            mov dword ptr [eax + 4], ecx
            mov ecx, dword ptr [edx + 8]
            mov dword ptr [eax + 8], ecx
            mov ecx, dword ptr [edx + 12]
            mov dword ptr [eax + 12], ecx
            mov ecx, dword ptr [edx + 20]
            mov dword ptr [eax + 20], ecx
            mov ecx, dword ptr [edx + 16]
            cmp ecx, dword ptr [eax + 16]
            je fs_copy_done
            inc dword ptr [g_fs_stringOps]
            lea eax, [eax + 16]
            mov edx, ecx
            call dword ptr [g_fs_strSlotSet]
        fs_copy_done:
            ret
        fs_copy_fallback:
            inc dword ptr [g_fs_fallbacks]
            jmp dword ptr [g_fs_origCopy]
        }
    }

    // 清理单个 RValue：只对非空 string 指针调原 GM80_LStrClr，返回原指针。
    __declspec(naked) void fs_finalizeOne()
    {
        __asm
        {
            cmp edx, dword ptr [g_fs_typeInfo]
            jne fs_fin1_fallback
            inc dword ptr [g_fs_finalizeOneCount]
            mov edx, dword ptr [eax + 16]
            test edx, edx
            jz fs_fin1_done
            inc dword ptr [g_fs_stringOps]
            push eax
            add eax, 16
            call dword ptr [g_fs_lstrClr]
            pop eax
        fs_fin1_done:
            ret
        fs_fin1_fallback:
            inc dword ptr [g_fs_fallbacks]
            jmp dword ptr [g_fs_origFinalizeOne]
        }
    }

    // 清理 16 个 RValue 槽：原 sub_406534 对每槽走三层调用到 GM80_LStrClr，
    // 空指针也照走；这里只在非空时调用，并保持返回原指针。
    __declspec(naked) void fs_finalizeSlots()
    {
        __asm
        {
            cmp edx, dword ptr [g_fs_typeInfo]
            jne fs_finN_fallback
            cmp ecx, 16
            jne fs_finN_fallback
            inc dword ptr [g_fs_finalizeCount]
            push ebx
            push edi
            push eax
            mov ebx, eax
            lea edi, [eax + 384]
        fs_finN_loop:
            mov eax, dword ptr [ebx + 16]
            test eax, eax
            jz fs_finN_skip
            inc dword ptr [g_fs_stringOps]
            lea eax, [ebx + 16]
            call dword ptr [g_fs_lstrClr]
        fs_finN_skip:
            add ebx, 24
            cmp ebx, edi
            jb fs_finN_loop
            pop eax
            pop edi
            pop ebx
            ret
        fs_finN_fallback:
            inc dword ptr [g_fs_fallbacks]
            jmp dword ptr [g_fs_origFinalizeSlots]
        }
    }

    struct PatchDef
    {
        std::uint32_t rva;
        std::uint32_t targetRva; // 原 call 的目标 RVA
        unsigned char orig[5];
    };

    PatchDef g_calls[] = {
        { gm80hook::RVA_CallOp_InitSlots,         gm80hook::RVA_SlotInit,         {} },
        { gm80hook::RVA_CallOp_CopyResult,        gm80hook::RVA_SlotCopyRValue,   {} },
        { gm80hook::RVA_CallOp_FinalizeResult,    gm80hook::RVA_SlotFinalizeOne,  {} },
        { gm80hook::RVA_CallOp_FinalizeSlots,     gm80hook::RVA_SlotFinalizeMany, {} },
        { gm80hook::RVA_ScriptWrap_InitSlots,     gm80hook::RVA_SlotInit,         {} },
        { gm80hook::RVA_ScriptWrap_CopyBackup,    gm80hook::RVA_SlotCopyRValue,   {} },
        { gm80hook::RVA_ScriptWrap_CopyArgs,      gm80hook::RVA_SlotCopyRValue,   {} },
        { gm80hook::RVA_ScriptWrap_CopyRestore,   gm80hook::RVA_SlotCopyRValue,   {} },
        { gm80hook::RVA_ScriptWrap_FinalizeSlots, gm80hook::RVA_SlotFinalizeMany, {} },
    };
    constexpr std::size_t kPatchCount = sizeof(g_calls) / sizeof(g_calls[0]);

    bool g_installed = false;

    bool verifyCall(const PatchDef& d)
    {
        const std::uint8_t* p = gm80hook::base() + d.rva;
        if (p[0] != 0xE8)
            return false;
        std::int32_t rel = 0;
        std::memcpy(&rel, p + 1, sizeof(rel));
        return reinterpret_cast<const std::uint8_t*>(p + 5 + rel) ==
            gm80hook::base() + d.targetRva;
    }

    bool patchToCall(PatchDef& d, void* fn)
    {
        std::uint8_t* p = gm80hook::base() + d.rva;
        const std::intptr_t rel = reinterpret_cast<std::uint8_t*>(fn) - (p + 5);
        if (!gm80hook::Rel32Fits(rel))
            return false;

        std::memcpy(d.orig, p, 5);
        unsigned char repl[5];
        repl[0] = 0xE8;
        const std::int32_t rel32 = static_cast<std::int32_t>(rel);
        std::memcpy(repl + 1, &rel32, 4);
        return gm80hook::patchBytes(d.rva, repl, 5);
    }

    void restoreCall(PatchDef& d)
    {
        gm80hook::patchBytes(d.rva, d.orig, 5);
    }

    void restoreAll(std::size_t appliedCount)
    {
        while (appliedCount > 0)
        {
            --appliedCount;
            restoreCall(g_calls[appliedCount]);
        }
    }

    bool checkRValueDescriptor()
    {
        const std::uint32_t typeInfo = *reinterpret_cast<const std::uint32_t*>(
            gm80hook::base() + gm80hook::RVA_RValueTypePtr);
        if (typeInfo == 0)
            return false;
        // RValue 描述符：kind=0x0E（结构）、名字 "RValue"、字段数 1（+16 的 string 字段）。
        const std::uint8_t* d = reinterpret_cast<const std::uint8_t*>(typeInfo);
        if (d[0] != 0x0E || d[1] != 6 || std::memcmp(d + 2, "RValue", 6) != 0)
            return false;
        g_fs_typeInfo = typeInfo;
        return true;
    }

} // namespace

extern "C" {
    unsigned int g_fs_typeInfo = 0;
    unsigned int g_fs_initCount = 0;
    unsigned int g_fs_copyCount = 0;
    unsigned int g_fs_finalizeCount = 0;
    unsigned int g_fs_finalizeOneCount = 0;
    unsigned int g_fs_stringOps = 0;
    unsigned int g_fs_fallbacks = 0;
    void* g_fs_origInit = nullptr;
    void* g_fs_origCopy = nullptr;
    void* g_fs_origFinalizeOne = nullptr;
    void* g_fs_origFinalizeSlots = nullptr;
    void* g_fs_strSlotSet = nullptr;
    void* g_fs_lstrClr = nullptr;
}

namespace fastslot {

    bool Install()
    {
        if (g_installed)
            return true;

        for (std::size_t i = 0; i < kPatchCount; ++i)
        {
            if (!verifyCall(g_calls[i]))
            {
                gm80hook::LogLine("fastslot.log", "call signature mismatch, feature disabled.");
                return false;
            }
        }

        if (!checkRValueDescriptor())
        {
            gm80hook::LogLine("fastslot.log", "RValue descriptor mismatch, feature disabled.");
            return false;
        }

        g_fs_origInit = gm80hook::base() + gm80hook::RVA_SlotInit;
        g_fs_origCopy = gm80hook::base() + gm80hook::RVA_SlotCopyRValue;
        g_fs_origFinalizeOne = gm80hook::base() + gm80hook::RVA_SlotFinalizeOne;
        g_fs_origFinalizeSlots = gm80hook::base() + gm80hook::RVA_SlotFinalizeMany;
        g_fs_strSlotSet = gm80hook::base() + gm80hook::RVA_StrSlotSet;
        g_fs_lstrClr = gm80hook::base() + gm80hook::RVA_LStrClr;
        g_fs_initCount = 0;
        g_fs_copyCount = 0;
        g_fs_finalizeCount = 0;
        g_fs_finalizeOneCount = 0;
        g_fs_stringOps = 0;
        g_fs_fallbacks = 0;

        void* const targets[kPatchCount] = {
            reinterpret_cast<void*>(&fs_initSlots),
            reinterpret_cast<void*>(&fs_copyRValue),
            reinterpret_cast<void*>(&fs_finalizeOne),
            reinterpret_cast<void*>(&fs_finalizeSlots),
            reinterpret_cast<void*>(&fs_initSlots),
            reinterpret_cast<void*>(&fs_copyRValue),
            reinterpret_cast<void*>(&fs_copyRValue),
            reinterpret_cast<void*>(&fs_copyRValue),
            reinterpret_cast<void*>(&fs_finalizeSlots),
        };

        for (std::size_t i = 0; i < kPatchCount; ++i)
        {
            if (!patchToCall(g_calls[i], targets[i]))
            {
                restoreAll(i);
                gm80hook::LogLine("fastslot.log", "patch failed, feature disabled.");
                return false;
            }
        }

        g_installed = true;
        gm80hook::LogLine("fastslot.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_installed)
            return;

        restoreAll(kPatchCount);
        g_installed = false;
        gm80hook::LogLine("fastslot.log", "uninstalled.");
    }

} // namespace fastslot

// 观测导出：0 初始化槽次数、1 槽拷贝次数、2 槽数组清理次数、3 单槽清理次数、
// 4 字符串引用计数操作次数、5 回退原函数次数。
extern "C" __declspec(dllexport) double __cdecl FastSlotStats(double which)
{
    switch (static_cast<int>(which))
    {
    case 0: return static_cast<double>(g_fs_initCount);
    case 1: return static_cast<double>(g_fs_copyCount);
    case 2: return static_cast<double>(g_fs_finalizeCount);
    case 3: return static_cast<double>(g_fs_finalizeOneCount);
    case 4: return static_cast<double>(g_fs_stringOps);
    case 5: return static_cast<double>(g_fs_fallbacks);
    default: return 0.0;
    }
}

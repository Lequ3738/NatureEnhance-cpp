#include "DrawBatch.h"
#include "RunnerHook.h"
#include "d3d_adapter.h"
#include "Main.h"

#include <cstdint>
#include <cstring>

#include <windows.h>

// 房间图块绘制合批：GM80_RoomDraw 的图块流中，连续图块 quad 先攒进固定顶点缓冲，
// 在纹理切换、实例绘制、粒子层与合并循环结束时一次性提交。只接管图块路径；
// 其余绘制与签名不符的 runner 保持原生行为。
//
// 钩点（RVA，GM8.0 runner，基址 0x400000）：
//   0x0BF48D GM80_RoomDraw 调 INNER_draw_background_part 的调用点：置"图块绘制中"标志，
//            并把返回地址换成出口桩（清除标志）。INNER_draw_background_part 内走
//            sub_4A3D84 -> DrawImage（非旋转路径）。
//   0x00A3EFF sub_4A3D84 内 call DrawImage：图块标志为 1 时截获 quad（读数栈 8 个
//            double + eax 纹理 + edx 颜色 + current_object_depth），为 0 时透传 DrawImage。
//   0x0BF1BB / 0x0BF4C7 / 0x0BF5EF 三处 call INNER_d3d_set_depth：先刷批再原样调 set_depth。
//            分别对应粒子层、实例绘制、合并循环结束。

// 观测计数声明（定义在本文件下方 extern "C" 块）：flush 提交的 quad 总数 / 批次数 / 单批最大 quad 数。
extern "C" {
    extern unsigned __int64 g_db_totalQuads;
    extern unsigned __int64 g_db_totalBatches;
    extern unsigned int g_db_maxBatch;
}

namespace {

    constexpr int kMaxQuads = 4096;

    struct Vertex
    {
        float x, y, z;
        DWORD color;
        float u, v;
    };
    static_assert(sizeof(Vertex) == 24, "DrawImage vertex layout");

    Vertex g_verts[kMaxQuads * 6];
    int g_quadCount = 0;
    void* g_tex = nullptr;

    // 钩子需要从 asm 访问的符号（extern "C" 保证符号名可被内联汇编解析）。
    using CaptureFn = void (*)(void* tex, unsigned int color, const double* args);
    using FlushFn = void (*)(void);
    using FvfFn = HRESULT(WINAPI*)(void* dev, DWORD fvf);

    // FVF 设置调用点 0x0A372A 原为 D3D8 SetVertexShader 调用；GMDirectX9 加载后会把它
    // 改写成 NOP + call 自己的 SetVertexShader 包装（保持自定义 VS 绑定）。刷批时走同一条
    // 路径，避免在自定义 VS 激活时直接 SetFVF 破坏绑定。
    FvfFn g_fvfFn = nullptr;
    void* g_lastDev = nullptr;

    constexpr DWORD kFvfTex2D = 0x142; // D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1
    constexpr DWORD kTriList = 4;      // D3DPT_TRIANGLELIST
    constexpr DWORD kAddrU = 1;        // D3DSAMP_ADDRESSU
    constexpr DWORD kAddrV = 2;        // D3DSAMP_ADDRESSV
    constexpr DWORD kAddrClamp = 3;    // D3DTADDRESS_CLAMP
    constexpr DWORD kTssAddrU = 13;    // D3DTSS_ADDRESSU (D3D8)
    constexpr DWORD kTssAddrV = 14;    // D3DTSS_ADDRESSV (D3D8)

    inline float fx(double v) { return static_cast<float>(v); }

    // GMDirectX9 的补丁不是定死的：查找失败不缓存，等它加载后再补解析。
    void ensureFvfFn()
    {
        if (g_fvfFn)
            return;

        std::uint8_t* site = gm80hook::base() + gm80hook::RVA_DrawImageFvfSetSite;
        if (site[0] == 0x90 && site[1] == 0xE8)
        {
            std::int32_t rel = 0;
            std::memcpy(&rel, site + 2, sizeof(rel));
            g_fvfFn = reinterpret_cast<FvfFn>(site + 6 + rel);
        }
    }

    void flushImpl()
    {
        if (g_quadCount == 0 || g_tex == nullptr)
        {
            g_quadCount = 0;
            g_tex = nullptr;
            return;
        }

        // 设备可能被 GMDirectX9 的恢复路径重建（runner 全局 0x58D388 会更新），
        // 每批前取当前指针；设备不变时不重复同步版本判定。
        void* dev = nullptr;
        std::memcpy(&dev, gm80hook::base() + 0x18D388, sizeof(dev));
        if (dev && dev != g_lastDev)
        {
            d3d::ensure_version(dev, d3d::iface());
            g_lastDev = dev;
        }

        if (d3d::version() == d3d::V9)
        {
            d3d::set_sampler_state(0, kAddrU, kAddrClamp);
            d3d::set_sampler_state(0, kAddrV, kAddrClamp);
        }
        else
        {
            d3d::set_texture_stage_state(0, kTssAddrU, kAddrClamp);
            d3d::set_texture_stage_state(0, kTssAddrV, kAddrClamp);
        }
        d3d::set_texture(0, g_tex);
        ensureFvfFn();
        if (g_fvfFn && dev)
            g_fvfFn(dev, kFvfTex2D);
        else
            d3d::set_fvf(kFvfTex2D);

        d3d::draw_primitive_up(kTriList, static_cast<DWORD>(g_quadCount * 2),
            g_verts, static_cast<DWORD>(sizeof(Vertex)));

        g_db_totalQuads += static_cast<unsigned __int64>(g_quadCount);
        g_db_totalBatches += 1;
        if (static_cast<unsigned int>(g_quadCount) > g_db_maxBatch)
            g_db_maxBatch = static_cast<unsigned int>(g_quadCount);
        g_quadCount = 0;
        g_tex = nullptr;
    }

    // 截获 DrawImage 的原始参数：args 指向 DrawImage 进入后 [ebp+8] 位置，对应
    // [ebp+8]=v2.v、[ebp+0x10]=u2、[ebp+0x18]=v、[ebp+0x20]=u、
    // [ebp+0x28]=y2、[ebp+0x30]=x2、[ebp+0x38]=y1、[ebp+0x40]=x1。
    void captureImpl(void* tex, unsigned int color, const double* args)
    {
        if (g_tex != nullptr && g_tex != tex)
            flushImpl();
        if (g_quadCount >= kMaxQuads)
            flushImpl();

        const double x1 = args[7];
        const double y1 = args[6];
        const double x2 = args[5];
        const double y2 = args[4];
        const double u1 = args[3];
        const double v1 = args[2];
        const double u2 = args[1];
        const double v2 = args[0];

        float z = 0.0f;
        void* depthPtr = nullptr;
        std::memcpy(&depthPtr, gm80hook::base() + gm80hook::RVA_CurrentObjectDepthPtr, sizeof(depthPtr));
        if (depthPtr)
        {
            double depth = 0.0;
            std::memcpy(&depth, depthPtr, sizeof(depth));
            z = fx(depth);
        }

        g_tex = tex;
        Vertex* out = g_verts + g_quadCount * 6;
        const Vertex p0 = { fx(x1), fx(y1), z, color, fx(u1), fx(v1) };
        const Vertex p1 = { fx(x2), fx(y1), z, color, fx(u2), fx(v1) };
        const Vertex p2 = { fx(x2), fx(y2), z, color, fx(u2), fx(v2) };
        const Vertex p3 = { fx(x1), fx(y2), z, color, fx(u1), fx(v2) };
        out[0] = p0;
        out[1] = p1;
        out[2] = p2;
        out[3] = p0;
        out[4] = p2;
        out[5] = p3;
        g_quadCount += 1;
    }

} // namespace

extern "C" {
    unsigned char g_db_inTile = 0;
    CaptureFn g_db_capture = nullptr;
    FlushFn g_db_flush = nullptr;
    void* g_db_origDrawBgPart = nullptr;
    void* g_db_origDrawImage = nullptr;
    void* g_db_origSetDepth = nullptr;
    void* g_db_tileExit = nullptr;
    void* g_db_tileResume = nullptr;
    unsigned __int64 g_db_totalQuads = 0;
    unsigned __int64 g_db_totalBatches = 0;
    unsigned int g_db_maxBatch = 0;
}

namespace {

    // 图块调用入口：置标志、把返回地址换成 db_tileExit，再尾跳 INNER_draw_background_part。
    // 不碰 eax/edx/flags：INNER_draw_background_part 用 eax 取背景信息、edx 取顶点颜色。
    __declspec(naked) void db_tileEntry()
    {
        __asm
        {
            mov byte ptr [g_db_inTile], 1
            push eax
            mov eax, dword ptr [g_db_tileExit]
            mov dword ptr [esp + 4], eax
            pop eax
            jmp dword ptr [g_db_origDrawBgPart]
        }
    }

    // INNER_draw_background_part 返回后的出口：清标志，跳回 RoomDraw 原返回地址。
    __declspec(naked) void db_tileExit()
    {
        __asm
        {
            mov byte ptr [g_db_inTile], 0
            jmp dword ptr [g_db_tileResume]
        }
    }

    // 替换 sub_4A3D84 内 call DrawImage：图块绘制中采集 quad，否则透传。
    // 进入时 [esp]=返回地址、[esp+4] 起为 8 个 double 参数。采集后按原函数 retn 40h 清参。
    __declspec(naked) void db_drawImageHook()
    {
        __asm
        {
            cmp byte ptr [g_db_inTile], 0
            jne capture_path
            jmp dword ptr [g_db_origDrawImage]
        capture_path:
            pushfd
            pushad
            // 当前 esp = 入口 esp - 36：eax=[esp+28]、edx=[esp+20]、args=[esp+40]
            mov eax, dword ptr [esp + 28]
            mov edx, dword ptr [esp + 20]
            lea ecx, [esp + 40]
            push ecx
            push edx
            push eax
            call dword ptr [g_db_capture]
            add esp, 12
            popad
            popfd
            xor eax, eax
            ret 40h
        }
    }

    // 替换三处 call INNER_d3d_set_depth：先刷批，再原样尾跳 set_depth。
    // 进入时 [esp]=返回地址、[esp+4] 起为 double 参数；尾跳后 set_depth 的 retn 8 语义不变。
    __declspec(naked) void db_flushStub()
    {
        __asm
        {
            pushfd
            pushad
            call dword ptr [g_db_flush]
            popad
            popfd
            jmp dword ptr [g_db_origSetDepth]
        }
    }

    struct PatchDef
    {
        std::uint32_t rva;
        std::uint32_t targetRva; // 原 call 的目标 RVA
        unsigned char orig[5];
    };

    PatchDef g_calls[] = {
        { gm80hook::RVA_DrawBatch_TileCall,          gm80hook::RVA_InnerDrawBackgroundPart, {} },
        { gm80hook::RVA_DrawBatch_ParticleDepthCall, gm80hook::RVA_InnerD3dSetDepth,         {} },
        { gm80hook::RVA_DrawBatch_InstanceDepthCall, gm80hook::RVA_InnerD3dSetDepth,         {} },
        { gm80hook::RVA_DrawBatch_LoopEndDepthCall,  gm80hook::RVA_InnerD3dSetDepth,         {} },
        { gm80hook::RVA_DrawImageCall,               gm80hook::RVA_DrawImage,                {} },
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
        const std::intptr_t rel =
            reinterpret_cast<std::uint8_t*>(fn) - (p + 5);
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

} // namespace

namespace drawbatch {

    bool Install()
    {
        if (g_installed)
            return true;

        for (std::size_t i = 0; i < kPatchCount; ++i)
        {
            if (!verifyCall(g_calls[i]))
            {
                gm80hook::LogLine("drawbatch.log", "call signature mismatch, feature disabled.");
                return false;
            }
        }

        // 核对图块调用返回点：0x0BF492 应为 inc esi(46) + jmp(0xE9 ...)。
        const std::uint8_t* resume = gm80hook::base() + gm80hook::RVA_RoomDrawResumeAfterTile;
        if (resume[0] != 0x46 || resume[1] != 0xE9)
        {
            gm80hook::LogLine("drawbatch.log", "resume signature mismatch, feature disabled.");
            return false;
        }

        g_db_capture = &captureImpl;
        g_db_flush = &flushImpl;
        g_db_tileExit = reinterpret_cast<void*>(&db_tileExit);
        g_db_tileResume = gm80hook::base() + gm80hook::RVA_RoomDrawResumeAfterTile;
        g_db_origDrawBgPart = gm80hook::base() + gm80hook::RVA_InnerDrawBackgroundPart;
        g_db_origDrawImage = gm80hook::base() + gm80hook::RVA_DrawImage;
        g_db_origSetDepth = gm80hook::base() + gm80hook::RVA_InnerD3dSetDepth;
        g_db_inTile = 0;
        g_quadCount = 0;
        g_tex = nullptr;
        g_fvfFn = nullptr;
        g_lastDev = nullptr;

        void* const targets[kPatchCount] = {
            reinterpret_cast<void*>(&db_tileEntry),
            reinterpret_cast<void*>(&db_flushStub),
            reinterpret_cast<void*>(&db_flushStub),
            reinterpret_cast<void*>(&db_flushStub),
            reinterpret_cast<void*>(&db_drawImageHook),
        };

        for (std::size_t i = 0; i < kPatchCount; ++i)
        {
            if (!patchToCall(g_calls[i], targets[i]))
            {
                restoreAll(i);
                gm80hook::LogLine("drawbatch.log", "patch failed, feature disabled.");
                return false;
            }
        }

        g_installed = true;
        gm80hook::LogLine("drawbatch.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_installed)
            return;

        // 逆序还原。先清图块标志，防执行中的路径残留。
        g_db_inTile = 0;
        restoreAll(kPatchCount);
        g_installed = false;
        g_quadCount = 0;
        g_tex = nullptr;
        gm80hook::LogLine("drawbatch.log", "uninstalled.");
    }

} // namespace drawbatch

// 观测导出：q = 累计 quad 数、b = 累计批次数、m = 单批最大 quad 数。
// 只在排查合批收益时由外部调用，不参与绘制流程；参数 q/b/m 可为 0。
extern "C" __declspec(dllexport) double __cdecl DrawBatchStats(double which)
{
    if (which == 0)
        return static_cast<double>(g_db_totalQuads);
    if (which == 1)
        return static_cast<double>(g_db_totalBatches);
    if (which == 2)
        return static_cast<double>(g_db_maxBatch);
    return 0.0;
}

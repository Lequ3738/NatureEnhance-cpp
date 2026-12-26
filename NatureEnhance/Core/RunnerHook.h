#pragma once

// GM8.0 runner 的 RVA 地址表与钩子基建，本文件是全部 runner 偏移的唯一出处。
// 地址按 GM8.0 runner（空工程.exe，基址 0x400000）逐条核对。

#include <cstddef>
#include <cstdint>

namespace gm80hook
{

    // ---- detour 目标 ----
    constexpr std::uint32_t RVA_CallOpDispatch = 0x126FC0; // sub_526FC0（eax=ctx、edx=callNode、ecx=result），普通 ret
    constexpr std::uint32_t RVA_ShowError      = 0x13F44C; // ShowError（eax=消息串、dl=fatal），普通 ret
    constexpr std::uint32_t RVA_ErrorDisplaySink = 0x13F2AC; // GM80_ErrorDisplaySink（eax=文本串、dl=fatal），全部错误文本的最终显示出口

    // ScriptCallWrapper（0x1290FC）入口 prologue 9 字节、结尾 ret 0x10：入口钩子必须尾跳 thunk，
    // 不能在 detour 里 call 原函数（ret 0x10 会弹掉调用方的 16 字节实参）。
    // 错误路径所需信息由上面的分派钩提供，这里另有 2 字节抑制补丁（RVA_SuppressJnz）；
    // ArgCount 模块在入口挂钩记录活动脚本调用的 argc。
    constexpr std::uint32_t RVA_ScriptCallWrap = 0x1290FC;
    constexpr std::uint32_t RVA_ScriptCallWrapRet = 0x1292F2; // ret 0x10

    // ---- 变量名解析器（见 VarResolver.cpp） ----
    // variable_local_*/variable_global_* 共用的名字解析器：eax=名字串 → eax=id，普通 ret。
    // 两层查名都是线性扫描，故前置字节精确缓存；未命中仍走原函数，id 分配与大小写语义不变。
    // 该点指令边界只有 5 字节，自带 detour（InlineHook 固定重放 9 字节会切进后续指令）。
    constexpr std::uint32_t RVA_VarNameResolve = 0x1263D8; // sub_5263D8

    // ---- 补丁点：脚本失败时跳过原生的 "In script <名字>:" 前置 ----
    constexpr std::uint32_t RVA_SuppressJnz = 0x129248; // 75 3C（jnz）→ EB 3C（jmp）
    inline constexpr unsigned char ORIG_SuppressJnz[2] = { 0x75, 0x3C };  // 原字节，卸载时还原
    inline constexpr unsigned char PATCH_SuppressJmp[2] = { 0xEB, 0x3C };

    // ---- 经指针调用的 runner 字符串助手 ----
    constexpr std::uint32_t RVA_LStrCatN = 0x005CB8; // eax=&目标变量、edx=段数、栈=各段；压栈顺序即文本顺序；被调方清栈
    constexpr std::uint32_t RVA_LStrClr  = 0x005934; // eax=&字符串变量

    // show_error(str, fatal) 的原生实现，经其 SetFunction 注册识别；内建表项 +0x44 持有该指针。
    // 用于跳过主动 show_error 的位置块。
    constexpr std::uint32_t RVA_ShowErrorImpl = 0x163B28;

    // 解压代码对象里存的源码：编译后的 exe 不在 [codeObj+0x0C] 明文保存源码，原生报错器先解压再数行。
    // ABI：eax=代码对象，edx=&AnsiString 变量；被调方先清变量再写，普通 ret。
    constexpr std::uint32_t RVA_SourceDecompress = 0x143CB0; // sub_543CB0

    // ---- DefaultArray 写路径（见 DefaultArray.cpp） ----
    // variable_local_array_set/array2_set 共用的写内层：eax=self 实例、edx=名字 id、
    // ecx=flat（二维 = 32000*行+列）、ebx=可写 RValue 块（+0 类型字节会被置 1）、栈=值 RValue；
    // 被调方清一个栈参。实例变量表形态：{条目数组 @+4, 数量 @+8}，条目步长 0x28，id 在 +0。
    constexpr std::uint32_t RVA_INNER_VarLocalSet = 0x125E20;

    // ---- 数组长度（见 Main.cpp 的 Array*Resize） ----
    // 长度原语 = 精灵区那支 RVA_gm_array_grow（Delphi _DynArraySetLength）：新长度小于旧长度时
    // 先 finalize 被裁掉的元素再 realloc 到小尺寸，扩缩同一条路；新长度为 0 时整块释放。
    // 元素类型描述符存在数据段的这两个 dword 里，调用时再解引用。
    constexpr std::uint32_t RVA_TypeInfoValue = 0x0A861C; // dword：GMVALUE 元素描述符（行内元素）
    constexpr std::uint32_t RVA_TypeInfoRow   = 0x0A8644; // dword：行数组描述符（values 的元素）

    // ---- 复用的 runner 字符串字面量 ----
    constexpr std::uint32_t RVA_LitInScript = 0x129300; // "In script "
    constexpr std::uint32_t RVA_LitColon    = 0x129314; // ":"
    constexpr std::uint32_t RVA_LitCR       = 0x129320; // "\r"

    // ---- 运行期全局 ----
    constexpr std::uint32_t RVA_ScriptResArray  = 0x18F13C; // dword：脚本资源数组；[res+8]=代码对象
    constexpr std::uint32_t RVA_ScriptNameArray = 0x18F140; // dword：AnsiString 名字数组
    constexpr std::uint32_t RVA_ScriptCount     = 0x18F144; // dword
    constexpr std::uint32_t RVA_ErrorInProgress = 0x18F194; // byte：拼代码错误文本期间置 1
    constexpr std::uint32_t RVA_ErrBufVarPtr    = 0x18FC98; // dword：错误文本 AnsiString 变量的地址
    constexpr std::uint32_t RVA_BuiltinTable    = 0x18FBE8; // 双重间接：此处 dword → 数组变量 → 堆条目，与分派器解析一致

    // ---- 错误弹窗开关 ----
    // “显示错误信息”游戏设置的运行期副本，由设置加载器播种。
    // GM80_ErrorDisplaySink 只在该字节非 0 时显示错误文本；清 0 压制全部错误弹窗，
    // 包括 execute_string 对编译失败代码弹的框；error_occurred/error_last 仍向 GML 报告。
    // 写入前必须校验下面的指针槽等于 base+RVA_ErrorMsgEnabled，不符则不写。
    constexpr std::uint32_t RVA_ErrorMsgEnabled  = 0x18D458; // byte：1 = 显示错误信息
    constexpr std::uint32_t RVA_pErrorMsgEnabled = 0x18FA58; // dword：ErrorDisplaySink 指向该开关的指针

    // ---- 内建表项 ----
    constexpr std::uint32_t OFF_BuiltinFnPtr    = 0x44; // [表项+0x44] = 实现函数指针

    // ---- 结构偏移 ----
    constexpr std::uint32_t OFF_CtxCodeObj   = 0x0C; // [ctx+0x0C] = 执行中代码的代码对象
    constexpr std::uint32_t OFF_CodeSource   = 0x0C; // [codeObj+0x0C] = 存的（压缩）源码串
    constexpr std::uint32_t OFF_NodeFuncId   = 0x04; // [callNode+0x04] = 函数 id
    constexpr std::uint32_t OFF_NodePos      = 0x30; // [callNode+0x30] = 调用点的 1 基字符位置
    constexpr std::uint32_t OFF_ScriptResCode = 0x08; // [scriptRes+0x08] = 脚本体自身的代码对象
                                                      // （sub_528B3C：codeObj+4=类型、+8=编译体、+0xC=源码）

    // ---- 函数 id 区间 ----
    constexpr std::uint32_t FID_SCRIPT_BASE = 100000; // 100000..499999：脚本，id-100000 = 脚本下标
    constexpr std::uint32_t FID_EXT_BASE    = 500000; // ≥ 500000：扩展函数

    // ---- 动画段排序守卫（见 FrameSortGuard.cpp） ----
    // 动画段按下标遍历房间实例数组并触发 Animation End；绘制驱动挂在该事件上，
    // 每次进入 ScreenRegion 都会就地按 depth 排序同一数组。帧内新建实例让数组失序，
    // 排序在遍历途中重排，部分实例一帧被访问两次、整帧绘制两遍。
    constexpr std::uint32_t RVA_InstArraySort          = 0x0AEF24; // GM80_InstArraySortByDepth（房间参数在 eax）
    constexpr std::uint32_t RVA_SortCallInScreenRegion = 0x0BF861; // 唯一调用点，在 ScreenRegion
    constexpr std::uint32_t RVA_ViewSpeedAdvance       = 0x0AF130; // GM80_ViewSpeedAdvance（遍历前的最后一个调用）
    constexpr std::uint32_t RVA_FrameViewAdvanceCall   = 0x13E75E; // GM80_RunFrame 里对 GM80_ViewSpeedAdvance 的调用
    constexpr std::uint32_t RVA_FrameEndFn             = 0x113EC8; // sub_513EC8，帧函数的最后一个调用
    constexpr std::uint32_t RVA_FrameEndCall           = 0x13E803; // GM80_RunFrame 里对 sub_513EC8 的调用
    constexpr std::uint32_t RVA_CurRoomPtr             = 0x18FAC4; // dword：当前房间指针变量的地址

    // ---- 固定 60Hz 逻辑调度（见 FramePacer.cpp） ----
    constexpr std::uint32_t RVA_MainLoopRunFrameCall   = 0x13E8B8; // 实际 exe MainLoop 里对 GM80_RunFrame 的唯一调用点
    constexpr std::uint32_t RVA_RunFrame               = 0x13E53C; // GM80_RunFrame
    constexpr std::uint32_t RVA_RunFrameResume         = 0x13E8BD; // 原调用点的下一条指令
    constexpr std::uint32_t RVA_MicrosecondsNow        = 0x09A5C0; // GM80_MicrosecondsNow
    constexpr std::uint32_t RVA_action_sleep           = 0x09A64C; // INNER_action_sleep
    constexpr std::uint32_t RVA_MessagePump            = 0x070E84; // GM80_MessagePump
    constexpr std::uint32_t RVA_StatusPtr              = 0x18F604; // dword：游戏状态指针的地址
    constexpr std::uint32_t RVA_MessagePumpObjPtr      = 0x18F944; // dword：消息泵对象的指针槽地址
    constexpr std::uint32_t RVA_Synchronization        = 0x18D3A0; // byte：D3D_PresentFrame 读的垂直同步开关（非 0 则 Present 前调 INNER_screen_wait_vsync）

    // ---- 精灵资源内部结构（帧区间复制，见 SpriteTools.cpp） ----
    // runner 的 sprite_duplicate 流程：扩两个并行数组、命名槽位、Delphi 构造精灵对象，
    // 再由 GM80_SpriteAssign 搬标量与逐帧数据，最后把帧推上纹理页。
    // 帧区间复制是同一流程，只把整份 Assign 换成区间循环。
    // 字段布局经 GMAPI 的 GMSPRITE_NEW/GMSPRITESTORAGE 与 GM80_SpriteAssign 反汇编双向核对。
    constexpr std::uint32_t RVA_SpriteStorage        = 0x18D3D4; // GMSPRITESTORAGE {sprites; names; arraySize}（= GMAPI GM80_ADDRESS_STORAGE_SPRITES）
    constexpr std::uint32_t RVA_gm_array_grow        = 0x006F20; // (eax=&数组变量, edx=info, ecx=1, 栈=newCount)
    constexpr std::uint32_t RVA_SpriteNamePrep       = 0x00A8F4; // (eax=下标, edx=&outInt)；outInt 供 NameAssign 的 ecx
    constexpr std::uint32_t RVA_SpriteNameAssign     = 0x005C44; // (eax=&AnsiString 变量, edx=AnsiString 字面量, ecx=NamePrep 的输出)
    constexpr std::uint32_t RVA_SpriteReleaseFields  = 0x00A5E08; // (eax=sprite) 释放既有数组；新对象上无操作
    constexpr std::uint32_t RVA_SpriteObjCreate      = 0x00A5D98; // Delphi 构造：(eax=VMT, dl=1) → eax=新精灵对象
    constexpr std::uint32_t RVA_SpriteFrameDuplicate = 0x0088108; // (eax=帧 VMT, dl=1, ecx=srcFrame) → eax=新帧
    constexpr std::uint32_t RVA_SpriteMaskDuplicate  = 0x00899D8; // (eax=掩码 VMT, dl=1, ecx=srcMask) → eax=新掩码
    constexpr std::uint32_t RVA_SpriteUploadTextures = 0x00A599C; // (eax=sprite) 把所有帧打包进纹理页并填 textureIds
    constexpr std::uint32_t RVA_LitNewsprite         = 0x00A68F8; // "__newsprite" 字面量（runner 自己的复制名）
    // 类 VMT 与各数组描述符，调用时再解引用：
    constexpr std::uint32_t RVA_SpriteClassVMT = 0x00A4A3C;
    constexpr std::uint32_t RVA_FrameClassVMT  = 0x0087FA0;
    constexpr std::uint32_t RVA_MaskClassVMT   = 0x00898F0;
    constexpr std::uint32_t RVA_FrameArrayInfo = 0x00A49C4;
    constexpr std::uint32_t RVA_MaskArrayInfo  = 0x00A49EC;
    constexpr std::uint32_t RVA_SpriteArrInfo  = 0x00A6164;
    constexpr std::uint32_t RVA_NameArrInfo    = 0x00A6188;

    // ---- 房间图块绘制合批（见 DrawBatch.cpp） ----
    // GM80_RoomDraw 的图块、粒子、实例与循环尾切换点；图块在 INNER_draw_background_part 内
    // 经 sub_4A3D84 调 DrawImage，连续图块可在该调用点截获攒批，切换点先冲刷保序。
    constexpr std::uint32_t RVA_DrawBatch_TileCall          = 0x0BF48D; // call INNER_draw_background_part
    constexpr std::uint32_t RVA_DrawBatch_ParticleDepthCall = 0x0BF1BB; // 粒子绘制前 call INNER_d3d_set_depth
    constexpr std::uint32_t RVA_DrawBatch_InstanceDepthCall = 0x0BF4C7; // 实例绘制前 call INNER_d3d_set_depth
    constexpr std::uint32_t RVA_DrawBatch_LoopEndDepthCall  = 0x0BF5EF; // 循环后 call INNER_d3d_set_depth
    constexpr std::uint32_t RVA_InnerDrawBackgroundPart     = 0x00A7804;
    constexpr std::uint32_t RVA_InnerD3dSetDepth            = 0x009E774;
    constexpr std::uint32_t RVA_DrawImage                   = 0x00A360C;
    constexpr std::uint32_t RVA_DrawImageCall               = 0x00A3EFF; // sub_4A3D84 内 call DrawImage
    constexpr std::uint32_t RVA_DrawImageFvfSetSite         = 0x00A372A; // GMDirectX9 改写的 FVF 设置调用点
    constexpr std::uint32_t RVA_RoomDrawResumeAfterTile     = 0x0BF492; // 图块调用之后的下一条指令
    constexpr std::uint32_t RVA_CurrentObjectDepthPtr       = 0x018F904; // dword：指向当前深度的 double

    // ---- RValue 槽操作快路径（见 FastSlot.cpp） ----
    // GM8 每次 GML 调用都会用通用表驱动助手初始化、拷贝、清理 16 个 24B RValue 实参槽。
    // 下列调用点的类型固定是 RValue，可换成专用实现；类型描述符或槽数不符时回退原函数。
    constexpr std::uint32_t RVA_SlotInit            = 0x006448; // sub_406448：初始化 RValue 数组
    constexpr std::uint32_t RVA_SlotCopyRValue      = 0x00674C; // GM80_StructCopyByTable：表驱动结构拷贝
    constexpr std::uint32_t RVA_SlotFinalizeOne     = 0x0064E8; // sub_4064E8：清理单个 RValue
    constexpr std::uint32_t RVA_SlotFinalizeMany    = 0x006534; // sub_406534：清理 RValue 数组
    constexpr std::uint32_t RVA_RValueTypePtr       = 0x1436F0; // dword：指向 RValue 类型描述符
    constexpr std::uint32_t RVA_StrSlotSet          = 0x005988; // GM80_LStrArrSlotSet：eax=槽地址、edx=新串
    constexpr std::uint32_t RVA_CallOp_InitSlots        = 0x127015; // call sub_406448
    constexpr std::uint32_t RVA_CallOp_CopyResult       = 0x1271F4; // call GM80_StructCopyByTable
    constexpr std::uint32_t RVA_CallOp_FinalizeResult   = 0x127212; // call sub_4064E8
    constexpr std::uint32_t RVA_CallOp_FinalizeSlots    = 0x127228; // call sub_406534
    constexpr std::uint32_t RVA_ScriptWrap_InitSlots    = 0x129133; // call sub_406448
    constexpr std::uint32_t RVA_ScriptWrap_CopyBackup   = 0x1291A2; // call GM80_StructCopyByTable
    constexpr std::uint32_t RVA_ScriptWrap_CopyArgs     = 0x1291CC; // call GM80_StructCopyByTable
    constexpr std::uint32_t RVA_ScriptWrap_CopyRestore  = 0x1292A1; // call GM80_StructCopyByTable
    constexpr std::uint32_t RVA_ScriptWrap_FinalizeSlots = 0x1292D8; // call sub_406534

    // 游戏 exe 的运行期基址（未重定位时 0x400000）。
    std::uint8_t* base();

    // 从共享 RWX 池分配 thunk 空间（16 字节对齐）；池满返回 nullptr。
    std::uint8_t* AllocThunk(std::size_t size);

    // rel32 是否落在可编码范围内。
    bool Rel32Fits(std::intptr_t rel);

    // 诊断日志：写一行带时间戳的文本到 DLL 旁的 fileName；Release 为空操作，
    // IDE 的 gm_ttt_* 临时目录与只读目录回退 %TEMP%。
    void LogLine(const char* fileName, const char* msg);

    // 内联钩：目标处写 5 字节 rel32 jmp，另建 thunk 重放搬移后的 9 字节序言再跳回 target+9。
    class InlineHook
    {
    public:
        bool install(std::uint32_t rva, void* detourFn);
        void uninstall();
        bool installed() const
        {
            return thunk_ != nullptr;
        }

        // 按原 ABI 执行原函数时调这个地址。
        void* target() const
        {
            return thunk_;
        }

    private:
        static constexpr std::size_t kPrologueLen = 9;

        std::uint8_t* target_ = nullptr;
        std::uint8_t* thunk_ = nullptr;
        unsigned char orig_[kPrologueLen] = {};
    };

    // 打一个小字节补丁。
    bool patchBytes(std::uint32_t rva, const unsigned char* repl, std::size_t len);

} // namespace gm80hook

// 精灵帧区间复制：照 runner 的 sprite_duplicate 流程，只复制指定区间的帧与碰撞掩码，
// 标量字段原样搬，新精灵交给 runner 自己的上传器。所有 runner 调用按已验证的调用点寄存器形态重放。
#include "Main.h"
#include "RunnerHook.h"

namespace
{

    std::uint8_t* g_runnerBase = nullptr;

    std::uint8_t* RunnerBase()
    {
        if (g_runnerBase == nullptr)
            g_runnerBase = gm80hook::base();
        return g_runnerBase;
    }

    // (eax=&数组变量, edx=info, ecx=1, newCount 压栈)
    void ArrayGrow(void* arrayFieldAddr, const void* info, int newCount)
    {
        const void* fn = g_runnerBase + gm80hook::RVA_gm_array_grow;
        __asm
        {
            push newCount
            mov eax, arrayFieldAddr
            mov ecx, 1
            mov edx, info
            call fn
            add esp, 4
        }
    }

    const void* LoadPtr(std::uint32_t rva)
    {
        return *reinterpret_cast<void* const*>(g_runnerBase + rva);
    }

    // Delphi 构造：(eax=类 VMT, dl=1) → eax=新精灵对象
    void* SpriteObjCreate()
    {
        const void* vmt = LoadPtr(gm80hook::RVA_SpriteClassVMT);
        const void* fn = g_runnerBase + gm80hook::RVA_SpriteObjCreate;
        void* result;
        __asm
        {
            mov eax, vmt
            mov dl, 1
            call fn
            mov result, eax
        }
        return result;
    }

    // (eax=frame VMT, dl=1, ecx=srcFrame) -> eax=new frame
    void* FrameDuplicate(const void* srcFrame)
    {
        const void* vmt = LoadPtr(gm80hook::RVA_FrameClassVMT);
        const void* fn = g_runnerBase + gm80hook::RVA_SpriteFrameDuplicate;
        void* result;
        __asm
        {
            mov ecx, srcFrame
            mov eax, vmt
            mov dl, 1
            call fn
            mov result, eax
        }
        return result;
    }

    // (eax=mask VMT, dl=1, ecx=srcMask) -> eax=new mask
    void* MaskDuplicate(const void* srcMask)
    {
        const void* vmt = LoadPtr(gm80hook::RVA_MaskClassVMT);
        const void* fn = g_runnerBase + gm80hook::RVA_SpriteMaskDuplicate;
        void* result;
        __asm
        {
            mov ecx, srcMask
            mov eax, vmt
            mov dl, 1
            call fn
            mov result, eax
        }
        return result;
    }

    // (eax=sprite)
    void UploadTextures(void* sprite)
    {
        const void* fn = g_runnerBase + gm80hook::RVA_SpriteUploadTextures;
        __asm
        {
            mov eax, sprite
            call fn
        }
    }

    // (eax=sprite)
    void ReleaseFields(void* sprite)
    {
        const void* fn = g_runnerBase + gm80hook::RVA_SpriteReleaseFields;
        __asm
        {
            mov eax, sprite
            call fn
        }
    }

    // 用 runner 的 "__newsprite" 字面量给槽位命名：
    // (eax=下标, edx=&token) → token，再 (eax=&名字变量, edx=字面量, ecx=token)
    void NameAssign(void* nameVarAddr, int index)
    {
        const void* prep = g_runnerBase + gm80hook::RVA_SpriteNamePrep;
        const void* assign = g_runnerBase + gm80hook::RVA_SpriteNameAssign;
        const void* lit = g_runnerBase + gm80hook::RVA_LitNewsprite;
        int token = 0;
        __asm
        {
            mov eax, index
            lea edx, token
            call prep
            mov ecx, token
            mov eax, nameVarAddr
            mov edx, lit
            call assign
        }
    }

} // namespace

// 把精灵的 [first, first+count) 帧复制成新精灵：原点、包围盒、独立掩码标志原样搬，
// 纹理页由 runner 的上传器分配。源或区间非法时返回 noone。
expReal SpriteDuplicateFrames(GMReal spriteId, GMReal first, GMReal count)
{
    RunnerBase();

    auto* storage = reinterpret_cast<gm::PGMSPRITESTORAGE>(g_runnerBase +
        gm80hook::RVA_SpriteStorage);

    int src = static_cast<int>(spriteId);
    if (src < 0 || src >= storage->arraySize || storage->sprites[src] == nullptr)
        return -1.0;

    gm::PGMSPRITE source = storage->sprites[src];
    int sourceCount = source->structNew.subimageCount;

    int start = static_cast<int>(first);
    if (start < 0)
        start = 0;
    int frames = static_cast<int>(count);
    if (frames > sourceCount - start)
        frames = sourceCount - start;
    if (frames <= 0)
        return -1.0;

    // 先建成对象再动存储，创建失败不留下空洞槽位
    gm::PGMSPRITE dup = static_cast<gm::PGMSPRITE>(SpriteObjCreate());
    if (dup == nullptr)
        return -1.0;

    int newIndex = storage->arraySize;
    storage->arraySize = newIndex + 1;
    ArrayGrow(&storage->sprites, LoadPtr(gm80hook::RVA_SpriteArrInfo), storage->arraySize);
    ArrayGrow(&storage->names, LoadPtr(gm80hook::RVA_NameArrInfo), storage->arraySize);
    NameAssign(&storage->names[newIndex], newIndex);
    storage->sprites[newIndex] = dup;

    ReleaseFields(dup);

    // GM80_SpriteAssign 的子集：标量原样搬，逐帧数据只搬选中区间。
    dup->structNew.originX = source->structNew.originX;
    dup->structNew.originY = source->structNew.originY;
    dup->structNew.bboxLeft = source->structNew.bboxLeft;
    dup->structNew.bboxTop = source->structNew.bboxTop;
    dup->structNew.bboxRight = source->structNew.bboxRight;
    dup->structNew.bboxBottom = source->structNew.bboxBottom;
    dup->structNew.seperateMasks = source->structNew.seperateMasks;
    dup->structNew.subimageCount = frames;

    ArrayGrow(&dup->structNew.bitmaps, LoadPtr(gm80hook::RVA_FrameArrayInfo), frames);
    for (int i = 0; i < frames; ++i)
        dup->structNew.bitmaps[i] = static_cast<gm::PGMBITMAP>(
            FrameDuplicate(source->structNew.bitmaps[start + i]));

    void** dupMasks;
    if (dup->structNew.seperateMasks)
    {
        ArrayGrow(&dup->structNew.masks, LoadPtr(gm80hook::RVA_MaskArrayInfo), frames);
        dupMasks = static_cast<void**>(dup->structNew.masks);
        for (int i = 0; i < frames; ++i)
            dupMasks[i] = MaskDuplicate(static_cast<void**>(source->structNew.masks)[start + i]);
    }
    else
    {
        ArrayGrow(&dup->structNew.masks, LoadPtr(gm80hook::RVA_MaskArrayInfo), 1);
        dupMasks = static_cast<void**>(dup->structNew.masks);
        dupMasks[0] = MaskDuplicate(static_cast<void**>(source->structNew.masks)[0]);
    }

    UploadTextures(dup);

    return static_cast<double>(newIndex);
}

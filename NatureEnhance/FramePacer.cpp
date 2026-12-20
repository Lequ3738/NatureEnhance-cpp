#include "FramePacer.h"

#include "Gmapi.h"
#include "RunnerHook.h"

#include <cstdint>
#include <cstring>
#include <windows.h>

// 固定 60Hz 逻辑调度：按微秒网格推进逻辑步，渲染放在 RunFrame 外执行。

// 内联汇编只能按 C 链接名取符号。
extern "C" void* g_pacerRunFrame = nullptr;
extern "C" void* g_pacerResume = nullptr;
extern "C" void* g_pacerDispatch = nullptr;

// 按保存的入口 ECX 调用 RunFrame：它是 Delphi register 调用，ECX 由调用点原样带入。
extern "C" __declspec(naked) void pacer_call_run_frame(std::uint32_t /*ecxValue*/)
{
    __asm
    {
        mov ecx, dword ptr [esp + 4]
        call dword ptr [g_pacerRunFrame]
        ret
    }
}

// 主循环调用点跳板：保存并还原全部寄存器，再回到原调用下一条。
extern "C" __declspec(naked) void pacer_detour_entry()
{
    __asm
    {
        pushfd
        pushad
        push esp
        call dword ptr [g_pacerDispatch]
        add esp, 4
        popad
        popfd
        jmp dword ptr [g_pacerResume]
    }
}

namespace pacer
{

    // 保存区；ebp 是 MainLoop 帧指针，用于改写外层 frameBase。
    struct SavedRegs
    {
        std::uint32_t edi;
        std::uint32_t esi;
        std::uint32_t ebp;
        std::uint32_t esp;
        std::uint32_t ebx;
        std::uint32_t edx;
        std::uint32_t ecx;
        std::uint32_t eax;
        std::uint32_t eflags;
    };

    using NowFn = std::int64_t(__cdecl*)(void);
    using SleepFn = void(__stdcall*)(std::int64_t);

    bool g_installed = false;
    bool g_bound = false;
    bool g_active = false;
    bool g_gridInit = false;
    bool g_renderAllowed = true;

    int g_boundId = -1;
    int g_scriptIndex = -1;

    std::int64_t g_next = 0;
    std::int64_t g_busyUs = 0;
    std::uint64_t g_renderCount = 0;
    double g_renderFps = 0.0;

    // 分桶锁存：interval > 0 时按 intervalSeconds 桶累计、跨桶时锁存 fps。
    double g_fpsIntervalSec = 1.0;
    std::int64_t g_fpsBucketStart = -1;
    int g_fpsBucketCount = 0;
    double g_fpsLatched = 0.0;

    unsigned char g_origCall[5] = {};

    NowFn g_now = nullptr;
    SleepFn g_sleep = nullptr;

    constexpr int kRenderStampCap = 256;
    std::int64_t g_renderStamps[kRenderStampCap] = {};
    int g_renderStampHead = 0;
    int g_renderStampCount = 0;

    static void resetStats()
    {
        g_busyUs = 0;
        g_renderCount = 0;
        g_renderFps = 0.0;
        g_fpsBucketStart = -1;
        g_fpsBucketCount = 0;
        g_fpsLatched = 0.0;
        for (int i = 0; i < kRenderStampCap; ++i)
            g_renderStamps[i] = 0;
        g_renderStampHead = 0;
        g_renderStampCount = 0;
    }

    // 跨桶检查：满 intervalSeconds 时把上一桶计数换算成 fps 锁存并开始下一桶。
    static void advanceFpsBucket(std::int64_t nowUs)
    {
        if (g_fpsIntervalSec <= 0.0)
            return;
        if (g_fpsBucketStart < 0)
        {
            g_fpsBucketStart = nowUs;
            g_fpsBucketCount = 0;
            return;
        }
        const std::int64_t intervalUs =
            static_cast<std::int64_t>(g_fpsIntervalSec * 1000000.0);
        if (intervalUs <= 0)
            return;
        const std::int64_t elapsedUs = nowUs - g_fpsBucketStart;
        if (elapsedUs < intervalUs)
            return;

        g_fpsLatched = static_cast<double>(g_fpsBucketCount) * 1000000.0 /
            static_cast<double>(elapsedUs);
        g_fpsBucketStart = nowUs;
        g_fpsBucketCount = 0;
    }

    static void noteRenderAllowed(std::int64_t nowUs)
    {
        ++g_renderCount;
        g_renderStamps[g_renderStampHead] = nowUs;
        g_renderStampHead = (g_renderStampHead + 1) % kRenderStampCap;
        if (g_renderStampCount < kRenderStampCap)
            ++g_renderStampCount;

        const std::int64_t windowStart = nowUs - 1000000;
        int inWindow = 0;
        for (int i = 0; i < g_renderStampCount; ++i)
        {
            if (g_renderStamps[i] > windowStart)
                ++inWindow;
        }
        g_renderFps = static_cast<double>(inWindow);

        if (g_fpsIntervalSec > 0.0)
        {
            advanceFpsBucket(nowUs);
            ++g_fpsBucketCount;
        }
    }

    // intervalSeconds > 0：按周期桶锁存（桶内不更新）；<= 0：实时返回最近 1 秒滑动值。
    static double queryRenderFps(double intervalSeconds)
    {
        if (intervalSeconds > 0.0)
        {
            if (g_installed && g_now)
                advanceFpsBucket(g_now());
            return g_fpsLatched;
        }
        return g_renderFps;
    }

    static void* currentRoom()
    {
        auto roomSlot = reinterpret_cast<void* volatile*>(gm80hook::base() +
            gm80hook::RVA_CurRoomPtr);
        if (!roomSlot)
            return nullptr;
        void* roomPtrAddr = *roomSlot;
        if (!roomPtrAddr)
            return nullptr;
        return *reinterpret_cast<void* volatile*>(roomPtrAddr);
    }

    static std::int64_t currentPeriodUs()
    {
        void* room = currentRoom();
        int speed = 60;
        if (room)
            speed = *reinterpret_cast<const int*>(static_cast<const std::uint8_t*>(room) + 8);
        if (speed < 1)
            speed = 1;
        return 1000000 / speed;
    }

    static int readStatus()
    {
        auto slot = reinterpret_cast<void* volatile*>(gm80hook::base() +
            gm80hook::RVA_StatusPtr);
        void* holder = *slot;
        if (!holder)
            return -1;
        return *reinterpret_cast<int volatile*>(holder);
    }

    static void writeOuterFrameBase(std::uint32_t mainEbp, std::int64_t value)
    {
        if (!mainEbp)
            return;
        *reinterpret_cast<volatile std::int64_t*>(static_cast<std::uintptr_t>(mainEbp) - 8) =
            value;
    }

    static gm::PGMINSTANCE resolveInstance(int id)
    {
        if (!gmapi || id < 0 || !currentRoom())
            return nullptr;
        gm::PGMINSTANCE inst = gmapi->GetInstancePtr(id);
        if (!inst || inst->destroyed)
            return nullptr;
        return inst;
    }

    static int findScriptIndex(const char* target)
    {
        if (!target)
            return -1;

        const int count = *reinterpret_cast<int volatile*>(gm80hook::base() +
            gm80hook::RVA_ScriptCount);
        if (count <= 0)
            return -1;

        auto namesSlot = reinterpret_cast<std::uintptr_t volatile*>(
            gm80hook::base() + gm80hook::RVA_ScriptNameArray);
        const std::uintptr_t names = *namesSlot;
        if (!names)
            return -1;

        __try
        {
            for (int i = 0; i < count; ++i)
            {
                const char* name = *reinterpret_cast<const char* const volatile*>(
                    names + static_cast<std::uintptr_t>(i) * 4);
                if (name && std::strcmp(name, target) == 0)
                    return i;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return -1;
        }
        return -1;
    }

    static void invokeRenderScript(gm::PGMINSTANCE inst)
    {
        if (!gmapi || !inst || g_scriptIndex < 0)
            return;

        gm::PGMINSTANCE oldSelf = gmapi->GetCurrentInstancePtr();
        gm::PGMINSTANCE oldOther = gmapi->GetOtherInstancePtr();
        gmapi->SetCurrentInstance(inst);
        gmapi->SetOtherInstance(inst);

        gm::CGMVariable ret = gm::script_execute(g_scriptIndex, nullptr, 0);
        (void)ret;

        gmapi->SetCurrentInstance(oldSelf);
        gmapi->SetOtherInstance(oldOther);
    }

    static void __cdecl pacerDispatch(void* regsRaw)
    {
        SavedRegs* regs = static_cast<SavedRegs*>(regsRaw);

        if (!g_installed)
        {
            pacer_call_run_frame(regs->ecx);
            return;
        }

        gm::PGMINSTANCE inst = g_bound ? resolveInstance(g_boundId) : nullptr;
        if (!g_bound || g_scriptIndex < 0 || !gmapi || !inst)
        {
            g_active = false;
            g_renderAllowed = true;
            pacer_call_run_frame(regs->ecx);
            return;
        }

        g_active = true;
        const std::int64_t period = currentPeriodUs();
        const std::int64_t t0 = g_now();

        if (!g_gridInit)
        {
            g_next = t0;
            g_gridInit = true;
        }

        std::int64_t due = 0;
        if (t0 >= g_next)
            due = (t0 - g_next) / period + 1;
        if (due > 2)
        {
            g_next = t0 - 2 * period;
            due = 2;
        }

        const bool renderAllowed = (due == 1);
        g_renderAllowed = renderAllowed;

        int steps = 0;
        while (steps < due && steps < 2)
        {
            g_renderAllowed = renderAllowed;
            pacer_call_run_frame(regs->ecx);
            ++steps;
            g_next += period;

            if (readStatus() != -1)
            {
                // 状态变化由外层主循环分派，本轮不再补步、渲染或睡眠。
                g_gridInit = false;
                const std::int64_t nowUs = g_now();
                writeOuterFrameBase(regs->ebp, nowUs - period);
                return;
            }
        }

        const int status = readStatus();
        if (status != -1)
        {
            // 状态变化由外层主循环分派，本轮不再渲染或睡眠。
            g_gridInit = false;
            const std::int64_t nowUs = g_now();
            writeOuterFrameBase(regs->ebp, nowUs - period);
            return;
        }

        if (renderAllowed && steps == 1)
        {
            gm::PGMINSTANCE renderInst = resolveInstance(g_boundId);
            if (renderInst)
            {
                g_renderAllowed = renderAllowed;
                invokeRenderScript(renderInst);
            }
        }

        const std::int64_t afterRender = g_now();
        std::int64_t busy = afterRender - t0;
        if (busy < 0)
            busy = 0;
        g_busyUs = busy;
        if (renderAllowed)
            noteRenderAllowed(afterRender);

        const std::int64_t t2 = g_now();
        if (t2 < g_next)
            g_sleep(g_next - t2);
        else
            g_sleep(1);

        const std::int64_t nowOuter = g_now();
        writeOuterFrameBase(regs->ebp, nowOuter - period);
    }

    bool Install()
    {
        if (g_installed)
            return true;

        std::uint8_t* const moduleBase = gm80hook::base();
        if (!moduleBase)
            return false;

        std::uint8_t* const callSite = moduleBase + gm80hook::RVA_MainLoopRunFrameCall;
        static const unsigned char kExpectedCall[5] = {0xE8, 0x7F, 0xFC, 0xFF, 0xFF};
        if (std::memcmp(callSite, kExpectedCall, 5) != 0)
        {
            gm80hook::LogLine("framepacer.log", "call site signature mismatch, disabled.");
            return false;
        }

        std::int32_t callRel = 0;
        std::memcpy(&callRel, callSite + 1, 4);
        std::uint8_t* const callTarget = callSite + 5 + callRel;
        if (callTarget != moduleBase + gm80hook::RVA_RunFrame)
        {
            gm80hook::LogLine("framepacer.log", "call target mismatch, disabled.");
            return false;
        }

        static const unsigned char kExpectedRunFrame[5] = {0x53, 0x56, 0x57, 0x55, 0x51};
        if (std::memcmp(moduleBase + gm80hook::RVA_RunFrame, kExpectedRunFrame, 5) != 0)
        {
            gm80hook::LogLine("framepacer.log", "RunFrame signature mismatch, disabled.");
            return false;
        }

        const std::intptr_t detourRel =
            reinterpret_cast<std::intptr_t>(&pacer_detour_entry) -
            reinterpret_cast<std::intptr_t>(callSite + 5);
        if (!gm80hook::Rel32Fits(detourRel))
        {
            gm80hook::LogLine("framepacer.log", "detour out of rel32 range, disabled.");
            return false;
        }

        std::memcpy(g_origCall, callSite, 5);

        g_pacerRunFrame = moduleBase + gm80hook::RVA_RunFrame;
        g_pacerResume = moduleBase + gm80hook::RVA_RunFrameResume;
        g_pacerDispatch = reinterpret_cast<void*>(&pacerDispatch);
        g_now = reinterpret_cast<NowFn>(moduleBase + gm80hook::RVA_MicrosecondsNow);
        g_sleep = reinterpret_cast<SleepFn>(moduleBase + gm80hook::RVA_action_sleep);

        DWORD oldProtect = 0;
        if (!VirtualProtect(callSite, 5, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;

        callSite[0] = 0xE9;
        const std::int32_t rel32 = static_cast<std::int32_t>(detourRel);
        std::memcpy(callSite + 1, &rel32, 4);
        VirtualProtect(callSite, 5, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), callSite, 5);

        g_bound = false;
        g_active = false;
        g_boundId = -1;
        g_scriptIndex = -1;
        g_gridInit = false;
        g_next = 0;
        g_renderAllowed = true;
        resetStats();

        g_installed = true;
        gm80hook::LogLine("framepacer.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_installed)
            return;

        std::uint8_t* const callSite = gm80hook::base() + gm80hook::RVA_MainLoopRunFrameCall;
        DWORD oldProtect = 0;
        if (VirtualProtect(callSite, 5, PAGE_EXECUTE_READWRITE, &oldProtect))
        {
            std::memcpy(callSite, g_origCall, 5);
            VirtualProtect(callSite, 5, oldProtect, &oldProtect);
            FlushInstructionCache(GetCurrentProcess(), callSite, 5);
        }

        g_installed = false;
        g_bound = false;
        g_active = false;
        g_boundId = -1;
        g_scriptIndex = -1;
        g_gridInit = false;
        g_now = nullptr;
        g_sleep = nullptr;
        g_pacerRunFrame = nullptr;
        g_pacerResume = nullptr;
        g_pacerDispatch = nullptr;
        gm80hook::LogLine("framepacer.log", "uninstalled.");
    }

    bool ready()
    {
        return g_installed && g_bound && g_scriptIndex >= 0 && g_active;
    }

    double bindInstance(double instanceId)
    {
        if (!g_installed || !gmapi)
            return 0.0;

        const int id = static_cast<int>(instanceId);
        gm::PGMINSTANCE inst = resolveInstance(id);
        int scriptIndex = findScriptIndex("scrRenderFrame");
        if (!inst || scriptIndex < 0)
        {
            g_bound = false;
            g_active = false;
            g_boundId = -1;
            g_scriptIndex = -1;
            g_gridInit = false;
            return 0.0;
        }

        g_boundId = id;
        g_scriptIndex = scriptIndex;
        g_bound = true;
        g_active = true;
        g_gridInit = false;
        g_renderAllowed = true;
        resetStats();
        return 1.0;
    }

    double setRenderFpsInterval(double intervalSeconds)
    {
        g_fpsIntervalSec = intervalSeconds;
        g_fpsBucketStart = -1;
        g_fpsBucketCount = 0;
        g_fpsLatched = 0.0;
        return 1.0;
    }

} // namespace pacer

extern "C" __declspec(dllexport) double __cdecl PacerActive()
{
    return pacer::ready() ? 1.0 : 0.0;
}

extern "C" __declspec(dllexport) double __cdecl PacerRenderAllowed()
{
    if (!pacer::ready())
        return 1.0;
    return pacer::g_renderAllowed ? 1.0 : 0.0;
}

extern "C" __declspec(dllexport) double __cdecl PacerBusyUs()
{
    if (!pacer::ready())
        return 0.0;
    return static_cast<double>(pacer::g_busyUs);
}

extern "C" __declspec(dllexport) double __cdecl PacerRenderFps(double intervalSeconds)
{
    if (!pacer::ready())
        return 0.0;
    if (intervalSeconds > 0.0 && intervalSeconds != pacer::g_fpsIntervalSec)
        pacer::setRenderFpsInterval(intervalSeconds);
    return pacer::queryRenderFps(intervalSeconds);
}

extern "C" __declspec(dllexport) double __cdecl PacerBind(double instanceId)
{
    return pacer::bindInstance(instanceId);
}

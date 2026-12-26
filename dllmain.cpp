// dllmain.cpp : 定义 DLL 应用程序的入口点。
#include "pch.h"
#include "Gmapi.h"
#include "NatureEnhance/Runner/ArgCount.h"
#include "NatureEnhance/Util/DefaultArray.h"
#include "NatureEnhance/Render/DrawBatch.h"
#include "NatureEnhance/Runner/ErrorTraceback.h"
#include "NatureEnhance/Runner/FastSlot.h"
#include "NatureEnhance/Runner/FrameSortGuard.h"
#include "NatureEnhance/Runner/FramePacer.h"
#include "NatureEnhance/Text/StringFast.h"
#include "NatureEnhance/Runner/VarResolver.h"

gm::CGMAPI* gmapi = nullptr;

BOOL APIENTRY DllMain( HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    switch (ul_reason_for_call)
    {
        case DLL_PROCESS_ATTACH:
        {
            // 应对 vs 内联 sprintf 导致 d3d8.lib 找不到 _sprintf 的问题
            char f__kInline[1];
            sprintf(f__kInline, "");

            DWORD result = 0;
            gmapi = gm::CGMAPI::Create(&result);
            // Check the initialization
            if (result == gm::GMAPI_INITIALIZATION_FAILED)
            {
                MessageBox(NULL, L"Unable to initialize GMAPI.", NULL, MB_SYSTEMMODAL | MB_ICONERROR);
                return FALSE;
            }

            // GM8.0 报错信息增强（签名不匹配的 runner 上自动禁用）
            errtrace::Install();

            // GM8.0 动画段排序守卫（同上）
            framesort::Install();

            // GM8.0 房间图块绘制合批（签名不符时透传）
            drawbatch::Install();

            // GM8.0 RValue 槽操作快路径（签名不符时回退原函数）
            fastslot::Install();

            // GM8.0 脚本实参个数记录（签名不符时停用）
            argcount::Install();

            // GM8.0 固定 60Hz 逻辑调度（签名不符或未绑定时透传）
            pacer::Install();

            // GM8.0 variable_* 名字解析缓存（同上）
            varres::Install();

            // scrDefaultArray 的 C++ 写出层地址解析（仅读校验，无字节改动）
            defaultarray::Install();

            // string() 内建换成跳过区域设置的快路径
            stringfast::Install();
        }
        break;

        case DLL_THREAD_ATTACH:
        case DLL_THREAD_DETACH:
            break;

        case DLL_PROCESS_DETACH:
            // 先还原 runner 的钩子/补丁（安装逆序）：宿主可能在 runner 仍在
            // 执行 GML 时释放本 DLL，残留的 detour 会让之后的调用跳进已释放的映像
            stringfast::Uninstall();
            defaultarray::Uninstall();
            varres::Uninstall();
            pacer::Uninstall();
            argcount::Uninstall();
            fastslot::Uninstall();
            drawbatch::Uninstall();
            framesort::Uninstall();
            errtrace::Uninstall();
            gm::CGMAPI::Destroy();
            break;
    }

    return TRUE;
}


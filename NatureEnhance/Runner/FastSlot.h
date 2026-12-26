#pragma once

namespace fastslot
{

    // RValue 槽操作快路径：把 GM80_CallOpDispatch 与 GM80_ScriptCallWrapper 里的
    // 16 槽初始化、备份/拷贝/恢复与清理换成 24 字节 RValue 专用实现。
    // 签名或类型描述符不符时停用并保持原生路径。
    bool Install();

    // 还原全部调用点。必须在 DLL 释放前执行。
    void Uninstall();

} // namespace fastslot

#pragma once

namespace argcount
{

    // 脚本实参个数查询：在 GM80_ScriptCallWrapper 入口记录活动脚本调用的 argc，
    // 返回时弹出，供 GML 的 argument_count() 查询。
    // 入口序言或返回指令不符时停用并保持原生路径。
    bool Install();

    // 还原入口钩子。必须在 DLL 释放前执行。
    void Uninstall();

} // namespace argcount

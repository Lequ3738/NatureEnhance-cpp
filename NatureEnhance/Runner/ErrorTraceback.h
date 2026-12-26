#pragma once

namespace errtrace
{

    // 报错增强：脚本失败时给 "In script <名字>:" 补调用点行号；内建函数（ds_* 等）
    // 直接报错时补完整脚本链与 "Error in code at line" 块。
    // 签名不符时返回 false 停用，异版本 runner 保持原生行为。
    bool Install();

    // 还原全部被钩/被补丁的 runner 字节。必须在 DLL 代码消失前执行。
    void Uninstall();

} // namespace errtrace

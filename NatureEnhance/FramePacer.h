#pragma once

namespace pacer
{

    // 固定 60Hz 逻辑调度器：接管主循环的 RunFrame 调用点，按微秒网格补步并决定是否渲染。
    // 签名不符或未绑定时透传原调用，渲染继续走动画结束事件。
    bool Install();

    // 还原主循环调用点。必须在 DLL 释放前执行。
    void Uninstall();

} // namespace pacer

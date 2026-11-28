#pragma once

namespace framesort
{

    // 动画段排序守卫：遍历前排一次序，动画段内屏蔽绘制入口的就地 depth 排序，帧末解除。
    // 签名不符时返回 false 停用，异版本 runner 保持原生行为。
    bool Install();

    // 还原被改的调用点。必须在 DLL 释放前执行。
    void Uninstall();

} // namespace framesort

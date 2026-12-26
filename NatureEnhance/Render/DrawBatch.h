#pragma once

namespace drawbatch
{

    // 房间图块绘制合批：只在 GM80_RoomDraw 的图块流中把连续图块 quad 积累进
    // 顶点缓冲，按纹理切换/非图块绘制边界一次性提交。
    // 签名不符、安装失败或设备不满足时透传原绘制路径。
    bool Install();

    // 还原全部钩子。必须在 DLL 释放前执行。
    void Uninstall();

} // namespace drawbatch

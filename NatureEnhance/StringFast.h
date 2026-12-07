#pragma once

// string() 内建的快路径替换。
// 原生实现每次调用都重建一份 Delphi 区域设置对象，字符串参数也要付这笔钱；
// 快路径在 typed 上分档输出，不再触碰区域设置。

namespace stringfast
{

    // 走 GMAPI 的 GMFunctionRegister 换掉 string 的实现。返回 false 表示注册失败。
    bool Install();

    // 换回原生实现。
    void Uninstall();

} // namespace stringfast

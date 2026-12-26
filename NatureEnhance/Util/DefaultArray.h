#pragma once

namespace defaultarray
{

    // 解析 DefaultArray 直写的内层地址并按 GM8.0 签名校验字节；不符时导出停用（返回 0），
    // 不写替代路径。内层只读不改字节，卸载无需还原。
    bool Install();

    void Uninstall();

} // namespace defaultarray

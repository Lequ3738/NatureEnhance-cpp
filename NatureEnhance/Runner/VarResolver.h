#pragma once

namespace varres
{

    // 变量名解析缓存：给 runner 的共享解析器前置字节精确缓存，未命中仍走原函数，
    // id 分配与大小写语义不变。签名不符时返回 false 停用，异版本 runner 保持原生行为。
    bool Install();

    // 还原被钩的 runner 字节。必须在 DLL 代码消失前执行：宿主可能在 runner 仍执行 GML 时释放本 DLL。
    void Uninstall();

} // namespace varres

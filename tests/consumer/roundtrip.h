#pragma once
#include <cstddef>

// 在仿真链路上传 bytes 字节并逐字节校验；返回 0 表示成功。
// 实现在共享库 consumer_shim 里，签名里不出现任何 xport 类型。
int ConsumerRoundtrip(std::size_t bytes);

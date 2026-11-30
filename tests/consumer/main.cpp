#include <cstdio>

#include "roundtrip.h"
#include "xport/types.h"  // 公开头用了 std::span：下游设 C++17 也必须能编过

int main() {
  // 直接用 xport 的类型，确认 include 路径与 C++20 要求是从 xport::xport 传下来的。
  const xport::u8 raw[4] = {1, 2, 3, 4};
  const xport::Bytes view(raw);
  if (view.size() != 4) return 2;

  const int rc = ConsumerRoundtrip(256 * 1024);
  std::printf("consumer roundtrip: %s\n", rc == 0 ? "OK" : "FAIL");
  return rc;
}

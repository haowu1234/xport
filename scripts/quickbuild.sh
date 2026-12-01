#!/usr/bin/env bash
# 一键编译 + 跑测试。自动挑选可用的 C++20 编译器。
#   ./scripts/quickbuild.sh          # 编译全部并跑测试
#   ./scripts/quickbuild.sh --run    # 编译后再跑一遍 demo 与轨迹探针
set -euo pipefail
cd "$(dirname "$0")/.."

CXX="${CXX:-}"
if [ -z "$CXX" ]; then
  if command -v g++ >/dev/null 2>&1; then
    CXX=g++
  elif command -v clang++ >/dev/null 2>&1; then
    CXX=clang++
  elif python -c "import ziglang" >/dev/null 2>&1; then
    CXX="python -m ziglang c++"
  else
    echo "找不到 C++20 编译器。请安装 g++ / clang++ / MSVC，或执行：pip install ziglang"
    exit 1
  fi
fi

echo "编译器: $CXX"
mkdir -p build/traces

SRC="src/batch_io.cpp src/bbr.cpp src/bbr3.cpp src/crc32c.cpp src/cc.cpp src/copa.cpp src/packet.cpp src/poller.cpp src/sim.cpp src/transport.cpp src/udp.cpp src/udp_frame.cpp"

# Windows 上 socket API 在 ws2_32 里，必须显式链接；POSIX 上不需要额外库
EXTRA=""
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) EXTRA="-lws2_32" ;;
  # test_poller 起了 std::thread；glibc 2.34 之前不加 -pthread 会在运行时报错
  Linux*) EXTRA="-pthread" ;;
esac
FLAGS="-std=c++20 -O2 -Iinclude"

# shellcheck disable=SC2086
$CXX $FLAGS $SRC tests/test_main.cpp tests/test_wire.cpp tests/test_cc.cpp tests/test_copa.cpp tests/test_transport.cpp tests/test_batch_io.cpp tests/test_rate_sample.cpp tests/test_bbr.cpp tests/test_bbr3.cpp tests/test_wakeup.cpp tests/test_poller.cpp tests/test_udp_frame.cpp tests/test_zero_copy.cpp tests/test_mtu.cpp -o build/xport_tests $EXTRA
# shellcheck disable=SC2086
$CXX $FLAGS $SRC apps/xport_demo.cpp -o build/xport_demo $EXTRA
# shellcheck disable=SC2086
$CXX $FLAGS $SRC examples/hello_xport.cpp -o build/hello_xport $EXTRA
# shellcheck disable=SC2086
$CXX $FLAGS $SRC apps/xport_bench.cpp -o build/xport_bench $EXTRA
# shellcheck disable=SC2086
$CXX $FLAGS $SRC apps/xport_ccprobe.cpp -o build/xport_ccprobe $EXTRA
$CXX $FLAGS $SRC apps/xport_cpubench.cpp -o build/xport_cpubench $EXTRA
$CXX $FLAGS $SRC apps/xport_udp_bench.cpp -o build/xport_udp_bench $EXTRA
$CXX $FLAGS $SRC apps/xport_ccexp.cpp -o build/xport_ccexp $EXTRA

echo
./build/xport_tests

if [ "${1:-}" = "--run" ]; then
  echo
  ./build/xport_demo --mb 8 --loss 1
  echo
  ./build/xport_ccprobe --scenario cubic --out build/traces/cubic.csv
  ./build/xport_cpubench
fi

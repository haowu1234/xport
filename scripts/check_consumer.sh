#!/usr/bin/env bash
# 以"下游项目"的身份验证 xport 能被当库用（CI 的 consumer job 跑的就是它）：
#   1) FetchContent / add_subdirectory 引入源码树
#   2) cmake --install 到前缀后 find_package(xport CONFIG REQUIRED)
#   3) 同一前缀下用 pkg-config 直接编（有 pkg-config 时）
# 下游工程在 tests/consumer/：自己设 C++17，并把 xport 链进一个 SHARED 库。
#
#   ./scripts/check_consumer.sh            # 产物放在 build-consumer/
#   CMAKE_GENERATOR=Ninja ./scripts/check_consumer.sh
set -euo pipefail
cd "$(dirname "$0")/.."

# Git Bash 上要给 cmake 传 Windows 形式的路径（C:/...）
ROOT="$(pwd -W 2>/dev/null || pwd)"
OUT="$ROOT/build-consumer"
PREFIX="$OUT/prefix"
CFG=Release
rm -rf "$OUT"

step() { printf '\n==> %s\n' "$*"; }

step "1/3 FetchContent（子项目模式）"
cmake -S tests/consumer -B "$OUT/fetchcontent" -DCMAKE_BUILD_TYPE=$CFG \
  -DXPORT_CONSUMER_MODE=fetchcontent -DXPORT_SOURCE_DIR="$ROOT"
cmake --build "$OUT/fetchcontent" --config $CFG --parallel
ctest --test-dir "$OUT/fetchcontent" -C $CFG --output-on-failure

step "2/3 安装 xport 后 find_package"
cmake -S . -B "$OUT/xport" -DCMAKE_BUILD_TYPE=$CFG \
  -DXPORT_BUILD_TESTS=OFF -DXPORT_BUILD_APPS=OFF -DXPORT_BUILD_EXAMPLES=OFF
cmake --build "$OUT/xport" --config $CFG --parallel
cmake --install "$OUT/xport" --config $CFG --prefix "$PREFIX"
cmake -S tests/consumer -B "$OUT/package" -DCMAKE_BUILD_TYPE=$CFG \
  -DXPORT_CONSUMER_MODE=package -DCMAKE_PREFIX_PATH="$PREFIX"
cmake --build "$OUT/package" --config $CFG --parallel
ctest --test-dir "$OUT/package" -C $CFG --output-on-failure

step "3/3 pkg-config"
if command -v pkg-config >/dev/null 2>&1 && [ -z "${MSYSTEM:-}" ]; then
  PKG_CONFIG_PATH="$(dirname "$(find "$PREFIX" -name xport.pc | head -n 1)")"
  export PKG_CONFIG_PATH
  CXX="${CXX:-c++}"
  # pkg-config 不表达"需要 C++20"，由调用方自己加 -std=c++20（见 xport.pc 的 Description）
  # shellcheck disable=SC2046
  $CXX -std=c++20 -O2 $(pkg-config --cflags xport) \
    -Itests/consumer tests/consumer/main.cpp tests/consumer/shim.cpp \
    $(pkg-config --libs xport) -o "$OUT/pkgconfig_app"
  "$OUT/pkgconfig_app"
else
  echo "跳过：没有 pkg-config 或在 Windows 上"
fi

printf '\n全部通过\n'

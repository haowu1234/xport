# 下游集成测试：模拟"别人把 xport 当库用"的两种写法，CI 的 consumer job 会跑它。
#
#   XPORT_CONSUMER_MODE=fetchcontent  FetchContent 指向本地源码树（等价于 add_subdirectory）
#                                     -DXPORT_SOURCE_DIR=<xport 源码根>
#   XPORT_CONSUMER_MODE=package       先 cmake --install 到前缀，再 find_package
#                                     -DCMAKE_PREFIX_PATH=<安装前缀>
#
# 故意设成 C++17：xport 的公开头用了 std::span，C++20 要求必须由 xport::xport
# 自己传给下游，而不是指望下游恰好也开了 C++20。
cmake_minimum_required(VERSION 3.20)
project(xport_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(XPORT_CONSUMER_MODE "fetchcontent" CACHE STRING "fetchcontent | package")

if(XPORT_CONSUMER_MODE STREQUAL "fetchcontent")
  if(NOT XPORT_SOURCE_DIR)
    message(FATAL_ERROR "fetchcontent 模式需要 -DXPORT_SOURCE_DIR=<xport 源码根>")
  endif()
  set(_build_type_before "${CMAKE_BUILD_TYPE}")

  include(FetchContent)
  FetchContent_Declare(xport SOURCE_DIR "${XPORT_SOURCE_DIR}")
  FetchContent_MakeAvailable(xport)

  # 作为子项目时，xport 不应把自己的测试 / 工具 / 示例塞进下游的 ALL，
  # 也不应改写下游的构建类型。
  foreach(t xport_tests xport_demo xport_bench hello_xport)
    if(TARGET ${t})
      message(FATAL_ERROR "子项目模式下不应定义 xport 内部目标 ${t}")
    endif()
  endforeach()
  if(NOT "${CMAKE_BUILD_TYPE}" STREQUAL "${_build_type_before}")
    message(FATAL_ERROR "xport 改写了下游的 CMAKE_BUILD_TYPE："
                        "'${_build_type_before}' -> '${CMAKE_BUILD_TYPE}'")
  endif()
elseif(XPORT_CONSUMER_MODE STREQUAL "package")
  find_package(xport 0.1 CONFIG REQUIRED)
  message(STATUS "found xport ${xport_VERSION} at ${xport_DIR}")
else()
  message(FATAL_ERROR "未知 XPORT_CONSUMER_MODE：${XPORT_CONSUMER_MODE}")
endif()

if(NOT TARGET xport::xport)
  message(FATAL_ERROR "缺少目标 xport::xport")
endif()

if(NOT MSVC)
  set(_consumer_warnings -Wall -Wextra -Wpedantic -Werror)
endif()

# 静态库 xport 链进下游的共享库：在 Linux 上要求 xport 以 -fPIC 编译。
add_library(consumer_shim SHARED shim.cpp)
target_link_libraries(consumer_shim PRIVATE xport::xport)
target_compile_options(consumer_shim PRIVATE ${_consumer_warnings})
set_target_properties(consumer_shim PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

# 可执行文件直接 include xport 头（验证 C++20 与 include 路径的传递），
# 同时调用共享库里的实现（验证共享库能加载、能用）。
add_executable(consumer_app main.cpp)
target_link_libraries(consumer_app PRIVATE xport::xport consumer_shim)
target_compile_options(consumer_app PRIVATE ${_consumer_warnings})

enable_testing()
add_test(NAME consumer_app COMMAND consumer_app)

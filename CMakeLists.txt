cmake_minimum_required(VERSION 3.20)
project(xport VERSION 0.1.0 LANGUAGES CXX)

# 被 add_subdirectory / FetchContent 引入时，xport 只是别人的一个依赖：不该往下游的 ALL 里
# 塞测试和工具，也不该改下游的构建类型。PROJECT_IS_TOP_LEVEL 要 3.21，最低版本是 3.20，
# 所以手动比较。
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(XPORT_IS_TOP_LEVEL ON)
else()
  set(XPORT_IS_TOP_LEVEL OFF)
endif()

option(XPORT_BUILD_TESTS "Build xport unit tests" ${XPORT_IS_TOP_LEVEL})
option(XPORT_BUILD_APPS "Build xport demo/bench/probe tools" ${XPORT_IS_TOP_LEVEL})
option(XPORT_BUILD_EXAMPLES "Build xport examples" ${XPORT_IS_TOP_LEVEL})
option(XPORT_INSTALL "Generate xport install/export rules" ${XPORT_IS_TOP_LEVEL})

if(XPORT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# 只作用于本目录树里的目标（xport 自己、apps、tests）。C++20 的硬性要求由下面的
# target_compile_features 传给下游；这里只是让自家目标用 -std=c++20 而不是 gnu++20。
set(CMAKE_CXX_EXTENSIONS OFF)

# 自家目标的警告选项。PRIVATE：下游不该继承我们的 -Wpedantic。
function(xport_set_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive-)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

add_library(xport STATIC
  src/batch_io.cpp
  src/bbr.cpp
  src/bbr3.cpp
  src/crc32c.cpp
  src/cc.cpp
  src/copa.cpp
  src/packet.cpp
  src/poller.cpp
  src/sim.cpp
  src/transport.cpp
  src/udp.cpp
  src/udp_frame.cpp
)
add_library(xport::xport ALIAS xport)

include(GNUInstallDirs)
target_include_directories(xport PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
# 公开头用了 std::span：C++20 是使用要求，必须 PUBLIC 传给下游。
target_compile_features(xport PUBLIC cxx_std_20)
# 静态库常被链进下游的共享库（Python 扩展、插件）；Linux 上不带 -fPIC 会在链接时报
# R_*_ADR_PREL_PG_HI21 / R_X86_64_32 之类的重定位错误。
set_target_properties(xport PROPERTIES POSITION_INDEPENDENT_CODE ON)
# 头文件注释是 UTF-8 中文。MSVC 在中文代码页（CP936）下读无 BOM 的头文件会按 GBK
# 解码并报 C4819，所以 /utf-8 要传给包含这些头的下游。（推测，尚未在 Windows 上验证）
target_compile_options(xport PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
xport_set_warnings(xport)

# Winsock 不是 libc 的一部分，必须显式链接；POSIX 上 socket 就在 libc 里
if(WIN32)
  target_link_libraries(xport PUBLIC ws2_32)
endif()

# DPDK 后端（原型）。默认关：只有 Linux 能编，且要装好 libdpdk（pkg-config 能找到）。
# 单独成库而不是并进 xport：不开 DPDK 的用户不该被它的编译选项（-march、-include
# rte_config.h）和几十个链接库牵连。
option(XPORT_WITH_DPDK "Build the DPDK backend (Linux + libdpdk via pkg-config)" OFF)
if(XPORT_WITH_DPDK)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "XPORT_WITH_DPDK 只支持 Linux")
  endif()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(DPDK REQUIRED IMPORTED_TARGET libdpdk)
  message(STATUS "xport: DPDK ${DPDK_VERSION}")
  add_library(xport_dpdk STATIC src/dpdk.cpp)
  add_library(xport::dpdk ALIAS xport_dpdk)
  # DPDK 的 include 目录来自 IMPORTED 目标，CMake 默认按 SYSTEM 处理，
  # 所以 -Wpedantic 不会对 DPDK 自己的头文件报警告
  target_link_libraries(xport_dpdk PUBLIC xport PRIVATE PkgConfig::DPDK)
  xport_set_warnings(xport_dpdk)
  # vhost 上的收包中断要读空对端的 kick eventfd（vhost 驱动自己不读，fd 会一直可读），
  # 得调 rte_eth_vhost_get_vid_from_port_id。它在驱动库 librte_net_vhost 里，而 libdpdk.pc
  # 不带驱动库（共享构建里驱动是 EAL 运行时加载的插件），只能单独找。找不到时 vhost 端口
  # 不提供收包中断（rx_wakeup_fd 返回 -1），其它设备不受影响。
  find_library(XPORT_RTE_NET_VHOST rte_net_vhost HINTS ${DPDK_LIBRARY_DIRS})
  if(XPORT_RTE_NET_VHOST)
    target_link_libraries(xport_dpdk PRIVATE ${XPORT_RTE_NET_VHOST})
    target_compile_definitions(xport_dpdk PRIVATE XPORT_DPDK_NET_VHOST=1)
  endif()
endif()

if(XPORT_BUILD_APPS)
  add_subdirectory(apps)
endif()
if(XPORT_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()
if(XPORT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(XPORT_INSTALL)
  include(CMakePackageConfigHelpers)
  set(XPORT_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/xport)

  install(TARGETS xport EXPORT xportTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  )
  # transport.h 把 ranges / send_buffer / rate_sample / sim 等都当成员类型用，
  # 所以整个 include/xport 都是公开头，一个不能少。
  # dpdk.h 不装：DPDK 后端还是原型，xport_dpdk 也不导出。转正时再一起加进来。
  install(DIRECTORY include/xport
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h"
    PATTERN "dpdk.h" EXCLUDE
  )
  install(EXPORT xportTargets
    NAMESPACE xport::
    FILE xportTargets.cmake
    DESTINATION ${XPORT_CMAKE_DIR}
  )

  configure_package_config_file(cmake/xportConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/xportConfig.cmake
    INSTALL_DESTINATION ${XPORT_CMAKE_DIR}
  )
  # 0.x 阶段次版本号之间不承诺兼容：find_package(xport 0.1) 只接受 0.1.*。
  write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/xportConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion
  )
  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/xportConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/xportConfigVersion.cmake
    DESTINATION ${XPORT_CMAKE_DIR}
  )

  # pkg-config：prefix 用相对 .pc 文件所在目录的路径，这样 cmake --install --prefix
  # 换前缀、或整个前缀被挪走后依然正确。
  if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}" OR IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(XPORT_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
    set(XPORT_PC_LIBDIR "${CMAKE_INSTALL_FULL_LIBDIR}")
    set(XPORT_PC_INCLUDEDIR "${CMAKE_INSTALL_FULL_INCLUDEDIR}")
  else()
    file(RELATIVE_PATH _xport_pc_up "/__p/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "/__p")
    string(REGEX REPLACE "/$" "" _xport_pc_up "${_xport_pc_up}")
    set(XPORT_PC_PREFIX "\${pcfiledir}/${_xport_pc_up}")
    set(XPORT_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
    set(XPORT_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
  endif()
  if(WIN32)
    set(XPORT_PC_LIBS_PRIVATE "-lws2_32")
  else()
    set(XPORT_PC_LIBS_PRIVATE "")
  endif()
  configure_file(cmake/xport.pc.in ${CMAKE_CURRENT_BINARY_DIR}/xport.pc @ONLY)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/xport.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
  )
endif()

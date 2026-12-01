add_executable(xport_demo xport_demo.cpp)
target_link_libraries(xport_demo PRIVATE xport)
xport_set_warnings(xport_demo)

add_executable(xport_bench xport_bench.cpp)
target_link_libraries(xport_bench PRIVATE xport)
xport_set_warnings(xport_bench)

add_executable(xport_ccprobe xport_ccprobe.cpp)
target_link_libraries(xport_ccprobe PRIVATE xport)
xport_set_warnings(xport_ccprobe)

add_executable(xport_cpubench xport_cpubench.cpp)
target_link_libraries(xport_cpubench PRIVATE xport)
xport_set_warnings(xport_cpubench)

add_executable(xport_udp_bench xport_udp_bench.cpp)
target_link_libraries(xport_udp_bench PRIVATE xport)
xport_set_warnings(xport_udp_bench)

add_executable(xport_ccexp xport_ccexp.cpp)
target_link_libraries(xport_ccexp PRIVATE xport)
xport_set_warnings(xport_ccexp)

if(XPORT_WITH_DPDK)
  add_executable(xport_dpdk_bench xport_dpdk_bench.cpp)
  target_link_libraries(xport_dpdk_bench PRIVATE xport_dpdk)
  xport_set_warnings(xport_dpdk_bench)
endif()

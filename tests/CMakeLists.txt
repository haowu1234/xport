add_executable(xport_tests
  test_main.cpp
  test_wire.cpp
  test_cc.cpp
  test_copa.cpp
  test_transport.cpp
  test_batch_io.cpp
  test_rate_sample.cpp
  test_bbr.cpp
  test_bbr3.cpp
  test_wakeup.cpp
  test_poller.cpp
  test_udp_frame.cpp
  test_zero_copy.cpp
  test_mtu.cpp
)
# test_poller 里起了一个 std::thread；glibc 2.34 之前不显式链接 pthread 会在运行时报错
find_package(Threads REQUIRED)
target_link_libraries(xport_tests PRIVATE xport Threads::Threads)
xport_set_warnings(xport_tests)
target_include_directories(xport_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME xport_tests COMMAND xport_tests)

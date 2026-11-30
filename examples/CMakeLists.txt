add_executable(hello_xport hello_xport.cpp)
target_link_libraries(hello_xport PRIVATE xport)
xport_set_warnings(hello_xport)

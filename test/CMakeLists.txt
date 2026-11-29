# Integration tests for SDL3_net datagram send/receive.
#
# These tests only need the local loopback interface; they create real
# NET_DatagramSockets and exchange real UDP datagrams between in-process
# "lobby" and "room" sockets, so CTest runs them as a normal executable.

# SDL3_test ships the SDLTest harness the suite is written against.
find_package(SDL3 REQUIRED CONFIG COMPONENTS SDL3)
if(NOT TARGET SDL3::SDL3_test)
    find_package(SDL3_test REQUIRED CONFIG)
endif()

add_executable(test_datagram test_datagram.c)
target_link_libraries(test_datagram PRIVATE
    SDL3_net::${sdl3_net_target_name}
    ${sdl3_target_name}
    SDL3::SDL3_test
)
if("c_std_99" IN_LIST CMAKE_C_COMPILE_FEATURES)
    target_compile_features(test_datagram PRIVATE c_std_99)
endif()
set_property(TARGET test_datagram PROPERTY C_EXTENSIONS FALSE)
sdl_add_warning_options(test_datagram WARNING_AS_ERROR ${SDLNET_WERROR})

add_test(NAME test_datagram COMMAND test_datagram)
set_tests_properties(test_datagram PROPERTIES
    TIMEOUT 60
    LABELS "SDL3_net;integration;datagram"
)

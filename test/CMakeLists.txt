# Integration tests exercising the library over real loopback connections.

add_executable(test_stream_nonblocking test_stream_nonblocking.c)
target_link_libraries(test_stream_nonblocking PRIVATE SDL3_net::${sdl3_net_target_name})
target_link_libraries(test_stream_nonblocking PRIVATE ${sdl3_target_name})
sdl_add_warning_options(test_stream_nonblocking WARNING_AS_ERROR ${SDLNET_WERROR})
sdl_target_link_options_no_undefined(test_stream_nonblocking)

if("c_std_99" IN_LIST CMAKE_C_COMPILE_FEATURES)
    target_compile_features(test_stream_nonblocking PRIVATE c_std_99)
endif()
set_property(TARGET test_stream_nonblocking PROPERTY C_EXTENSIONS FALSE)

add_test(NAME test_stream_nonblocking COMMAND test_stream_nonblocking)

# Integration tests for network waiting and seat reclamation in a two-thread
# game room. Test-only: links against the public SDL3_net API and adds no
# production code to the library.
#
# Configure against an installed SDL3 and a built SDL3_net tree, e.g.:
#   cmake -S tests -B tests/build \
#         -DSDL3_DIR=<SDL3-prefix>/lib/cmake/SDL3 \
#         -DSDL3_net_DIR=<SDL3_net-build>
#   cmake --build tests/build
#   ctest --test-dir tests/build --output-on-failure

cmake_minimum_required(VERSION 3.16)
project(sdl3_net_game_room_tests LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(SDL3 REQUIRED CONFIG)
find_package(SDL3_net REQUIRED CONFIG)

enable_testing()

add_executable(test_game_room_network test_game_room_network.c)
target_link_libraries(test_game_room_network PRIVATE
                      SDL3_net::SDL3_net-shared SDL3::SDL3)
target_compile_options(test_game_room_network PRIVATE -Wall -Wextra)

add_test(NAME game_room_network
         COMMAND test_game_room_network)

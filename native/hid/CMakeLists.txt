# Standalone build of the HID user clients + test (no kern/, cpu/, dynarmic).
#   cmake -S native/hid -B <build> -G Ninja && ninja -C <build> && <build>/hid_test
# The main ios-user build adds hid/{event,queue,hid,register}.cpp itself.
cmake_minimum_required(VERSION 3.20)
project(ios_user_hid LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_library(ios_user_hid STATIC event.cpp queue.cpp hid.cpp)
target_include_directories(ios_user_hid PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_options(ios_user_hid PRIVATE -Wall -Wextra -Wno-unused-parameter)

add_executable(hid_test tests/hid_test.cpp)
target_link_libraries(hid_test PRIVATE ios_user_hid)
target_compile_options(hid_test PRIVATE -Wall -Wno-unused-parameter)

# Standalone build of the display clients + host window + test (no kern/, cpu/, dynarmic).
#   cmake -S native/gfx -B <build> -G Ninja && ninja -C <build> && <build>/gfx_test --headless --png out.png
# The main ios-user build adds gfx/{surface,clcd,coresurface,register}.cpp and host/display.mm itself.
cmake_minimum_required(VERSION 3.20)
project(ios_user_gfx LANGUAGES C CXX OBJC OBJCXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_library(ios_user_gfx STATIC surface.cpp clcd.cpp coresurface.cpp)
target_include_directories(ios_user_gfx PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_options(ios_user_gfx PRIVATE -Wall -Wextra -Wno-unused-parameter)

add_library(ios_user_host STATIC ../host/display.mm)
target_compile_options(ios_user_host PRIVATE -fobjc-arc -Wall)
target_link_libraries(ios_user_host PUBLIC "-framework AppKit" "-framework QuartzCore" "-framework ImageIO"
                      "-framework UniformTypeIdentifiers" "-framework CoreGraphics")

add_executable(gfx_test tests/gfx_test.cpp)
target_link_libraries(gfx_test PRIVATE ios_user_gfx ios_user_host)

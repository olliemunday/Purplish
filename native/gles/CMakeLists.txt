# ios-user OpenGL ES host (standalone). Builds the `ios_user_gles` static library and its test.
#   cmake -S gles -B <build>/gles && cmake --build <build>/gles && <build>/gles/gles_test <out.png>
# The main ios-user build can add_subdirectory(gles) and link ios_user_gles (README "Hook-up").
#
# Hosts:
#   macOS  legacy CGL (OpenGL.framework, GL 2.1), Homebrew glib by default.
#   iOS    OpenGL ES through EAGL (GLES_HOST_EAGL2, vendor/gles-host-eagl2.c.inc): -DCMAKE_SYSTEM_NAME=iOS
#          -DCMAKE_OSX_SYSROOT=iphoneos|iphonesimulator -DCMAKE_OSX_ARCHITECTURES=arm64. Uses mini-glib.
# IOS_USER_GLES_MINIGLIB: compat/miniglib (glib subset over libc + Foundation) instead of glib.
cmake_minimum_required(VERSION 3.20)
project(ios_user_gles C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 20)

if(NOT APPLE)
  message(FATAL_ERROR "gles/ needs macOS (CGL) or iOS (EAGL)")
endif()

set(GLES_IOS OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(GLES_IOS ON)
endif()
option(IOS_USER_GLES_MINIGLIB "Use compat/miniglib instead of glib" ${GLES_IOS})
if(GLES_IOS AND NOT IOS_USER_GLES_MINIGLIB)
  message(FATAL_ERROR "gles/ on iOS needs IOS_USER_GLES_MINIGLIB=ON (no glib for iOS here)")
endif()
if(GLES_IOS OR IOS_USER_GLES_MINIGLIB)
  enable_language(OBJC)
endif()

set(GLES_SOURCES
  vendor/gles-host.c
  vendor/powervr/pvrtc.cpp
  src/gles_entry.c
  src/host.cpp)
if(GLES_IOS)
  list(APPEND GLES_SOURCES src/eagl_ctx.m)
endif()
if(IOS_USER_GLES_MINIGLIB)
  list(APPEND GLES_SOURCES compat/miniglib/miniglib.m)
endif()

add_library(ios_user_gles STATIC ${GLES_SOURCES})
# compat/ shadows the QEMU headers gles-host.c includes; vendor/ holds gles.h, gles-names.h, powervr/.
# compat/miniglib (when on) comes first: its glib.h stands in for glib's.
if(IOS_USER_GLES_MINIGLIB)
  target_include_directories(ios_user_gles PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/compat/miniglib)
endif()
target_include_directories(ios_user_gles PRIVATE compat vendor src)
target_include_directories(ios_user_gles PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(ios_user_gles PRIVATE IOS_USER=1 GL_SILENCE_DEPRECATION=1 GLES_SILENCE_DEPRECATION=1)
if(GLES_IOS)
  target_compile_definitions(ios_user_gles PRIVATE GLES_HOST_EAGL2=1)
endif()
# The vendored renderer is kept as close to upstream as possible: don't warn about its style.
set_source_files_properties(vendor/gles-host.c vendor/powervr/pvrtc.cpp PROPERTIES
  COMPILE_OPTIONS "-w")
set_source_files_properties(src/eagl_ctx.m compat/miniglib/miniglib.m PROPERTIES
  COMPILE_OPTIONS "-fobjc-arc")

if(IOS_USER_GLES_MINIGLIB)
  target_link_libraries(ios_user_gles PUBLIC "-framework Foundation")
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0)
  target_link_libraries(ios_user_gles PUBLIC PkgConfig::GLIB)
endif()
if(GLES_IOS)
  target_link_libraries(ios_user_gles PUBLIC "-framework OpenGLES" "-framework IOSurface")
else()
  find_library(OPENGL_FW OpenGL REQUIRED)
  target_link_libraries(ios_user_gles PUBLIC ${OPENGL_FW})
endif()

option(IOS_USER_GLES_TESTS "Build gles/tests (needs tests/ present)" ON)
if(IOS_USER_GLES_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/gles_test.cpp")
  add_executable(gles_test tests/gles_test.cpp)
  target_link_libraries(gles_test PRIVATE ios_user_gles z)
  target_include_directories(gles_test PRIVATE vendor compat tests)
  set_target_properties(gles_test PROPERTIES MACOSX_BUNDLE OFF)
  # The same self-test without main(), for an app's GL probe (apprt/ios: gles_selftest()).
  add_library(gles_selftest STATIC tests/gles_test.cpp)
  target_compile_definitions(gles_selftest PRIVATE GLES_SELFTEST_NO_MAIN=1)
  target_link_libraries(gles_selftest PRIVATE ios_user_gles)
  target_include_directories(gles_selftest PRIVATE vendor compat tests)
endif()

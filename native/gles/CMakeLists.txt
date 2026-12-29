# ios-user OpenGL ES host (standalone). Builds the `ios_user_gles` static library and its test.
#   cmake -S gles -B <build>/gles && cmake --build <build>/gles && <build>/gles/gles_test <out.png>
# The main ios-user build can add_subdirectory(gles) and link ios_user_gles (README "Hook-up").
#
# Hosts:
#   macOS  legacy CGL (OpenGL.framework, GL 2.1), Homebrew glib by default.
#   iOS    OpenGL ES through EAGL (GLES_HOST_EAGL2, vendor/gles-host-eagl2.c.inc): -DCMAKE_SYSTEM_NAME=iOS
#          -DCMAKE_OSX_SYSROOT=iphoneos|iphonesimulator -DCMAKE_OSX_ARCHITECTURES=arm64. Uses mini-glib.
#   other  EGL + OpenGL ES (Linux, Android): the iOS host's code (GLES_HOST_EAGL2, meaning an ES host) with
#          GLES_HOST_EGL, src/egl_ctx.cpp for eagl_ctx.m, and compat/egl for Apple's header names.
# IOS_USER_GLES_MINIGLIB: compat/miniglib (glib subset over libc; Foundation on Apple) instead of glib.
cmake_minimum_required(VERSION 3.20)
project(ios_user_gles C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 20)

set(GLES_EGL OFF)
if(NOT APPLE)
  set(GLES_EGL ON)
endif()

set(GLES_IOS OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(GLES_IOS ON)
endif()
set(GLES_MINIGLIB_DEFAULT ${GLES_IOS})
if(GLES_EGL)
  set(GLES_MINIGLIB_DEFAULT ON)
endif()
option(IOS_USER_GLES_MINIGLIB "Use compat/miniglib instead of glib" ${GLES_MINIGLIB_DEFAULT})
if(GLES_IOS AND NOT IOS_USER_GLES_MINIGLIB)
  message(FATAL_ERROR "gles/ on iOS needs IOS_USER_GLES_MINIGLIB=ON (no glib for iOS here)")
endif()
if(APPLE AND (GLES_IOS OR IOS_USER_GLES_MINIGLIB))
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
if(GLES_EGL)
  list(APPEND GLES_SOURCES src/egl_ctx.cpp src/egl_present.cpp src/es1_state.cpp src/es1_draw.cpp)
endif()
if(IOS_USER_GLES_MINIGLIB AND GLES_EGL)
  list(APPEND GLES_SOURCES compat/miniglib/miniglib_portable.c compat/miniglib/miniglib_regex.cpp)
elseif(IOS_USER_GLES_MINIGLIB)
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
if(GLES_EGL)
  target_compile_definitions(ios_user_gles PRIVATE GLES_HOST_EAGL2=1 GLES_HOST_EGL=1 _GNU_SOURCE=1)
  target_compile_options(ios_user_gles PRIVATE -fsigned-char)   # as on Apple; arm64 Linux has it unsigned
  target_include_directories(ios_user_gles PRIVATE compat/egl)
endif()
# The vendored renderer is kept as close to upstream as possible: don't warn about its style.
set_source_files_properties(vendor/gles-host.c vendor/powervr/pvrtc.cpp PROPERTIES
  COMPILE_OPTIONS "-w")
set_source_files_properties(src/eagl_ctx.m compat/miniglib/miniglib.m PROPERTIES
  COMPILE_OPTIONS "-fobjc-arc")

if(IOS_USER_GLES_MINIGLIB)
  if(APPLE)
    target_link_libraries(ios_user_gles PUBLIC "-framework Foundation")
  endif()
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0)
  target_link_libraries(ios_user_gles PUBLIC PkgConfig::GLIB)
endif()
if(GLES_EGL)
  # libGLESv1_CM for ES 1.1's fixed function; the calls both libraries export go to the current context.
  # Android keeps ES 3 in libGLESv3, Linux in libGLESv2.
  find_library(GLES_EGL_LIB EGL REQUIRED)
  find_library(GLES_ES3_LIB NAMES GLESv3 GLESv2 REQUIRED)
  find_library(GLES_ES1_LIB GLESv1_CM REQUIRED)
  find_package(Threads REQUIRED)
  target_link_libraries(ios_user_gles PUBLIC ${GLES_EGL_LIB} ${GLES_ES3_LIB} ${GLES_ES1_LIB} Threads::Threads m)
elseif(GLES_IOS)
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
  if(GLES_EGL)   # the test names Apple's headers
    target_include_directories(gles_test PRIVATE compat/egl compat/egl/test)
  endif()
  set_target_properties(gles_test PROPERTIES MACOSX_BUNDLE OFF)
  # The same self-test without main(), for an app's GL probe (apprt/ios: gles_selftest()).
  add_library(gles_selftest STATIC tests/gles_test.cpp)
  target_compile_definitions(gles_selftest PRIVATE GLES_SELFTEST_NO_MAIN=1)
  target_link_libraries(gles_selftest PRIVATE ios_user_gles)
  target_include_directories(gles_selftest PRIVATE vendor compat tests)
  if(GLES_EGL)
    target_include_directories(gles_selftest PRIVATE compat/egl compat/egl/test)
  endif()
endif()

# Windows x64 (MSYS2 clang64 toolchain): the platform library and its dependencies. See BUILDING-WINDOWS.md.
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_package(BZip2 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil)
pkg_check_modules(SQLITE REQUIRED IMPORTED_TARGET sqlite3)
find_package(nlohmann_json 3 REQUIRED)

include(cmake/mbedtls.cmake)

# What POSIX and Apple headers give the kernel elsewhere: plat/win/compat first, then the Apple stand-ins of plat/linux.
set(PURPLISH_COMPAT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../plat/win/compat"
    "${CMAKE_CURRENT_LIST_DIR}/../plat/linux/compat")

# The POSIX layer itself (plat/win/lx_*.cpp): the one part that sees <windows.h> and no compat header. Linked whole,
# because it also replaces a few C library functions (fopen, rename, remove).
file(GLOB _lx CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../plat/win/lx_*.cpp")
add_library(purplish_posix STATIC ${_lx})
target_include_directories(purplish_posix PRIVATE "${CMAKE_CURRENT_LIST_DIR}/..")
target_compile_options(purplish_posix PRIVATE -Wall -Wno-unused-function)
target_link_libraries(purplish_posix PUBLIC ws2_32 iphlpapi ntdll onecore psapi bcrypt winmm shell32 gdi32)
target_link_options(purplish_posix INTERFACE -Wl,--wrap=main -Wl,--wrap=_exit -static-libstdc++)   # lx_host.cpp; and one copy of libc++

# The Linux files are shared; only guest memory, JIT memory and host facts have a Windows version.
list(FILTER SRC_PLAT EXCLUDE REGEX "plat/linux/(alias|jitmem|meminfo|hostinfo)\\.cpp$")
file(GLOB _win RELATIVE "${CMAKE_CURRENT_LIST_DIR}/.." CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../plat/win/*.cpp")
list(FILTER _win EXCLUDE REGEX "plat/win/lx_")
list(APPEND SRC_PLAT ${_win})
# libc++'s own std::filesystem, built for POSIX (compat/__config). It comes before libc++.a, so it is the one linked.
file(GLOB _fs RELATIVE "${CMAKE_CURRENT_LIST_DIR}/.." "${CMAKE_CURRENT_LIST_DIR}/../plat/win/libcxx_fs/*.cpp")
list(APPEND SRC_PLAT ${_fs})
list(TRANSFORM _fs PREPEND "${CMAKE_CURRENT_LIST_DIR}/../")
set_source_files_properties(${_fs} PROPERTIES COMPILE_OPTIONS "-std=c++23;-D_LIBCPP_BUILDING_LIBRARY;-w")
option(PURPLISH_SDL "SDL3 window and sound (the toolchain's SDL3 package)" ON)
if (PURPLISH_SDL)
    find_package(SDL3 REQUIRED)
    set(PURPLISH_SDL_TARGET SDL3::SDL3)
endif()

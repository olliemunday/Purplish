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

# The Linux files with no Windows version of their own are shared.
list(FILTER SRC_PLAT EXCLUDE REGEX "plat/linux/(alias|jitmem|meminfo|clock|hostinfo|errno_map|xattr|sock_abi|kqueue)\\.cpp$")
file(GLOB _win RELATIVE "${CMAKE_CURRENT_LIST_DIR}/.." CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../plat/win/*.cpp")
list(APPEND SRC_PLAT ${_win})

option(PURPLISH_SDL "SDL3 window and sound (the toolchain's SDL3 package)" ON)
if (PURPLISH_SDL)
    find_package(SDL3 REQUIRED)
    set(PURPLISH_SDL_TARGET SDL3::SDL3)
endif()

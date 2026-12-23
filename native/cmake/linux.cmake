# Off Apple: the platform library and its dependencies. Distribution packages through pkg-config
# (Android will provide the same target names from external-sources). Owner: T03, then the lead.
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_package(BZip2 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil)
pkg_check_modules(SQLITE REQUIRED IMPORTED_TARGET sqlite3)
find_package(nlohmann_json 3 REQUIRED)

# Mbed TLS (crypto for T10): its generated sources are committed, so compile library/ directly and
# skip its CMake project (which wants the framework submodule).
set(MBEDTLS_SRC "${CMAKE_CURRENT_LIST_DIR}/../../external-sources/mbedtls" CACHE PATH "Mbed TLS 3.6 tree")
file(GLOB _mbed "${MBEDTLS_SRC}/library/*.c")
if (NOT _mbed)
    message(FATAL_ERROR "Mbed TLS missing: git submodule update --init external-sources/mbedtls")
endif()
add_library(purplish_mbedtls STATIC EXCLUDE_FROM_ALL ${_mbed})
target_include_directories(purplish_mbedtls PUBLIC "${MBEDTLS_SRC}/include" PRIVATE "${MBEDTLS_SRC}/library")
target_compile_options(purplish_mbedtls PRIVATE -w)
# SHA-256 with the CPU's own instructions where it has them (checked at run time): unpacking an IPSW hashes a lot.
target_compile_definitions(purplish_mbedtls PRIVATE MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT)

# SDL3 (not in Ubuntu 24.04): external-sources/SDL, fetched only on request
# (git submodule update --init --checkout external-sources/SDL). On when it is there; not for Android yet,
# whose SDL build needs its Java side.
set(_sdl "${CMAKE_CURRENT_LIST_DIR}/../../external-sources/SDL")
set(_sdl_default OFF)
if (NOT ANDROID AND EXISTS "${_sdl}/CMakeLists.txt")
    set(_sdl_default ON)
endif()
option(PURPLISH_SDL "SDL3 window and sound (builds external-sources/SDL)" ${_sdl_default})
if (PURPLISH_SDL)
    if (NOT EXISTS "${_sdl}/CMakeLists.txt")
        message(FATAL_ERROR "PURPLISH_SDL: run git submodule update --init --checkout external-sources/SDL")
    endif()
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    # SDL stops when an X11 extension's development package is missing; do without that extension instead.
    if (NOT ANDROID)
        foreach(_x xcursor:XCURSOR xi:XINPUT xfixes:XFIXES xrandr:XRANDR xscrnsaver:XSCRNSAVER xtst:XTEST)
            string(REPLACE ":" ";" _x "${_x}")
            list(GET _x 0 _pkg)
            list(GET _x 1 _opt)
            pkg_check_modules(SDLDEP_${_opt} QUIET ${_pkg})
            if (SDLDEP_${_opt}_FOUND)
                set(SDL_X11_${_opt} ON CACHE BOOL "" FORCE)
            else()
                message(STATUS "SDL: no ${_pkg}, building without X11 ${_opt}")
                set(SDL_X11_${_opt} OFF CACHE BOOL "" FORCE)
            endif()
        endforeach()
    endif()
    add_subdirectory("${_sdl}" SDL EXCLUDE_FROM_ALL)
endif()

# Stand-ins for Apple headers: ours only, never dynarmic's.
set(PURPLISH_COMPAT_DIR "${CMAKE_CURRENT_LIST_DIR}/../plat/linux/compat")

# Android (instead of linux.cmake, after cmake/sources-linux.cmake). No pkg-config here: it would find the Mac's
# Homebrew packages. Build with tools/android-core.sh.
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

# Headers only, as tools/android-tests does it: this one folder, never all of Homebrew's include folder.
set(NLOHMANN_DIR "" CACHE PATH "the folder that holds nlohmann/json.hpp's .hpp files (.../include/nlohmann)")
if (NOT EXISTS "${NLOHMANN_DIR}/json.hpp")
    message(FATAL_ERROR "NLOHMANN_DIR: no json.hpp in '${NLOHMANN_DIR}'")
endif()
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/json")
file(CREATE_LINK "${NLOHMANN_DIR}" "${CMAKE_BINARY_DIR}/json/nlohmann" SYMBOLIC)
add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED GLOBAL)
target_include_directories(nlohmann_json::nlohmann_json INTERFACE "${CMAKE_BINARY_DIR}/json")

# The NDK has no libcurl, FFmpeg, SQLite or bzip2: tools/android-deps.sh builds them, and tools/android-core.sh
# passes its prefix for each when it is there. Without a prefix (include/ and lib/, built for arm64, position
# independent) the code that needs the library is a stand-in that fails and says so once.
# A library name is lib<name>.a, or lib<name> itself when it ends in .so.
function(purplish_android_lib target option)
    add_library(${target} INTERFACE IMPORTED GLOBAL)
    set(${option} "" CACHE PATH "prefix with include/ and lib/ for ${target}; empty: stand-in")
    if (${option})
        set(_libs "")
        foreach(_n ${ARGN})
            if (_n MATCHES "\\.so$")
                set(_file "${${option}}/lib/lib${_n}")
            else()
                set(_file "${${option}}/lib/lib${_n}.a")
            endif()
            if (NOT EXISTS "${_file}")
                message(FATAL_ERROR "${option}: ${_file} is missing")
            endif()
            list(APPEND _libs "${_file}")
        endforeach()
        target_include_directories(${target} INTERFACE "${${option}}/include")
        target_link_libraries(${target} INTERFACE ${_libs})
    endif()
endfunction()
# libcurl.a of android-deps.sh holds its own TLS library. Another curl's goes after it:
# PURPLISH_CURL_LIBS="curl;ssl;crypto".
set(PURPLISH_CURL_LIBS curl CACHE STRING "libraries of PURPLISH_CURL_DIR, in link order")
purplish_android_lib(PkgConfig::CURL PURPLISH_CURL_DIR ${PURPLISH_CURL_LIBS})
# FFmpeg is LGPL: shared, so that a user can replace it. The app ships libavcodec.so and libavutil.so.
purplish_android_lib(PkgConfig::FFMPEG PURPLISH_FFMPEG_DIR avcodec.so avutil.so)
purplish_android_lib(PkgConfig::SQLITE PURPLISH_SQLITE_DIR sqlite3)
purplish_android_lib(BZip2::BZip2 PURPLISH_BZIP2_DIR bz2)

# The programs find shared libraries beside themselves (ios-user after `adb push`), and no folder of the build
# machine is left in them. A library nothing calls is not asked for at load time (the purplish tool and FFmpeg).
set(CMAKE_SKIP_BUILD_RPATH ON)
add_link_options("-Wl,-rpath,$ORIGIN" -Wl,--as-needed)

if (PURPLISH_CURL_DIR)
    target_compile_definitions(PkgConfig::CURL INTERFACE CURL_STATICLIB)
endif()
set(_stub "${CMAKE_CURRENT_LIST_DIR}/../plat/android/stub")
if (PURPLISH_SQLITE_DIR)
    target_link_libraries(PkgConfig::SQLITE INTERFACE m)   # FTS5
    add_library(sqlite3 INTERFACE IMPORTED GLOBAL)   # plat/tests/seed_test.cmake names the system's library
    target_link_libraries(sqlite3 INTERFACE PkgConfig::SQLITE)
else()
    target_include_directories(PkgConfig::SQLITE INTERFACE "${_stub}/sqlite")
    # kern/seed.cpp's trust store and activation identity need the real one. A normal variable: it is not left in the
    # cache for a later build that has SQLite.
    set(IOS_USER_ROOTCA OFF)
endif()
if (NOT PURPLISH_BZIP2_DIR)
    target_include_directories(BZip2::BZip2 INTERFACE "${_stub}/bzip2")
endif()

include(cmake/mbedtls.cmake)

# SDL's Android build needs its Java side: the app brings its own window and sound.
set(PURPLISH_SDL OFF CACHE BOOL "" FORCE)

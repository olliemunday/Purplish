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

# The NDK has no libcurl, FFmpeg, SQLite or bzip2. Give a prefix (include/ and lib/*.a, built for arm64, -fPIC)
# to use the real one; without it the code that needs it is a stand-in that fails and says so once.
function(purplish_android_lib target option)
    add_library(${target} INTERFACE IMPORTED GLOBAL)
    set(${option} "" CACHE PATH "prefix with include/ and lib/ for ${target}; empty: stand-in")
    if (${option})
        set(_libs "")
        foreach(_n ${ARGN})
            if (NOT EXISTS "${${option}}/lib/lib${_n}.a")
                message(FATAL_ERROR "${option}: ${${option}}/lib/lib${_n}.a is missing")
            endif()
            list(APPEND _libs "${${option}}/lib/lib${_n}.a")
        endforeach()
        target_include_directories(${target} INTERFACE "${${option}}/include")
        target_link_libraries(${target} INTERFACE ${_libs})
    endif()
endfunction()
# curl's own TLS library goes after it: PURPLISH_CURL_LIBS="curl;ssl;crypto".
set(PURPLISH_CURL_LIBS curl CACHE STRING "libraries of PURPLISH_CURL_DIR, in link order")
purplish_android_lib(PkgConfig::CURL PURPLISH_CURL_DIR ${PURPLISH_CURL_LIBS})
purplish_android_lib(PkgConfig::FFMPEG PURPLISH_FFMPEG_DIR avcodec avutil)
purplish_android_lib(PkgConfig::SQLITE PURPLISH_SQLITE_DIR sqlite3)
purplish_android_lib(BZip2::BZip2 PURPLISH_BZIP2_DIR bz2)

set(_stub "${CMAKE_CURRENT_LIST_DIR}/../plat/android/stub")
if (NOT PURPLISH_SQLITE_DIR)
    target_include_directories(PkgConfig::SQLITE INTERFACE "${_stub}/sqlite")
    # kern/seed.cpp's trust store and activation identity need the real one.
    set(IOS_USER_ROOTCA OFF CACHE BOOL "merge an up-to-date root certificate list into the iOS 6 trust store (tools/truststore)")
endif()
if (NOT PURPLISH_BZIP2_DIR)
    target_include_directories(BZip2::BZip2 INTERFACE "${_stub}/bzip2")
endif()

include(cmake/mbedtls.cmake)

# SDL's Android build needs its Java side: the app brings its own window and sound.
set(PURPLISH_SDL OFF CACHE BOOL "" FORCE)

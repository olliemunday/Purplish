# The port's plat/tests programs, built with the NDK (tools/android-tests.sh configures this).
# native/CMakeLists.txt is not used: this repeats the core's compiler settings and reuses cmake/sources-linux.cmake,
# cmake/plat.cmake and each plat/tests/<name>.cmake. -DPURPLISH_SRC=<tree> builds another checkout's tests.
# libcurl, FFmpeg, SQLite and bzip2, which the NDK lacks, come from tools/android-deps.sh (run it first).
cmake_minimum_required(VERSION 3.20)
project(purplish-android-tests CXX C)

set(N "${PURPLISH_SRC}/native")
add_compile_options(-fsigned-char)
add_link_options(-Wl,-z,max-page-size=16384)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# As native/CMakeLists.txt off Apple: soft memory, dual-mapped JIT pool, no POSIX fault handler in dynarmic.
set(DYNARMIC_SRC "${PURPLISH_EXT}/dynarmic" CACHE PATH "dynarmic tree")
set(DYNARMIC_FRONTENDS "A32;A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
add_compile_definitions(IOSUSER_SOFTMEM=1)
set(IOS_USER_DUAL_MAP ON)
add_subdirectory("${DYNARMIC_SRC}" dynarmic EXCLUDE_FROM_ALL)
get_target_property(_dyn_src dynarmic SOURCES)
list(FILTER _dyn_src EXCLUDE REGEX "backend/exception_handler_(posix|generic)\\.cpp$")
list(APPEND _dyn_src "${DYNARMIC_SRC}/src/dynarmic/backend/exception_handler_generic.cpp")
set_property(TARGET dynarmic PROPERTY SOURCES "${_dyn_src}")
target_compile_definitions(dynarmic PUBLIC OAKNUT_DUAL_MAP)

include("${N}/cmake/sources-linux.cmake")
if (NOT PURPLISH_ANDROID_DEPS)
    set(PURPLISH_ANDROID_DEPS "$ENV{PURPLISH_ANDROID_DEPS}")
endif()
if (NOT PURPLISH_ANDROID_DEPS)
    set(PURPLISH_ANDROID_DEPS "$ENV{HOME}/Developer/ios-android-deps")
endif()
set(_deps "${PURPLISH_ANDROID_DEPS}")
function(purplish_dep name type file)
    if (NOT EXISTS "${_deps}/lib/${file}")
        message(FATAL_ERROR "${_deps}/lib/${file} is missing: run tools/android-deps.sh")
    endif()
    add_library(${name} ${type} IMPORTED GLOBAL)
    set_target_properties(${name} PROPERTIES IMPORTED_LOCATION "${_deps}/lib/${file}"
        INTERFACE_INCLUDE_DIRECTORIES "${_deps}/include")
    if (type STREQUAL "SHARED")
        set_target_properties(${name} PROPERTIES IMPORTED_SONAME "${file}")
    endif()
endfunction()
purplish_dep(PkgConfig::CURL STATIC libcurl.a)
set_target_properties(PkgConfig::CURL PROPERTIES INTERFACE_COMPILE_DEFINITIONS CURL_STATICLIB)
purplish_dep(purplish_avutil SHARED libavutil.so)
purplish_dep(purplish_avcodec SHARED libavcodec.so)
add_library(PkgConfig::FFMPEG INTERFACE IMPORTED GLOBAL)
target_link_libraries(PkgConfig::FFMPEG INTERFACE purplish_avcodec purplish_avutil)
purplish_dep(PkgConfig::SQLITE STATIC libsqlite3.a)
set_target_properties(PkgConfig::SQLITE PROPERTIES INTERFACE_LINK_LIBRARIES m)
purplish_dep(BZip2::BZip2 STATIC libbz2.a)
add_library(sqlite3 INTERFACE)   # seed_test.cmake names the system's library
target_link_libraries(sqlite3 INTERFACE PkgConfig::SQLITE)
# The runner finds the FFmpeg libraries through LD_LIBRARY_PATH; no folder of this Mac goes into the programs.
set(CMAKE_SKIP_BUILD_RPATH ON)
find_package(ZLIB REQUIRED)
# nlohmann/json is headers only: this folder alone, not all of Homebrew's include folder.
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/json")
file(CREATE_LINK "${NLOHMANN_DIR}" "${CMAKE_BINARY_DIR}/json/nlohmann" SYMBOLIC)
add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED GLOBAL)
target_include_directories(nlohmann_json::nlohmann_json INTERFACE "${CMAKE_BINARY_DIR}/json")
find_package(Threads REQUIRED)

set(MBEDTLS_SRC "${PURPLISH_EXT}/mbedtls")
file(GLOB _mbed "${MBEDTLS_SRC}/library/*.c")
add_library(purplish_mbedtls STATIC EXCLUDE_FROM_ALL ${_mbed})
target_include_directories(purplish_mbedtls PUBLIC "${MBEDTLS_SRC}/include" PRIVATE "${MBEDTLS_SRC}/library")
target_compile_options(purplish_mbedtls PRIVATE -w)
target_compile_definitions(purplish_mbedtls PRIVATE MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT)   # as cmake/linux.cmake
set(PURPLISH_COMPAT_DIR "${N}/plat/linux/compat")

# The GL host (GPL-2), for gles_scenes.
if (EXISTS "${N}/gles/CMakeLists.txt")
    set(IOS_USER_GLES_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${N}/gles" gles EXCLUDE_FROM_ALL)
endif()

# apptapp_test and siri_test read their expected output from beside their own source (__FILE__), so that name has to
# be the folder on the device that the runner copies plat/tests/data into.
if (NOT PURPLISH_TEST_DIR)
    set(PURPLISH_TEST_DIR /data/local/tmp/pt)
endif()
set_source_files_properties("${N}/plat/tests/apptapp_test.cpp" "${N}/plat/tests/siri_test.cpp"
    PROPERTIES COMPILE_OPTIONS "-fmacro-prefix-map=${N}/plat/tests=${PURPLISH_TEST_DIR}")

# siri_test decodes Speex when external-sources has it. Its types header and the flags of its files come from
# native/CMakeLists.txt, which is not read here.
set(_spx "${N}/../external-sources/speex/libspeex")
if (EXISTS "${_spx}/speex.c")
    file(WRITE "${CMAKE_BINARY_DIR}/speex/speex/speex_config_types.h"
        "#ifndef __SPEEX_TYPES_H__\n#define __SPEEX_TYPES_H__\n#include <stdint.h>\ntypedef int16_t spx_int16_t;\n"
        "typedef uint16_t spx_uint16_t;\ntypedef int32_t spx_int32_t;\ntypedef uint32_t spx_uint32_t;\n#endif\n")
    file(GLOB _spx_c "${_spx}/*.c")
    set_source_files_properties(${_spx_c} PROPERTIES COMPILE_DEFINITIONS "FLOATING_POINT;EXPORT=" COMPILE_OPTIONS "-w")
endif()

include("${N}/cmake/plat.cmake")

# native/ipsw: ipsw_test, and ipsw2root for a whole firmware. The latter is a manual step (no firmware is in git):
#   tools/android-tests.sh --keep ipsw                                 # builds, runs the test, leaves the emulator up
#   ninja -C $OUT/build/<checkout>-plain ipsw2root
#   adb -s emulator-$PORT push <build>/ipsw/ipsw2root <ipsw> /data/local/tmp/
#   adb -s emulator-$PORT shell 'cd /data/local/tmp && ./ipsw2root <ipsw> --package pkg --profile ios6.1.6:n81ap'
# then compare pkg with a Mac's package of the same IPSW (rootfs.manifest.tsv has the guest's owners and modes).
if (EXISTS "${N}/plat/tests/ipsw_test.cpp")
    add_library(bz2 INTERFACE)   # native/ipsw links it by this name
    target_link_libraries(bz2 INTERFACE BZip2::BZip2)
    add_subdirectory("${N}/ipsw" ipsw EXCLUDE_FROM_ALL)
endif()

# jit_fastmem_test needs the fork's Linux signal change, which the pinned submodule does not have: build the handler
# from a patched copy. The tree itself is left alone.
set(_handler "${DYNARMIC_SRC}/src/dynarmic/backend/exception_handler_posix.cpp")
set(_patch "${N}/cpu/dynarmic-linux-signals.patch")
if (TARGET jit_fastmem_test AND EXISTS "${_patch}")
    file(STRINGS "${_handler}" _patched REGEX "sa_bus")
    set(_copy "${CMAKE_BINARY_DIR}/exception_handler_posix.cpp")
    execute_process(COMMAND patch -s -f -o "${_copy}" "${_handler}" INPUT_FILE "${_patch}" RESULT_VARIABLE _rc)
    if (_rc EQUAL 0)
        get_target_property(_src jit_fastmem_test SOURCES)
        list(REMOVE_ITEM _src "${_handler}")
        set_property(TARGET jit_fastmem_test PROPERTY SOURCES ${_src} "${_copy}")
        target_include_directories(jit_fastmem_test PRIVATE "${DYNARMIC_SRC}/src"
            $<TARGET_PROPERTY:merry::mcl,INTERFACE_INCLUDE_DIRECTORIES>
            $<TARGET_PROPERTY:merry::oaknut,INTERFACE_INCLUDE_DIRECTORIES>
            $<TARGET_PROPERTY:fmt::fmt,INTERFACE_INCLUDE_DIRECTORIES>)
    else()
        message(WARNING "${_patch} does not apply to ${_handler}")
    endif()
endif()

if (EXISTS "${N}/tools/guestfs/guestfs_test.cpp" AND EXISTS "${N}/plat/tests/names_test.cpp")
    add_executable(guestfs_test EXCLUDE_FROM_ALL "${N}/tools/guestfs/guestfs_test.cpp" "${N}/kern/guestfs.cpp" "${N}/kern/guest_files.cpp"
        "${N}/kern/vfs.cpp")
    target_include_directories(guestfs_test PRIVATE "${N}")
    target_link_libraries(guestfs_test PRIVATE purplish_plat)
endif()

add_executable(certs_test EXCLUDE_FROM_ALL "${CMAKE_CURRENT_LIST_DIR}/certs_test.c")
target_link_libraries(certs_test PRIVATE PkgConfig::CURL purplish_mbedtls)

# Android's folder of root certificates, through plat/http.cpp.
if (EXISTS "${N}/plat/tests/http_test.cpp")
    add_executable(ca_folder_test EXCLUDE_FROM_ALL "${CMAKE_CURRENT_LIST_DIR}/ca_folder_test.cpp")
    target_link_libraries(ca_folder_test PRIVATE purplish_plat)
endif()

add_executable(runner "${CMAKE_CURRENT_LIST_DIR}/runner.c")

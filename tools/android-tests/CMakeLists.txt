# The port's plat/tests programs, built with the NDK (tools/android-tests.sh configures this).
# native/CMakeLists.txt cannot be used as it is: it needs libcurl, FFmpeg, SQLite and bzip2, which the NDK lacks.
# So this repeats the core's compiler settings and reuses cmake/sources-linux.cmake, cmake/plat.cmake and each
# plat/tests/<name>.cmake. -DPURPLISH_SRC=<tree> builds another checkout's tests.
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

# The platform library without what needs a missing package (http: curl; h264, aac: FFmpeg).
include("${N}/cmake/sources-linux.cmake")
list(FILTER SRC_PLAT EXCLUDE REGEX "plat/(linux/h264_ffmpeg|linux/aac_ffmpeg|http)\\.cpp")
foreach(_t PkgConfig::CURL PkgConfig::FFMPEG PkgConfig::SQLITE BZip2::BZip2)
    add_library(${_t} INTERFACE IMPORTED GLOBAL)
endforeach()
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

include("${N}/cmake/plat.cmake")

# native/ipsw: ipsw_test, and ipsw2root for a whole firmware. The latter is a manual step (no firmware is in git):
#   tools/android-tests.sh --keep ipsw                                 # builds, runs the test, leaves the emulator up
#   ninja -C $OUT/build/<checkout>-plain ipsw2root
#   adb -s emulator-$PORT push <build>/ipsw/ipsw2root <ipsw> /data/local/tmp/
#   adb -s emulator-$PORT shell 'cd /data/local/tmp && ./ipsw2root <ipsw> --package pkg --profile ios6.1.6:n81ap'
# then compare pkg with a Mac's package of the same IPSW (rootfs.manifest.tsv has the guest's owners and modes).
if (EXISTS "${N}/plat/tests/ipsw_test.cpp")
    add_library(bz2 INTERFACE)
    target_include_directories(bz2 INTERFACE "${CMAKE_CURRENT_LIST_DIR}/compat")
    add_subdirectory("${N}/ipsw" ipsw EXCLUDE_FROM_ALL)
    get_target_property(_ipsw_src purplish_ipsw SOURCES)
    list(REMOVE_ITEM _ipsw_src http_dev.cpp)
    set_property(TARGET purplish_ipsw PROPERTY SOURCES ${_ipsw_src} "${CMAKE_CURRENT_LIST_DIR}/no_http.cpp")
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
    add_executable(guestfs_test EXCLUDE_FROM_ALL "${N}/tools/guestfs/guestfs_test.cpp" "${N}/kern/guestfs.cpp"
        "${N}/kern/vfs.cpp")
    target_include_directories(guestfs_test PRIVATE "${N}")
    target_link_libraries(guestfs_test PRIVATE purplish_plat)
endif()

add_executable(runner "${CMAKE_CURRENT_LIST_DIR}/runner.c")

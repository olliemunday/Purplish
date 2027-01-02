# purplish_plat (off Apple) and the plat/tests programs (both). Included after cmake/linux.cmake.
set(_native "${CMAKE_CURRENT_LIST_DIR}/..")
if (NOT APPLE)
    list(TRANSFORM SRC_PLAT PREPEND "${_native}/")
    add_library(purplish_plat STATIC ${SRC_PLAT})
    target_include_directories(purplish_plat BEFORE PUBLIC "${PURPLISH_COMPAT_DIR}" "${_native}")
    target_link_libraries(purplish_plat PUBLIC purplish_mbedtls PkgConfig::CURL PkgConfig::FFMPEG
        PkgConfig::SQLITE BZip2::BZip2 ZLIB::ZLIB nlohmann_json::nlohmann_json Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_options(purplish_plat PRIVATE -Wall -Wno-unused-parameter)
    if (WIN32)
        target_link_libraries(purplish_plat PUBLIC "$<LINK_LIBRARY:WHOLE_ARCHIVE,purplish_posix>")
    elseif (NOT ANDROID)
        target_link_libraries(purplish_plat PUBLIC rt util)   # part of bionic
    endif()
endif()

# Every plat/tests/*.cpp is its own program: `ninja <name>` (never part of the default build).
# host/ pieces a test needs it includes by adding them to PLAT_TEST_<name>_SOURCES in <name>.cmake.
file(GLOB _tests CONFIGURE_DEPENDS "${_native}/plat/tests/*.cpp")
if (WIN32)   # arm64 code
    list(FILTER _tests EXCLUDE REGEX "/(jit_fastmem|meminfo|pty)_test\\.cpp$")
endif()
foreach(_t ${_tests})
    get_filename_component(_n "${_t}" NAME_WE)
    include("${_native}/plat/tests/${_n}.cmake" OPTIONAL)
    add_executable(${_n} EXCLUDE_FROM_ALL "${_t}" ${PLAT_TEST_${_n}_SOURCES})
    target_include_directories(${_n} PRIVATE "${_native}")
    if (WIN32)
        target_compile_options(${_n} PRIVATE -include "${_native}/plat/tests/win_shim.h")
    endif()
    if (APPLE)
        target_link_libraries(${_n} PRIVATE "-framework CoreFoundation")
    else()
        target_link_libraries(${_n} PRIVATE purplish_plat)
    endif()
    if (PLAT_TEST_${_n}_LIBS)
        target_link_libraries(${_n} PRIVATE ${PLAT_TEST_${_n}_LIBS})
    endif()
endforeach()

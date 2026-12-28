# Standalone: cmake -S native/ipsw -B ~/Developer/ios-ipsw-build -G Ninja && ninja -C ~/Developer/ios-ipsw-build
# For iOS, add purplish_ipsw to the app target (needs zlib, bz2; CommonCrypto + Foundation are in the SDK).
cmake_minimum_required(VERSION 3.20)
project(purplish_ipsw CXX)
if (APPLE)
    enable_language(OBJCXX)
endif()
set(CMAKE_CXX_STANDARD 17)
if (APPLE)
    set(_platform http_dev.mm package.mm)
else()
    set(_platform http_dev.cpp package.cpp)   # T12, T18
endif()
add_library(purplish_ipsw STATIC zip.cpp crypt.cpp udif.cpp hfsplus.cpp apfs.cpp build.cpp ${_platform} jailbreak.cpp)
target_include_directories(purplish_ipsw PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if (APPLE)
    target_link_libraries(purplish_ipsw PUBLIC z bz2 "-framework Foundation")
else()
    if (ANDROID)   # no bzip2 in the NDK: cmake/android.cmake
        target_link_libraries(purplish_ipsw PUBLIC z BZip2::BZip2 purplish_plat)
    else()
        target_link_libraries(purplish_ipsw PUBLIC z bz2 purplish_plat)
    endif()
    # jailbreak.cpp embeds a file with #embed, which clang 18 lacks: generate the bytes instead.
    set(_apt ${CMAKE_CURRENT_SOURCE_DIR}/bootstrap/apt7-lib_0.7.25.3-16.tar.gz)
    set(_inc ${CMAKE_CURRENT_BINARY_DIR}/apt7.inc)
    add_custom_command(OUTPUT ${_inc}
        COMMAND ${CMAKE_COMMAND} -DIN=${_apt} -DOUT=${_inc} -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/embed.cmake
        DEPENDS ${_apt} ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/embed.cmake)
    target_sources(purplish_ipsw PRIVATE ${_inc})
    set_property(SOURCE jailbreak.cpp APPEND PROPERTY COMPILE_DEFINITIONS "PURPLISH_APT7_INC=\"${_inc}\"")
endif()
add_executable(ipsw2root tool.cpp)
target_link_libraries(ipsw2root PRIVATE purplish_ipsw)
set_source_files_properties(http_dev.mm package.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")   # ObjC++ files need ARC

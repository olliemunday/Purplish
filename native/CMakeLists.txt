cmake_minimum_required(VERSION 3.20)
project(ios-user CXX C)
# Apple (macOS, iOS) or "Linux" (every other host; Android reuses it): cmake/sources-*.cmake.
if (APPLE)
    enable_language(OBJCXX)
    set(_port_default OFF)
else()
    set(_port_default ON)
    add_compile_options(-fsigned-char)   # as on Apple arm64; before dynarmic so it covers everything
endif()
if (WIN32)
    # Windows x64 (MinGW clang, plat/win). dynarmic's dual map is arm64 only: every guest thread owns its code there.
    set(_dual_map_default OFF)
    add_compile_options(-march=x86-64-v2)   # SSE4.2 and cmpxchg16b
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstdlib>")   # dynarmic's x64 backend
    add_compile_definitions(_WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A00000C NOMINMAX WIN32_LEAN_AND_MEAN
        EGL_NO_PLATFORM_SPECIFIC_TYPES)   # no <windows.h> in <EGL/egl.h>
else()
    set(_dual_map_default ${_port_default})
endif()
if (ANDROID)
    # For libpurplish.so, and keep the build machine's folders out of __FILE__ in the binaries.
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    get_filename_component(_repo "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
    add_compile_options("-ffile-prefix-map=${_repo}=.")
    if (Boost_INCLUDE_DIR)
        add_compile_options("-ffile-prefix-map=${Boost_INCLUDE_DIR}=boost")
    endif()
    add_link_options(-Wl,-z,max-page-size=16384)
    # Translating guest code takes 22% less time with it (dynarmic's small functions sit in other files than their
    # callers), measured on a benchmark of the translator alone: whole boots are too noisy to show it.
    option(IOS_USER_ANDROID_LTO "ThinLTO (Android only)" ON)
    if (IOS_USER_ANDROID_LTO)
        add_compile_options(-flto=thin)
        add_link_options(-flto=thin -Wl,--thinlto-jobs=4)
    endif()
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# dynarmic from external-sources: A32 (armv6/armv7 guests) and A64 (arm64 guests, iPhone 5s).
set(DYNARMIC_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../external-sources/dynarmic" CACHE PATH "dynarmic tree")
set(DYNARMIC_FRONTENDS "A32;A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
# Dual-mapped JIT memory (RX + RW alias) instead of MAP_JIT. Required on iOS 26+ (TXM); on macOS it is a test mode.
option(IOS_USER_SOFTMEM "guest memory is a per-page host-pointer table with frames + COW, no 4 GB window (mem/guest_mem_soft.cpp)" ${_port_default})
if (IOS_USER_SOFTMEM)
    add_compile_definitions(IOSUSER_SOFTMEM=1)
endif()
option(IOS_USER_DUAL_MAP "dynarmic code cache is dual-mapped (cpu/dual_map.cpp)" ${_dual_map_default})
add_subdirectory("${DYNARMIC_SRC}" dynarmic EXCLUDE_FROM_ALL)
if (NOT APPLE)
    # Soft memory needs no fault handler, and dynarmic's POSIX one would take SIGSEGV from Android's runtime.
    get_target_property(_dyn_src dynarmic SOURCES)
    list(FILTER _dyn_src EXCLUDE REGEX "backend/exception_handler_(posix|generic|windows)\\.cpp$")
    list(APPEND _dyn_src "${DYNARMIC_SRC}/src/dynarmic/backend/exception_handler_generic.cpp")
    set_property(TARGET dynarmic PROPERTY SOURCES "${_dyn_src}")
endif()
if (IOS_USER_DUAL_MAP)
    target_compile_definitions(dynarmic PUBLIC OAKNUT_DUAL_MAP)
endif()
# TrollStore / jailbreak core (dynamic-codesigning): on TXM chips (A15+) before iOS 26, MAP_JIT is the fallback after
# flip (cpu/dual_map.cpp "Code-write modes"; flip is on in every iOS build). apprt/ios/core.sh sets it for MIN_IOS 16.0.
option(IOS_USER_MAPJIT_AUTO "MAP_JIT JIT pool fallback on TXM chips before iOS 26 (needs dynamic-codesigning)" OFF)
if (IOS_USER_MAPJIT_AUTO)
    set_property(SOURCE cpu/dual_map.cpp APPEND PROPERTY COMPILE_DEFINITIONS PURPLISH_MAPJIT_AUTO)
endif()

# iOS: the emulator is a static library linked into the app in ios/ (entry point ios_user_main).
# IOS_USER_HOST_APP (macOS): the same for the Mac app (apprt/mac): static library, main renamed, the screen is an
# NSView the app owns (host/display_macapp.mm) instead of the CLI's own window. OFF = the ios-user CLI, unchanged.
option(IOS_USER_HOST_APP "macOS: build ios-user as a static library for the Mac app (apprt/mac)" OFF)
if (CMAKE_SYSTEM_NAME STREQUAL "iOS" OR IOS_USER_HOST_APP)
    function(ios_user_target name)
        add_library(${name} STATIC ${ARGN})
    endfunction()
else()
    function(ios_user_target name)
        add_executable(${name} ${ARGN})
    endfunction()
endif()

if (APPLE)
    include(cmake/sources-apple.cmake)
else()
    include(cmake/sources-linux.cmake)
    if (ANDROID)
        include(cmake/android.cmake)
    elseif (WIN32)
        include(cmake/windows.cmake)
    else()
        include(cmake/linux.cmake)
    endif()
endif()

ios_user_target(ios-user
    main.cpp
    profile/profile.cpp
    cpu/dynarmic_a32.cpp
    cpu/dynarmic_a64.cpp
    cpu/jit_pcache.cpp
    $<$<BOOL:${IOS_USER_DUAL_MAP}>:cpu/dual_map.cpp>
    $<$<BOOL:${IOS_USER_DUAL_MAP}>:cpu/pcprof.cpp>
    $<$<NOT:$<BOOL:${IOS_USER_SOFTMEM}>>:mem/guest_mem.cpp>
    $<$<BOOL:${IOS_USER_SOFTMEM}>:mem/guest_mem_soft.cpp>
    loader/macho.cpp
    kern/kernel.cpp
    kern/abi64.cpp
    kern/syscalls_ios4.cpp
    kern/syscalls_ios6.cpp
    kern/syscalls_ios7.cpp
    kern/syscalls_ios8.cpp
    kern/syscalls_ios9.cpp
    kern/syscalls_ios10.cpp
    kern/bsd_ios6.cpp
    kern/psynch.cpp
    kern/bsd_file.cpp
    kern/bsd_misc.cpp
    kern/sysctl.cpp
    kern/mach.cpp
    kern/host_vm.cpp
    kern/vfs.cpp
    kern/guestfs.cpp
    kern/guest_files.cpp
    kern/seed.cpp
    kern/bsd_extra.cpp
    kern/bsd_thread.cpp
    kern/bsd_kqueue.cpp
    kern/bsd_net.cpp
    kern/host_sockinfo.cpp
    kern/fd.cpp
    kern/pty.cpp
    kern/proc.cpp
    kern/workq.cpp
    kern/qos.cpp
    kern/sync.cpp
    kern/bootstrap.cpp
    kern/ipc/ipc.cpp
    kern/iokit/registry.cpp
    # networking (net/): en0 over host sockets, routing/kernel-event sockets, Wi-Fi
    net/net.cpp
    net/wifi.cpp
    net/prefs.cpp
    ${SRC_NET_SERVICES}
    # display (gfx/, host/) and input (hid/)
    gfx/surface.cpp
    gfx/clcd.cpp
    gfx/coresurface.cpp
    gfx/register.cpp
    ${SRC_DISPLAY}
    ${SRC_PERF}
    host/memstat.cpp
    host/api.cpp
    hid/event.cpp
    hid/queue.cpp
    hid/hid.cpp
    hid/register.cpp
    hid/gps.cpp
    # Touch ID (bio/): Mesa sensor + SEP matcher stand-in (iPhone 5s)
    bio/mesa.cpp
    # media (media/): video decoder
    media/vxd.cpp media/camera.cpp ${SRC_CAMERA_HOST}
    # audio (audio/): iOS 6 IOAudio2Device
    audio/audio.cpp
    audio/amc.cpp
    ${SRC_AUDIO_HOST}
)
file(GLOB _optional CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} ${SRC_OPTIONAL_GLOBS})
if (_optional)
    target_sources(ios-user PRIVATE ${_optional})
endif()
target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
include(cmake/plat.cmake)
if (NOT APPLE)
    target_include_directories(ios-user BEFORE PRIVATE ${PURPLISH_COMPAT_DIR})
    target_link_libraries(ios-user PRIVATE purplish_plat)
    # build-id: cpu/jit_pcache.cpp keys the precompiled code by it.
    if (NOT WIN32)
        target_link_options(ios-user PRIVATE -Wl,-z,max-page-size=16384 -Wl,--build-id)
    endif()
    if (PURPLISH_SDL)
        target_sources(ios-user PRIVATE host/display_sdl.cpp)
        target_compile_definitions(ios-user PRIVATE PURPLISH_SDL=1)
        target_link_libraries(ios-user PRIVATE ${PURPLISH_SDL_TARGET})
    endif()
    add_subdirectory(ipsw)   # purplish_ipsw + ipsw2root
    # apprt/shared: the IPA and store servers (T28), installing apps (T43) and the shared host logic (T42).
    file(GLOB _shared CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../apprt/shared/*.cpp)
    add_library(purplish_shared STATIC EXCLUDE_FROM_ALL ${_shared})
    target_include_directories(purplish_shared BEFORE PUBLIC ${PURPLISH_COMPAT_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../apprt/shared ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(purplish_shared PUBLIC purplish_plat purplish_ipsw)
    # T43: "ios-user --install <file.ipa>" (main.cpp, apprt/shared/seed_apps.h). The guest helpers it puts into the
    # overlay are prebuilt on a Mac (tools/prebuild-guest.sh); PURPLISH_GUEST_DIR or --guest-dir override.
    target_link_libraries(ios-user PRIVATE purplish_shared)
    target_compile_definitions(ios-user PRIVATE PURPLISH_SEED_APPS=1)
    # Not on Android: a folder of the build machine; the app passes PURPLISH_GUEST_DIR.
    if (IOS_USER_GUEST_PREBUILT AND NOT ANDROID)
        target_compile_definitions(purplish_shared PRIVATE PURPLISH_GUEST_DIR_DEFAULT="${IOS_USER_GUEST_PREBUILT}/guest")
    endif()
    # purplish: build and start devices from a terminal (apprt/linux). `ninja purplish ios-user`.
    add_executable(purplish EXCLUDE_FROM_ALL ${CMAKE_CURRENT_SOURCE_DIR}/../apprt/linux/purplish.cpp)
    target_link_libraries(purplish PRIVATE purplish_shared)
endif()

# Guest video decoder plugin for iPhone OS 1.x-3.x (media/guest), embedded in the binary; kern/seed.cpp writes it to
# the overlay. Needs Xcode's iphoneos clang; set IOS_USER_GUEST_VD=OFF to build without it (no video on those versions).
option(IOS_USER_GUEST_VD "embed the iPhone OS 1-3 guest video decoder plugin (media/guest)" ON)
# Without Xcode: the folder tools/prebuild-guest.sh makes on a Mac (inc/purplishvd.inc, inc/purplishcam.inc).
# Off Apple it is the only way to have the plugins; unset there = built without them.
set(IOS_USER_GUEST_PREBUILT "" CACHE PATH "prebuilt guest files (tools/prebuild-guest.sh)")
if (IOS_USER_GUEST_PREBUILT)
    foreach(_inc purplishvd.inc purplishcam.inc)
        if (NOT EXISTS "${IOS_USER_GUEST_PREBUILT}/inc/${_inc}")
            message(FATAL_ERROR "IOS_USER_GUEST_PREBUILT: ${IOS_USER_GUEST_PREBUILT}/inc/${_inc} is missing")
        endif()
    endforeach()
    target_include_directories(ios-user PRIVATE "${IOS_USER_GUEST_PREBUILT}/inc")
    target_compile_definitions(ios-user PRIVATE IOS_USER_GUEST_VD=1)
elseif (IOS_USER_GUEST_VD AND APPLE)
    set(PVD_INC ${CMAKE_CURRENT_BINARY_DIR}/guest/purplishvd.inc)
    add_custom_command(OUTPUT ${PVD_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/guest
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/media/guest/build.sh ${PVD_INC}
        DEPENDS media/guest/purplishvd.c media/guest/stub.s media/guest/fixup.py media/guest/build.sh media/guest/libSystem.tbd
        COMMENT "Guest video decoder plugin (media/guest)")
    # The iOS 6 camera capture plugin, built and seeded the same way.
    set(PCAM_INC ${CMAKE_CURRENT_BINARY_DIR}/guest/purplishcam.inc)
    add_custom_command(OUTPUT ${PCAM_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/guest
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/media/guest/build-cam.sh ${PCAM_INC}
        DEPENDS media/guest/purplishcam.c media/guest/fixup.py media/guest/build-cam.sh media/guest/libSystem.tbd
        COMMENT "Guest camera plugin (media/guest)")
    target_sources(ios-user PRIVATE ${PVD_INC} ${PCAM_INC})
    target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/guest)
    target_compile_definitions(ios-user PRIVATE IOS_USER_GUEST_VD=1)
endif()
# iOS 6 root certificates (tools/truststore): Apple's current root list, embedded; kern/seed.cpp merges it into the
# guest's trust settings store (/var/Keychains/TrustStore.sqlite3) with libsqlite3. Needs python3 at build time; the
# apps link -lsqlite3 (apprt/mac/build.sh, apprt/ios/CMakeLists.txt).
option(IOS_USER_ROOTCA "merge an up-to-date root certificate list into the iOS 6 trust store (tools/truststore)" ON)
if (IOS_USER_ROOTCA)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(TS_INC ${CMAKE_CURRENT_BINARY_DIR}/guest/truststore.inc)
    add_custom_command(OUTPUT ${TS_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/guest
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/truststore/make_truststore.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/truststore/roots.pem ${TS_INC}
        DEPENDS tools/truststore/make_truststore.py tools/truststore/roots.pem
        COMMENT "iOS 6 trust store (tools/truststore)")
    target_sources(ios-user PRIVATE ${TS_INC})
    target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/guest)
    target_compile_definitions(ios-user PRIVATE IOS_USER_ROOTCA=1)
    if (ANDROID OR WIN32)
        target_link_libraries(ios-user PRIVATE PkgConfig::SQLITE)
    else()
        target_link_libraries(ios-user PRIVATE sqlite3)
    endif()
endif()
target_link_libraries(ios-user PRIVATE dynarmic z)   # z: net/siri.mm (ACE streams)
# Speex decoder for the Siri stand-in (net/siri.mm: iOS 5 / 6 assistantd sends Speex_WB_Quality8): libspeex 1.2.1
# (BSD, github.com/xiph/speex) in external-sources/speex, not in git. Without it Siri answers only typed requests.
set(SPEEX_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../external-sources/speex" CACHE PATH "libspeex tree")
if (EXISTS "${SPEEX_SRC}/libspeex/speex.c")
    set(_spx bits cb_search exc_10_16_table exc_10_32_table exc_20_32_table exc_5_256_table exc_5_64_table exc_8_128_table
        filters gain_table gain_table_lbr hexc_10_32_table hexc_table high_lsp_tables lpc lsp lsp_tables_nb ltp modes
        modes_wb nb_celp quant_lsp sb_celp speex speex_callbacks stereo vbr vq window)
    list(TRANSFORM _spx PREPEND "${SPEEX_SRC}/libspeex/")
    list(TRANSFORM _spx APPEND ".c")
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/speex/speex/speex_config_types.h
        "#ifndef __SPEEX_TYPES_H__\n#define __SPEEX_TYPES_H__\n#include <stdint.h>\ntypedef int16_t spx_int16_t;\n"
        "typedef uint16_t spx_uint16_t;\ntypedef int32_t spx_int32_t;\ntypedef uint32_t spx_uint32_t;\n#endif\n")
    target_sources(ios-user PRIVATE ${_spx})
    set_source_files_properties(${_spx} PROPERTIES COMPILE_DEFINITIONS "FLOATING_POINT;EXPORT=" COMPILE_OPTIONS "-w")
    target_include_directories(ios-user PRIVATE "${SPEEX_SRC}/include" ${CMAKE_CURRENT_BINARY_DIR}/speex)
    target_compile_definitions(ios-user PRIVATE IOS_USER_SPEEX=1)
    if (NOT APPLE)   # speex_types.h includes "speex_config_types.h" without the speex/ prefix there
        target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/speex/speex)
    endif()
endif()
target_compile_options(ios-user PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
set_source_files_properties(host/display.mm host/display_ios.mm host/display_macapp.mm audio/host_in.mm media/camera_host.mm net/weather.mm net/stocks.mm net/maps.mm net/places.mm net/knowledge.mm net/siri.mm net/apptapp.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
if (CMAKE_SYSTEM_NAME STREQUAL "iOS" OR IOS_USER_HOST_APP OR ANDROID)
    set_source_files_properties(main.cpp PROPERTIES COMPILE_DEFINITIONS "main=ios_user_main")
endif()
if (CMAKE_SYSTEM_NAME STREQUAL "iOS")
    # kern/host_sockinfo.cpp: proc_pidfdinfo is in iOS libSystem but its headers are macOS-only. Copies of them
    # (and two headers they pull in) from the macOS SDK, for that one file.
    execute_process(COMMAND xcrun --sdk macosx --show-sdk-path OUTPUT_VARIABLE _mac_sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
    foreach(_h libproc.h sys/proc_info.h sys/kern_control.h net/route.h)
        configure_file("${_mac_sdk}/usr/include/${_h}" "${CMAKE_BINARY_DIR}/procinfo/${_h}" COPYONLY)
    endforeach()
    set_source_files_properties(kern/host_sockinfo.cpp PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_BINARY_DIR}/procinfo")
    set(_ui_fw "-framework UIKit" "-framework AVFoundation")   # AVFoundation: audio/host_in.mm session
else()
    set(_ui_fw "-framework AppKit")
endif()
# App builds: Metal screen upscaler (host/upscale.mm) and frame generation (host/framegen.mm); the CLI window
# (display.mm) does without.
if (CMAKE_SYSTEM_NAME STREQUAL "iOS" OR IOS_USER_HOST_APP)
    target_sources(ios-user PRIVATE host/upscale.mm host/framegen.mm host/location.mm)
    set_source_files_properties(host/upscale.mm host/framegen.mm host/location.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(ios-user PRIVATE "-framework Metal" "-framework CoreLocation")
endif()
if (APPLE)
target_link_libraries(ios-user PRIVATE ${_ui_fw} "-framework QuartzCore" "-framework ImageIO" "-framework CoreText"
                      "-framework CoreGraphics" "-framework UniformTypeIdentifiers"
                      "-framework AudioToolbox" "-framework CoreAudio"
                      "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo"
                      "-framework AVFoundation" "-framework Speech")   # net/siri.mm: host speech to text
endif()

# OpenGL ES host (gles/). GPL-2.0-or-later (QEMU-derived): linking it makes ios-user a GPL-2
# combined work. -DIOS_USER_GLES=OFF builds without it (software CoreAnimation only).
option(IOS_USER_GLES "Build the GL guest-service host (gles/, GPL-2)" ON)
if (IOS_USER_GLES)
    if (NOT WIN32)
        set(IOS_USER_GLES_TESTS OFF CACHE BOOL "" FORCE)
    endif()
    add_subdirectory(gles)
    target_link_libraries(ios-user PRIVATE ios_user_gles)
    target_compile_definitions(ios-user PRIVATE IOS_USER_GLES=1)
endif()

if (ANDROID)
    include(cmake/android-targets.cmake)
endif()

# The same installer in a Mac command-line build, to compare a guest install with the port's (the Mac app has its own).
option(IOS_USER_INSTALLER "Mac: build ios-user with --install / --installer (apprt/shared)" OFF)
if (APPLE AND IOS_USER_INSTALLER AND NOT IOS_USER_HOST_APP)
    if (NOT TARGET purplish_ipsw)
        add_subdirectory(ipsw)
    endif()
    file(GLOB _shared CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../apprt/shared/*.cpp)
    add_library(purplish_shared STATIC EXCLUDE_FROM_ALL ${_shared})
    target_include_directories(purplish_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../apprt/shared ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(purplish_shared PUBLIC purplish_ipsw)
    target_link_libraries(ios-user PRIVATE purplish_shared)
    target_compile_definitions(ios-user PRIVATE PURPLISH_SEED_APPS=1)
endif()

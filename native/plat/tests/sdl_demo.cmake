# The SDL window and sound output (T16). Only with PURPLISH_SDL off Apple; else the program just says so.
# `ninja sdl_demo`; `sdl_demo --selfcheck [dir]` runs by itself (offscreen video, dummy and disk audio).
if (PURPLISH_SDL AND NOT APPLE)
    set(PLAT_TEST_sdl_demo_SOURCES "${_native}/host/display_sdl.cpp" "${_native}/host/display_headless.cpp"
        "${_native}/audio/out_sdl.cpp")
    if (NOT TARGET sdl_demo_deps)
        add_library(sdl_demo_deps INTERFACE)   # plat.cmake has no hook for definitions
        target_compile_definitions(sdl_demo_deps INTERFACE PURPLISH_SDL=1)
        target_link_libraries(sdl_demo_deps INTERFACE SDL3::SDL3-static ZLIB::ZLIB)
    endif()
    set(PLAT_TEST_sdl_demo_LIBS sdl_demo_deps)
endif()

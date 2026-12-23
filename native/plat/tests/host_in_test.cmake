# The ring side of the microphone (audio/host_in.cpp) with its test signals and, built with PURPLISH_SDL, SDL's
# disk recording driver. No real device, any host.
set(PLAT_TEST_host_in_test_SOURCES "${_native}/audio/host_in.cpp" "${_native}/audio/in_sdl.cpp")
if (PURPLISH_SDL)
    set_source_files_properties("${_native}/audio/in_sdl.cpp" "${_native}/plat/tests/host_in_test.cpp"
        PROPERTIES COMPILE_DEFINITIONS PURPLISH_SDL=1)
    set(PLAT_TEST_host_in_test_LIBS SDL3::SDL3-static)
endif()

# pty_test includes kern/pty.cpp; the linker drops what needs a Kernel.
if (NOT APPLE)
    set_source_files_properties("${_native}/plat/tests/pty_test.cpp" PROPERTIES COMPILE_OPTIONS "-ffunction-sections;-fdata-sections;-fsigned-char")
    set(PLAT_TEST_pty_test_LIBS "-Wl,--gc-sections")
endif()

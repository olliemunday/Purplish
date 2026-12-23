# The core uses no fastmem off Apple and links dynarmic's generic exception handler (no SIGSEGV taken, Android
# rule). This test compiles the POSIX handler in, ahead of the generic one in libdynarmic, to prove the path.
if (NOT APPLE)
    set(PLAT_TEST_jit_fastmem_test_SOURCES "${_native}/cpu/dual_map.cpp" "${_native}/cpu/pcprof.cpp"
        "${DYNARMIC_SRC}/src/dynarmic/backend/exception_handler_posix.cpp")
    set_source_files_properties("${DYNARMIC_SRC}/src/dynarmic/backend/exception_handler_posix.cpp" PROPERTIES
        INCLUDE_DIRECTORIES "${DYNARMIC_SRC}/src;$<TARGET_PROPERTY:merry::mcl,INTERFACE_INCLUDE_DIRECTORIES>;$<TARGET_PROPERTY:merry::oaknut,INTERFACE_INCLUDE_DIRECTORIES>;$<TARGET_PROPERTY:fmt::fmt,INTERFACE_INCLUDE_DIRECTORIES>")
    set(PLAT_TEST_jit_fastmem_test_LIBS dynarmic merry::mcl merry::oaknut fmt::fmt)
endif()

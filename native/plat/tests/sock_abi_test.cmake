# The test records which descriptors the translation closes (__wrap_close). Linux only: ld64 has no --wrap,
# and the Apple build of the test runs pure functions.
if (NOT APPLE)
    set(PLAT_TEST_sock_abi_test_LIBS "-Wl,--wrap=close")
endif()

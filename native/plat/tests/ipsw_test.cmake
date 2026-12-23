# native/ipsw as a library. Off Apple it is part of the build already; on the Mac add it for this test only.
if (APPLE AND NOT TARGET purplish_ipsw)
    add_subdirectory("${_native}/ipsw" ipsw-test EXCLUDE_FROM_ALL)
endif()
set(PLAT_TEST_ipsw_test_LIBS purplish_ipsw)

# apprt/shared/host_*.cpp. Off Apple they are part of purplish_shared; on the Mac build them for this test only.
if (APPLE)
    if (NOT TARGET purplish_ipsw)
        add_subdirectory("${_native}/ipsw" ipsw-test EXCLUDE_FROM_ALL)
    endif()
    file(GLOB PLAT_TEST_host_logic_test_SOURCES "${_native}/../apprt/shared/host_*.cpp" "${_native}/../apprt/shared/jb_boot.cpp")
    list(APPEND PLAT_TEST_host_logic_test_SOURCES "${_native}/plat/darwin/plist.cpp")   # host_jobs.cpp reads plists
    set(PLAT_TEST_host_logic_test_LIBS purplish_ipsw)
else()
    set(PLAT_TEST_host_logic_test_LIBS purplish_shared)
endif()

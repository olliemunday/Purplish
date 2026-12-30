if (NOT APPLE)   # the Linux side of host/memstat.cpp is exercised too
    set(PLAT_TEST_meminfo_test_SOURCES "${_native}/host/memstat.cpp")
endif()

# Hard links where the host has none, and the names Vfs looks after: kern/vfs.cpp on its own.
if (NOT APPLE)
    set(PLAT_TEST_names_test_SOURCES "${_native}/kern/vfs.cpp")
endif()

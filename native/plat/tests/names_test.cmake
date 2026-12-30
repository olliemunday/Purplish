# Hard links where the host has none, and the names Vfs looks after: kern/vfs.cpp, and the file manager over it.
if (NOT APPLE)
    set(PLAT_TEST_names_test_SOURCES "${_native}/kern/vfs.cpp" "${_native}/kern/guestfs.cpp")
endif()

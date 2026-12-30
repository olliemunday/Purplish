# On Apple, plist_test runs over CoreFoundation and plist_test_portable over the portable backend.
if (APPLE)
    set(PLAT_TEST_plist_test_SOURCES "${_native}/plat/darwin/plist.cpp")
    add_executable(plist_test_portable EXCLUDE_FROM_ALL "${_native}/plat/tests/plist_test.cpp" "${_native}/plat/linux/plist.cpp")
    target_include_directories(plist_test_portable PRIVATE "${_native}")
    target_compile_definitions(plist_test_portable PRIVATE PLIST_TEST_PORTABLE)
    target_link_libraries(plist_test_portable PRIVATE "-framework CoreFoundation")
endif()

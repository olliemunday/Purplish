# The range reader's sources directly, so the test does not depend on the rest of ipsw/ building.
if (NOT APPLE)
    set(PLAT_TEST_http_test_SOURCES "${_native}/ipsw/http_dev.cpp" "${_native}/ipsw/zip.cpp")
endif()

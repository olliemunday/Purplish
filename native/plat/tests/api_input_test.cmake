# What the embedding API (host/api.cpp) does with client input, the hostile kind included. Linux only: malformed
# input is not run on the Mac.
if (NOT APPLE)
    set(PLAT_TEST_api_input_test_SOURCES "${_native}/host/api.cpp")
endif()

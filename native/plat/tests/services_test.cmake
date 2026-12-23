# services_test: the portable stand-in services (net/*.cpp). Apple builds use the .mm files, so there the
# test only says so. Fed canned replies; no network unless asked to record.
if (NOT APPLE)
    set(PLAT_TEST_services_test_SOURCES "${_native}/net/net_util.cpp" "${_native}/net/weather.cpp" "${_native}/net/stocks.cpp"
        "${_native}/net/maps.cpp" "${_native}/net/places.cpp" "${_native}/net/knowledge.cpp")
endif()

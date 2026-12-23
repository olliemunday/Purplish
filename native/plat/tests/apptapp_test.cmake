# apptapp_test: the portable Installer repository (net/apptapp.cpp, included by the test with a small catalog
# of its own) and no network. Apple builds use net/apptapp.mm, so there the test only says so; the top of
# apptapp_test.cpp says how to record its expected transcript from the .mm by hand.
if (NOT APPLE)
    set(PLAT_TEST_apptapp_test_SOURCES "${_native}/net/net_util.cpp")
endif()

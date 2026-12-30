# The event wiring of T26: kern/hostio.h over plat/linux/kqueue.cpp, and the API server's parent watch.
# Linux only: it races kicks, closes and resets, which the port's rules keep off the Mac.
if (NOT APPLE)
    set(PLAT_TEST_events_test_SOURCES "${_native}/host/api.cpp")
endif()

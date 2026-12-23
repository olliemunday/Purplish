# The socket wiring of T25: peer links (kern/host_sockinfo.cpp) and plat/sock_abi over real loopback
# sockets and the kqueue emulation. Linux only: on Apple the program just says so.
if (NOT APPLE)
    set(PLAT_TEST_net_test_SOURCES "${_native}/kern/host_sockinfo.cpp" "${_native}/host/perf_stub.cpp")
endif()

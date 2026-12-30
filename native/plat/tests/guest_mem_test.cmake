# The soft guest memory and kern/host_vm.h over plat/linux/alias.cpp (T20). Apple builds the test empty.
if (NOT APPLE)
    set(PLAT_TEST_guest_mem_test_SOURCES "${_native}/mem/guest_mem_soft.cpp" "${_native}/kern/host_vm.cpp" "${_native}/host/perf_stub.cpp")
endif()

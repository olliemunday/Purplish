# The real JIT pool (cpu/dual_map.cpp) under dynarmic. Build with IOS_USER_DUAL_MAP=ON (the default off Apple).
if (IOS_USER_DUAL_MAP)
    set(PLAT_TEST_jit_test_SOURCES "${_native}/cpu/dual_map.cpp" "${_native}/cpu/pcprof.cpp")
    set(PLAT_TEST_jit_test_LIBS dynarmic)
elseif (WIN32)   # x64: no pool, see plat/win/jit_pool.cpp
    set(PLAT_TEST_jit_test_LIBS dynarmic)
endif()

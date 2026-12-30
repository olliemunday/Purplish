# Off Apple, Linux and Android alike (included by linux.cmake and android.cmake).

# Mbed TLS (crypto for T10): its generated sources are committed, so compile library/ directly and
# skip its CMake project (which wants the framework submodule).
set(MBEDTLS_SRC "${CMAKE_CURRENT_LIST_DIR}/../../external-sources/mbedtls" CACHE PATH "Mbed TLS 3.6 tree")
file(GLOB _mbed "${MBEDTLS_SRC}/library/*.c")
if (NOT _mbed)
    message(FATAL_ERROR "Mbed TLS missing: git submodule update --init external-sources/mbedtls")
endif()
add_library(purplish_mbedtls STATIC EXCLUDE_FROM_ALL ${_mbed})
target_include_directories(purplish_mbedtls PUBLIC "${MBEDTLS_SRC}/include" PRIVATE "${MBEDTLS_SRC}/library")
target_compile_options(purplish_mbedtls PRIVATE -w)
# SHA-256 with the CPU's own instructions where it has them (checked at run time): unpacking an IPSW hashes a lot.
target_compile_definitions(purplish_mbedtls PRIVATE MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT)

# Stand-ins for Apple headers: ours only, never dynarmic's.
set(PURPLISH_COMPAT_DIR "${CMAKE_CURRENT_LIST_DIR}/../plat/linux/compat")

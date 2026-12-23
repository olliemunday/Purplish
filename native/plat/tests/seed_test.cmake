# seed_test: kern/seed.cpp and net/prefs.cpp without the rest of the core, with the same definitions as ios-user
# (the iOS 6 root certificates; the guest plugins when their .inc files are there: -DIOS_USER_GUEST_PREBUILT,
# or on a Mac a build folder where ios-user was built first).
set(PLAT_TEST_seed_test_SOURCES "${_native}/kern/seed.cpp" "${_native}/net/prefs.cpp" "${_native}/profile/profile.cpp")
if (APPLE)
    list(APPEND PLAT_TEST_seed_test_SOURCES "${_native}/plat/darwin/plist.cpp")
endif()
set(PLAT_TEST_seed_test_LIBS sqlite3)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(_st_inc "${CMAKE_BINARY_DIR}/seed_test_inc")
add_custom_command(OUTPUT "${_st_inc}/truststore.inc"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_st_inc}"
    COMMAND ${Python3_EXECUTABLE} -I "${_native}/tools/truststore/make_truststore.py" "${_native}/tools/truststore/roots.pem"
            "${_st_inc}/truststore.inc"
    DEPENDS "${_native}/tools/truststore/make_truststore.py" "${_native}/tools/truststore/roots.pem" VERBATIM)
list(APPEND PLAT_TEST_seed_test_SOURCES "${_st_inc}/truststore.inc")

set(_st_guest "")
if (IOS_USER_GUEST_PREBUILT)
    set(_st_guest "${IOS_USER_GUEST_PREBUILT}/inc")
elseif (EXISTS "${CMAKE_BINARY_DIR}/guest/purplishvd.inc")
    set(_st_guest "${CMAKE_BINARY_DIR}/guest")
endif()
# The target does not exist yet: finish it once plat.cmake has added it.
cmake_language(EVAL CODE "
    cmake_language(DEFER CALL target_include_directories seed_test PRIVATE [[${_st_inc}]] [[${_st_guest}]])
    cmake_language(DEFER CALL target_compile_definitions seed_test PRIVATE IOS_USER_ROOTCA=1)
")
if (_st_guest)
    cmake_language(DEFER CALL target_compile_definitions seed_test PRIVATE IOS_USER_GUEST_VD=1)
else()
    message(STATUS "seed_test: no guest plugin .inc files, those paths are left out")
endif()

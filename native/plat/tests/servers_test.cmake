# The two servers of apprt/shared, their zip reader and, off Apple, the libcurl range reader. On Apple, servers_test
# runs the CoreFoundation form and servers_test_portable the form Linux and Android get.
set(_shared "${_native}/../apprt/shared")
set(_servers "${_shared}/ipa_server.cpp" "${_shared}/store_server.cpp" "${_native}/ipsw/zip.cpp")
set_source_files_properties("${_shared}/ipa_server.cpp" "${_shared}/store_server.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native};${_native}/ipsw")
if (APPLE)
    set_source_files_properties("${_native}/ipsw/http_dev.mm" PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    list(APPEND _servers "${_native}/ipsw/http_dev.mm")
    set(_libs "-framework Foundation" "-framework CoreGraphics" "-framework CoreText" "-framework ImageIO" sqlite3 z)
    set(PLAT_TEST_servers_test_SOURCES ${_servers})
    set(PLAT_TEST_servers_test_LIBS ${_libs})
    add_executable(servers_test_portable EXCLUDE_FROM_ALL "${_native}/plat/tests/servers_test.cpp" ${_servers}
        "${_native}/plat/linux/plist.cpp")
    target_include_directories(servers_test_portable PRIVATE "${_native}")
    target_compile_definitions(servers_test_portable PRIVATE PURPLISH_SERVERS_PORTABLE)
    target_link_libraries(servers_test_portable PRIVATE "-framework CoreFoundation" ${_libs})
else()
    set(PLAT_TEST_servers_test_SOURCES ${_servers} "${_native}/ipsw/http_dev.cpp"
        "${_shared}/seed_apps.cpp" "${_shared}/jb_boot.cpp")
    set_source_files_properties("${_shared}/seed_apps.cpp" "${_shared}/jb_boot.cpp" PROPERTIES
        INCLUDE_DIRECTORIES "${_native};${_native}/ipsw")
    set(PLAT_TEST_servers_test_LIBS purplish_ipsw)
endif()

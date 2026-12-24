# install_queue_test: the Android app's install queue (plat/android/app_install.cpp) with a stand-in for the installer
# inside iOS. Linux only: it feeds broken IPAs to the zip and Mach-O readers, which is not done on a Mac.
if (NOT APPLE)
    set(_shared "${_native}/../apprt/shared")
    set(_iq "${_native}/plat/android/app_install.cpp" "${_shared}/ipa_server.cpp" "${_shared}/store_server.cpp"
        "${_shared}/seed_apps.cpp" "${_shared}/jb_boot.cpp")
    set_source_files_properties(${_iq} "${_native}/plat/tests/install_queue_test.cpp" PROPERTIES
        INCLUDE_DIRECTORIES "${_native};${_native}/ipsw;${_shared}")
    set(PLAT_TEST_install_queue_test_SOURCES ${_iq} "${_native}/ipsw/zip.cpp" "${_native}/ipsw/http_dev.cpp")
    set(PLAT_TEST_install_queue_test_LIBS purplish_ipsw)
endif()

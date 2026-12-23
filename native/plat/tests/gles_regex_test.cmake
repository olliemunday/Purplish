# gles_regex_test: mini-glib's GRegex, NSRegularExpression on Apple, gles/compat/miniglib/miniglib_regex.cpp elsewhere.
set(_mg "${_native}/gles/compat/miniglib")
if (APPLE)
    set(PLAT_TEST_gles_regex_test_SOURCES "${_mg}/miniglib.m")
    set_source_files_properties("${_mg}/miniglib.m" PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set(PLAT_TEST_gles_regex_test_LIBS "-framework Foundation")
else()
    set(PLAT_TEST_gles_regex_test_SOURCES "${_mg}/miniglib_portable.c" "${_mg}/miniglib_regex.cpp")
endif()

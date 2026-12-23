# gles_regex_test: mini-glib's GRegex, NSRegularExpression on Apple, gles/compat/miniglib/miniglib_regex.cpp elsewhere.
set(_mg "${_native}/gles/compat/miniglib")
set(PLAT_TEST_gles_regex_test_SOURCES "${_mg}/miniglib_portable.c")     # includes miniglib.m
if (APPLE)
    # As Objective-C by flag: the main build has no OBJC language (CMake would hand a .m to the C++ compiler).
    set_source_files_properties("${_mg}/miniglib_portable.c" PROPERTIES COMPILE_OPTIONS "-x;objective-c;-fobjc-arc")
    set(PLAT_TEST_gles_regex_test_LIBS "-framework Foundation")
else()
    list(APPEND PLAT_TEST_gles_regex_test_SOURCES "${_mg}/miniglib_regex.cpp")
endif()

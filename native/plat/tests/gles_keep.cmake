# gles_keep: threads that keep their host context current (see gles_keep.cpp). Links the GL host. (This file is read
# before add_subdirectory(gles): generator expressions.)
set(PLAT_TEST_gles_keep_SOURCES "${_native}/host/perf_stub.cpp")
set(PLAT_TEST_gles_keep_LIBS "$<TARGET_NAME_IF_EXISTS:ios_user_gles>")
set_source_files_properties("${_native}/plat/tests/gles_keep.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native};${_native}/gles;${_native}/gles/vendor")

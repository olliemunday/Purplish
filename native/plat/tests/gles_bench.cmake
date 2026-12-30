# gles_bench: the host cost of a guest GL trap (see gles_bench.cpp).
# (This file is read before add_subdirectory(gles), hence the generator expressions.)
set(PLAT_TEST_gles_bench_LIBS "$<TARGET_NAME_IF_EXISTS:ios_user_gles>")
set_source_files_properties("${_native}/plat/tests/gles_bench.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native}/gles;${_native}/gles/vendor"
    COMPILE_DEFINITIONS "$<$<NOT:$<TARGET_EXISTS:ios_user_gles>>:PURPLISH_NO_GLES>")

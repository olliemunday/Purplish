# gles_scenes: small frames through gles::Host, dumped as raw pixels and compared between hosts.
# Draws only with the GL host library (-DIOS_USER_GLES=ON); without it the program says so and exits 0.
# (This file is read before add_subdirectory(gles), hence the generator expressions.)
set(PLAT_TEST_gles_scenes_LIBS "$<TARGET_NAME_IF_EXISTS:ios_user_gles>")
set_source_files_properties("${_native}/plat/tests/gles_scenes.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native}/gles;${_native}/gles/vendor"
    COMPILE_DEFINITIONS "$<$<NOT:$<TARGET_EXISTS:ios_user_gles>>:PURPLISH_NO_GLES>")

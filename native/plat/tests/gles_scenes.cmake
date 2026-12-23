# gles_scenes: small frames through gles::Host, dumped as raw pixels and compared between hosts.
# Needs the GL host library: configure with -DIOS_USER_GLES=ON.
set(PLAT_TEST_gles_scenes_LIBS ios_user_gles)
set_source_files_properties("${_native}/plat/tests/gles_scenes.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native}/gles;${_native}/gles/vendor")

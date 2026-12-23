# gles_pvrtc: what decoded PVRTC textures cost and look like (see gles_pvrtc.cpp).
# (This file is read before add_subdirectory(gles), hence the generator expressions.)
set(PLAT_TEST_gles_pvrtc_LIBS "$<TARGET_NAME_IF_EXISTS:ios_user_gles>")
set_source_files_properties("${_native}/plat/tests/gles_pvrtc.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native}/gles;${_native}/gles/vendor"
    COMPILE_DEFINITIONS "$<$<NOT:$<TARGET_EXISTS:ios_user_gles>>:PURPLISH_NO_GLES>")

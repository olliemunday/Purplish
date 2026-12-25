# gles_surface_hold: GL bindings keep their surface's memory (see gles_surface_hold.cpp). Links the real guest
# memory, gfx's surfaces and the GL host. (This file is read before add_subdirectory(gles): generator expressions.)
set(PLAT_TEST_gles_surface_hold_SOURCES "${_native}/gfx/surface.cpp" "${_native}/host/perf_stub.cpp"
    "$<IF:$<BOOL:${IOS_USER_SOFTMEM}>,${_native}/mem/guest_mem_soft.cpp,${_native}/mem/guest_mem.cpp>"
    "${_native}/kern/host_vm.cpp")
set(PLAT_TEST_gles_surface_hold_LIBS "$<TARGET_NAME_IF_EXISTS:ios_user_gles>")
set_source_files_properties("${_native}/plat/tests/gles_surface_hold.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${_native}/gles;${_native}/gles/vendor")

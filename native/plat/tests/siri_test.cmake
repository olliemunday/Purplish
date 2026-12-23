# siri_test: the portable Siri stand-in (net/siri.cpp) against what net/siri.mm answered, with fake services
# (no network, no recognizer). With external-sources/speex it decodes speech too, as ios-user does. Apple
# builds use net/siri.mm, so there the test only says so; the top of siri_test.cpp says how to record its
# expected transcript from the .mm by hand.
if (NOT APPLE)
    set(PLAT_TEST_siri_test_SOURCES "${_native}/net/siri.cpp" "${_native}/net/net_util.cpp")
    set(_spxdir "${_native}/../external-sources/speex")
    if (EXISTS "${_spxdir}/libspeex/speex.c")   # CMakeLists.txt sets these files' flags and writes the types header
        foreach(_f bits cb_search exc_10_16_table exc_10_32_table exc_20_32_table exc_5_256_table exc_5_64_table
                exc_8_128_table filters gain_table gain_table_lbr hexc_10_32_table hexc_table high_lsp_tables lpc lsp
                lsp_tables_nb ltp modes modes_wb nb_celp quant_lsp sb_celp speex speex_callbacks stereo vbr vq window)
            list(APPEND PLAT_TEST_siri_test_SOURCES "${_spxdir}/libspeex/${_f}.c")
        endforeach()
        # libspeex's own files need the headers too: ios-user's include folders do not reach this program.
        set_property(SOURCE ${PLAT_TEST_siri_test_SOURCES} "${_native}/plat/tests/siri_test.cpp" APPEND PROPERTY
            INCLUDE_DIRECTORIES "${_spxdir}/include" "${CMAKE_CURRENT_BINARY_DIR}/speex" "${CMAKE_CURRENT_BINARY_DIR}/speex/speex")
        set_property(SOURCE "${_native}/net/siri.cpp" "${_native}/plat/tests/siri_test.cpp" APPEND PROPERTY
            COMPILE_DEFINITIONS IOS_USER_SPEEX=1)
    endif()
endif()

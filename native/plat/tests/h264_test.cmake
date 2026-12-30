# The video decoder test. Off Apple purplish_plat brings plat/linux/h264_ffmpeg.cpp; on Apple the test
# takes the VideoToolbox decoder when the tree has it, so both can dump the same clips.
if (APPLE)
    if (EXISTS "${_native}/media/h264_vt.cpp")
        set(PLAT_TEST_h264_test_SOURCES "${_native}/media/h264_vt.cpp")
        set(PLAT_TEST_h264_test_LIBS "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo")
    else()
        set_source_files_properties("${_native}/plat/tests/h264_test.cpp" PROPERTIES COMPILE_DEFINITIONS H264_TEST_NO_DECODER)
    endif()
endif()

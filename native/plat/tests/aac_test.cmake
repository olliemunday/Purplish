# The AAC decoder test. Off Apple purplish_plat brings plat/linux/aac_ffmpeg.cpp; on Apple the test takes
# the AudioToolbox decoder, so both can dump the same streams.
if (APPLE)
    set(PLAT_TEST_aac_test_SOURCES "${_native}/audio/aac_host.cpp")
    set(PLAT_TEST_aac_test_LIBS "-framework AudioToolbox")
endif()

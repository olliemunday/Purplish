# Sound out and in on Android's AAudio (audio/out_aaudio.cpp, in_aaudio.cpp) under the two ring sides. Elsewhere
# the program only says that it is for Android.
if (ANDROID)
    set(PLAT_TEST_aaudio_test_SOURCES "${_native}/audio/host_out.cpp" "${_native}/audio/out_aaudio.cpp"
        "${_native}/audio/host_in.cpp" "${_native}/audio/in_aaudio.cpp")
    # The test keeps each stream's error callback, to call it as AAudio does when a stream is gone, and can make
    # the timestamps fail.
    set(PLAT_TEST_aaudio_test_LIBS aaudio -Wl,--wrap=AAudioStreamBuilder_setErrorCallback
        -Wl,--wrap=AAudioStream_getTimestamp)
endif()

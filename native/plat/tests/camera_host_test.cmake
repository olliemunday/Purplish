# The still-image side of the camera off Apple (media/camera_host.cpp, FFmpeg). Linux only.
if (NOT APPLE)
    set(PLAT_TEST_camera_host_test_SOURCES "${_native}/media/camera_host.cpp")
endif()

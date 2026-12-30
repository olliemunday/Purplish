# Off Apple ("Linux"; Android reuses this). Every file a port task owns is already named here, so tasks
# edit their file and never CMake. Owner: T03, then the lead.
set(SRC_NET_SERVICES
    net/apptapp.cpp                                                       # T19e
    net/weather.cpp net/stocks.cpp                                        # T19a
    net/maps.cpp net/places.cpp                                           # T19b
    net/knowledge.cpp net/net_util.cpp                                    # T19c
    net/siri.cpp)                                                         # T19d
set(SRC_DISPLAY host/display_headless.cpp)                                # T16 adds host/display_sdl.cpp
set(SRC_PERF host/perf.cpp)
set(SRC_CAMERA_HOST media/camera_host.cpp)                                # T44
set(SRC_AUDIO_HOST audio/host_out.cpp audio/out_sdl.cpp audio/host_in.cpp audio/in_sdl.cpp)   # T16, T44 (AAC: plat/linux, T15)
if (ANDROID)   # what the app needs (plat/android/app.h); one owner each, so nobody edits CMake
    list(APPEND SRC_DISPLAY host/display_android.cpp host/sensors_android.cpp plat/android/app.cpp
        plat/android/app_install.cpp plat/android/jbme_event.cpp plat/android/speech.cpp)                                     # T70, T75, T70, T76
    set(SRC_CAMERA_HOST media/camera_android.cpp)                         # T75
    set(SRC_AUDIO_HOST audio/host_out.cpp audio/out_aaudio.cpp audio/host_in.cpp audio/in_aaudio.cpp)   # T71
endif()
set(SRC_OPTIONAL_GLOBS "kern/bsd_name[s].cpp")   # T05

# The platform library: what plat/*.h declares. Also what plat/tests programs link.
set(SRC_PLAT
    plat/linux/alias.cpp                                                  # T20
    plat/linux/jitmem.cpp plat/linux/meminfo.cpp                          # T21
    plat/linux/clock.cpp plat/linux/hostinfo.cpp                          # T05
    plat/linux/errno_map.cpp                                              # T22
    plat/linux/xattr.cpp                                                  # T24
    plat/linux/sock_abi.cpp                                               # T14
    plat/linux/kqueue.cpp                                                 # T13
    plat/linux/h264_ffmpeg.cpp plat/linux/aac_ffmpeg.cpp                  # T15
    plat/linux/plist.cpp                                                  # T11
    plat/crypto.cpp                                                       # T10
    plat/http.cpp)                                                        # T12

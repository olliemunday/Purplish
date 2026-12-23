# Off Apple ("Linux"; Android reuses this). Every file a port task owns is already named here, so tasks
# edit their file and never CMake. Owner: T03, then the lead.
set(SRC_NET_SERVICES
    net/apptapp.cpp                                                       # T19e
    net/weather.cpp net/stocks.cpp                                        # T19a
    net/maps.cpp net/places.cpp                                           # T19b
    net/knowledge.cpp                                                     # T19c
    net/siri.cpp)                                                         # T19d
set(SRC_DISPLAY host/display_headless.cpp)                                # T16 adds host/display_sdl.cpp
set(SRC_PERF host/perf_stub.cpp)
set(SRC_CAMERA_HOST media/camera_host.cpp)                                # T44
set(SRC_AUDIO_HOST audio/host_out_linux.cpp audio/host_in.cpp)            # T16, T44 (AAC: plat/linux, T15)
set(SRC_OPTIONAL_GLOBS "kern/bsd_name[s].cpp" "audio/host_out_rin[g].cpp" "audio/host_out_sd[l].cpp")   # T05, T16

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

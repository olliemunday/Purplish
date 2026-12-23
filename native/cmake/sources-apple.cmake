# Apple's platform-dependent sources, in the order they had in CMakeLists.txt. Owner: T03, then the lead.
set(SRC_NET_SERVICES net/apptapp.mm
    net/weather.mm net/stocks.mm net/maps.mm net/places.mm net/knowledge.mm net/siri.mm)
set(SRC_DISPLAY "$<IF:$<STREQUAL:${CMAKE_SYSTEM_NAME},iOS>,host/display_ios.mm,$<IF:$<BOOL:${IOS_USER_HOST_APP}>,host/display_macapp.mm,host/display.mm>>")
set(SRC_PERF host/perf.cpp)
set(SRC_CAMERA_HOST media/camera_host.mm)
set(SRC_AUDIO_HOST audio/aac_host.cpp audio/host_out.cpp audio/host_in.mm)
# Files that later port tasks add; picked up as soon as they exist (T05, T11, T16).
set(SRC_OPTIONAL_GLOBS "kern/bsd_name[s].cpp" "media/h264_v[t].cpp" "audio/host_out_rin[g].cpp" "plat/darwin/*.cpp")

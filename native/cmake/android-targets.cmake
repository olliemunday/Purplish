# Android, included last by CMakeLists.txt: the program (ios-user) and the app's library (libpurplish.so) are the
# same sources and settings. They are compiled twice: the program keeps the cheaper thread-local code of a PIE.
# main.cpp is built with main=ios_user_main; plat/android/entry.cpp is the way in for both.
set(_android "${CMAKE_CURRENT_LIST_DIR}/../plat/android")
target_sources(ios-user PRIVATE ${_android}/entry.cpp)

add_library(purplish_core SHARED EXCLUDE_FROM_ALL)
foreach(_p SOURCES INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS)
    get_target_property(_v ios-user ${_p})
    if (_v)
        set_property(TARGET purplish_core PROPERTY ${_p} "${_v}")
    endif()
endforeach()
target_sources(ios-user PRIVATE ${_android}/main_program.cpp)
target_sources(purplish_core PRIVATE ${_android}/tool_entry.cpp)   # purplish_tool_main
set_target_properties(purplish_core PROPERTIES OUTPUT_NAME purplish CXX_VISIBILITY_PRESET hidden
    LINK_DEPENDS "${_android}/exports.map")
# -z text: no text relocations, which Android refuses to load.
target_link_options(purplish_core PRIVATE "-Wl,--version-script=${_android}/exports.map" -Wl,-z,text -Wl,--no-undefined
    -Wl,-Bsymbolic)
# What plat/android/app.h's owners use: the window and the choreographer, sound, camera. All are in the NDK at API 30.
foreach(_t ios-user purplish_core)
    target_link_libraries(${_t} PRIVATE android nativewindow EGL GLESv2 aaudio camera2ndk mediandk log)
endforeach()

# Standalone: cmake -S native/ipsw -B ~/Developer/ios-ipsw-build -G Ninja && ninja -C ~/Developer/ios-ipsw-build
# For iOS, add purplish_ipsw to the app target (needs zlib, bz2; CommonCrypto + Foundation are in the SDK).
cmake_minimum_required(VERSION 3.20)
project(purplish_ipsw CXX OBJCXX)
set(CMAKE_CXX_STANDARD 17)
add_library(purplish_ipsw STATIC zip.cpp crypt.cpp udif.cpp hfsplus.cpp build.cpp http_dev.mm package.mm jailbreak.cpp)
target_include_directories(purplish_ipsw PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(purplish_ipsw PUBLIC z bz2 "-framework Foundation")
add_executable(ipsw2root tool.cpp)
target_link_libraries(ipsw2root PRIVATE purplish_ipsw)
set_source_files_properties(http_dev.mm package.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")   # ObjC++ files need ARC

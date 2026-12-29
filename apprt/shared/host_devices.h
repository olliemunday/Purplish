// Every firmware on every board the hosts can build: the rows of native/ipsw's table (ipsw::firmware_rows), with the
// name of each one's package folder. Plain C++, no state.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace purplish {

struct Device {
    std::string id;        // "ios6.1.3:n90ap": what ios-user --profile takes
    std::string os, board;   // "ios6.1.3", "n90ap"
    std::string product;   // "iPhone3,1"
    std::string version, build;   // "6.1.3", "10B329"
    std::string url, filename;    // Apple's (or the archive's) IPSW
    uint64_t ipsw_size = 0;
    std::string sha1;          // of Apple's file, where the firmware table's comments record it; else empty
    std::string unbuildable;   // why this build of Purplish cannot make a package of it; else empty (none now)
    std::string package;   // folder under the state folder, as the Mac and iPhone apps name it: "ios6-ipsw-n41ap"
};

std::vector<Device> devices();
// "ios6.1.3" (the OS's first board), "ios6.1.3:n41ap", any letter case in the board. False if unknown.
bool find_device(const std::string& profile, Device* out);
// By Apple's file name, the last part of a path or URL.
bool find_device_by_ipsw(const std::string& path, Device* out);
int version_major(const Device& d);   // 6 for "6.1.3", 10 for "10.3.3"

}  // namespace purplish

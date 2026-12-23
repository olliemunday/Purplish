// How much memory the process uses and the host has left. Implemented by T21
// (plat/linux/meminfo.cpp); Apple keeps host/memstat.cpp. Thread safe; false with host errno.
#pragma once
#include <cstdint>

namespace plat {
struct MemInfo {
    uint64_t footprint = 0;       // bytes: Pss + SwapPss (/proc/self/smaps_rollup), NOT RSS, which counts
                                  // an aliased page once per view
    uint64_t virtual_size = 0;    // bytes of address space mapped
    int64_t va_free = -1;         // bytes of address space left; -1 unknown
    int64_t ram_available = -1;   // bytes this process may still use (MemAvailable, or the limit
                                  // below minus footprint, whichever is smaller); -1 unknown
};
bool mem_info(MemInfo* out);      // costs a /proc read: poll at most a few times a second
// A budget for the whole process given by the front end (Android's memory class); 0 = none.
void set_ram_limit(uint64_t bytes);
}

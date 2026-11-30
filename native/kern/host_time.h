// Host Mach time without <mach/...> headers (their KERN_* macros clash with kern::ipc names).
#pragma once
#include <cstdint>

extern "C" uint64_t mach_absolute_time(void);
namespace kern {
struct HostTimebase { uint32_t numer, denom; };
}
extern "C" int mach_timebase_info(void* info);

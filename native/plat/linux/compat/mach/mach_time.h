// Stand-in: host counter at 24 MHz (125/3 ns per tick, as on arm64 Apple), from CLOCK_MONOTONIC.
// Defined in plat/linux/clock.cpp. Same clock as plat::ticks() (plat/clock.h).
#pragma once
#include <stdint.h>
#include <mach/mach.h>
typedef struct mach_timebase_info { uint32_t numer, denom; } mach_timebase_info_data_t, *mach_timebase_info_t;
#ifdef __cplusplus
extern "C" {
#endif
uint64_t mach_absolute_time(void);
kern_return_t mach_timebase_info(mach_timebase_info_t info);
#ifdef __cplusplus
}
#endif

// The Mach clock calls older code still makes (kern/host_time.h, compat <mach/mach_time.h>), on
// plat::ticks(). Complete; T05 may retire the callers.
#include "plat/clock.h"

extern "C" uint64_t mach_absolute_time(void) { return plat::ticks(); }
extern "C" int mach_timebase_info(void* info) {   // struct { uint32_t numer, denom; }
    ((uint32_t*)info)[0] = plat::kTickNumer;
    ((uint32_t*)info)[1] = plat::kTickDenom;
    return 0;
}

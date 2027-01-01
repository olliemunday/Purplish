// x64 has no shared code pool (cpu/dual_map.cpp): every guest thread's Jit owns its code. What callers ask of the pool.
#include <cstddef>

extern "C" size_t dynarmic_jit_reclaim(size_t) { return 0; }
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size) {
    *live = *high_water = *size = 0;
    return false;
}
extern "C" void purplish_jit_pool_trim(void) {}

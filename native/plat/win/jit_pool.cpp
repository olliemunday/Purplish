// x64 has no shared code pool (cpu/dual_map.cpp): every guest thread's Jit owns its code. What callers ask of the pool.
#include <cstddef>
#include <cstdint>
#include <initializer_list>

extern "C" size_t dynarmic_jit_reclaim(size_t) { return 0; }
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size) {
    *live = *high_water = *size = 0;
    return false;
}
extern "C" void purplish_jit_pool_trim(void) {}

// Hooks and counters of dynarmic's arm64 backend that the core refers to. Null and zero: not there.
extern "C" {
struct DynarmicPcacheBlock;   // dynarmic/backend/arm64/pcache.h
typedef uint64_t (*dynarmic_pcache_hash_fn)(void*, uint64_t, uint64_t);
void (*dynarmic_pcache_record)(int, const DynarmicPcacheBlock*) = nullptr;
const DynarmicPcacheBlock* (*dynarmic_pcache_find)(int, uint64_t, dynarmic_pcache_hash_fn, void*) = nullptr;
void (*dynarmic_perf_hook)(int, unsigned long long, unsigned long long, unsigned long long) = nullptr;
size_t dynarmic_jit_chunk_wanted() { return 0; }
void dynarmic_jit_pressure_stats(unsigned long long* a, unsigned long long* b, unsigned long long* c, unsigned long long* d,
                                 unsigned long long* e) {
    for (auto* p : {a, b, c, d, e}) if (p) *p = 0;
}
void dynarmic_jit_space_stats(size_t* a, size_t* b, size_t* c, size_t* d) {
    for (auto* p : {a, b, c, d}) if (p) *p = 0;
}
}

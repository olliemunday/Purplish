// host/perf.h off Apple: the profiler is off (host/perf.cpp uses Mach, os_signpost and sysctl).
// Every entry point exists and does nothing; `on` stays false. Owner: the lead.
#include <cstddef>

#include "host/perf.h"
#include "plat/clock.h"

namespace perf {
bool on = false;
void init() {}
void set_log_path(const char*) {}
uint64_t now_ns() { return plat::monotonic_ns(); }
void vsync_sent_slow(uint64_t) {}
void swap_begin_slow() {}
void swap_composed_slow() {}
void swap_presented_slow() {}
void present_copied_slow(uint64_t) {}
void shown_slow(uint64_t) {}
void host_tick_slow() {}
void vsync_stamp_slow(const void*, const char*, uint64_t, uint64_t) {}
void pace_present_slow(uint32_t, uint32_t, uint32_t) {}
uint32_t pace_lookup(uint32_t, uint32_t, uint32_t) { return 0; }
void pace_tag(uint32_t, uint32_t) {}
uint32_t pace_tag_get(uint32_t) { return 0; }
void pace_latch_slow(uint32_t, uint64_t) {}
void pace_swap_slow(uint32_t) {}
uint32_t pace_current() { return 0; }
void pace_shown_slow(uint32_t) {}
void pace_scan(bool, bool, uint64_t) {}
void pace_note(uint32_t, uint32_t) {}
void note(const char*) {}
void set_line_extra(void (*)(char* buf, size_t n)) {}
double t_s() {
    static const uint64_t t0 = plat::monotonic_ns();
    return (plat::monotonic_ns() - t0) * 1e-9;
}
uint64_t call_begin_slow(uint32_t) { return 0; }
void call_end_slow(uint64_t) {}
void set_call_key_slow(uint32_t) {}
uint32_t intern(const char*) { return 0; }
uint64_t wait_begin_slow(uint32_t) { return 0; }
void wait_end_slow(uint64_t) {}
void push_wait_label(uint32_t) {}
uint32_t pop_wait_label() { return 0; }
void set_call_namer(const char* (*)(uint32_t key, char* buf, size_t n)) {}
void jit_inval_request_slow(uint32_t, int, bool) {}
void fault_end_slow(uint64_t) {}
void io_end_slow(int, uint64_t) {}
void flush_exit() {}
}  // namespace perf

extern "C" {
double purplish_perf_t(void) { return perf::t_s(); }
void purplish_perf_usage(uint64_t* memory, uint64_t* jit_used, uint64_t* jit_size) { *memory = *jit_used = *jit_size = 0; }
// The weak GL hooks host/perf.cpp provides for builds without the GL host.
__attribute__((weak)) void (*gles_perf_hook)(uint64_t ns, int present, uint32_t slot) = nullptr;
__attribute__((weak)) void (*gles_pace_hook)(uint32_t base, uint32_t w, uint32_t h) = nullptr;
__attribute__((weak)) uint64_t gles_present_frames = 0;
__attribute__((weak)) const char* gles_perf_slot_name(unsigned, char*) { return nullptr; }
}

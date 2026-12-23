// T03 stub for sound output (audio/host_out.h; Apple: host_out.cpp): silent. Owner: T16.
#include "audio/host_out.h"
#include "plat/linux/stub.h"

namespace audio::host {
void start(int16_t*, uint32_t, uint32_t, uint64_t, double, uint32_t) { PLAT_STUB_ONCE("T16"); }
void open(uint32_t) {}
void stop() {}
void set_gain(float) {}
}

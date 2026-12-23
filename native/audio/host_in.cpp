// T03 stub for the host microphone (audio/host_out.h; Apple: host_in.mm): silence. Owner: T44.
#include "audio/host_out.h"
#include "plat/linux/stub.h"

namespace audio::host {
void capture_start(int16_t*, uint32_t, uint32_t, uint64_t, double) { PLAT_STUB_ONCE("T44"); }
void capture_stop() {}
bool capture_starting() { return false; }
void capture_set_boosted_path(bool) {}
void prepare_session() {}
}

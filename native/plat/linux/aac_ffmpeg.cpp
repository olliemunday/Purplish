// T03 stub for audio/aac_host.h. Owner: T15.
#include "audio/aac_host.h"
#include "plat/linux/stub.h"

namespace audio::aac {
Decoder* create(const Format&, const Format&, const void*, size_t) { PLAT_STUB_ONCE("T15"); return nullptr; }
int decode(Decoder*, const void*, uint32_t, uint32_t, std::vector<uint8_t>&) { return -1; }
void reset(Decoder*) {}
void destroy(Decoder*) {}
}

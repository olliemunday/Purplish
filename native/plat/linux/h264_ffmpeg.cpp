// T03 stub for media/h264_host.h. Owner: T15.
#include "media/h264_host.h"
#include "plat/linux/stub.h"

namespace media::h264 {
std::unique_ptr<Decoder> create_h264(const std::vector<Nal>&, const std::vector<Nal>&, int) { PLAT_STUB_ONCE("T15"); return nullptr; }
std::unique_ptr<Decoder> create_mpeg4(const uint8_t*, size_t, uint32_t, uint32_t) { PLAT_STUB_ONCE("T15"); return nullptr; }
}

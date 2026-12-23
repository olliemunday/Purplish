// T03 stub for the host camera (media/camera.h; Apple: camera_host.mm): no camera. Owner: T44.
#include "media/camera.h"
#include "plat/linux/stub.h"

namespace media::camera {
bool start(bool, int, int) { PLAT_STUB_ONCE("T44"); return false; }
void stop() {}
bool frame(int, int, std::vector<uint8_t>&, std::vector<uint8_t>&) { return false; }
bool jpeg(const uint8_t*, size_t, const uint8_t*, size_t, int, int, bool, float, std::vector<uint8_t>&) { PLAT_STUB_ONCE("T44"); return false; }
bool decode(const uint8_t*, size_t, int, int, std::vector<uint8_t>&) { PLAT_STUB_ONCE("T44"); return false; }
}

// The guest's camera (media/camera.cpp) and the host picture source behind it (media/camera_host.mm).
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

namespace gfx { class Gfx; }

namespace media {
// Moving colour bars as '420v': the picture when there is no host camera (media/camera.cpp).
void testPattern(int w, int h, uint32_t n, bool front, std::vector<uint8_t>& y, std::vector<uint8_t>& uv);

// Registers AppleH1CamIn on profiles with a guest capture plugin (profile::camera_plugin), AppleJPEGDriver on those
// and every other iOS 6 profile.
void registerCamera(std::shared_ptr<gfx::Gfx> g);

namespace camera {
// Starts the host camera. False: none to use (the caller shows a test pattern).
bool start(bool front, int w, int h);
void stop();
// The newest picture scaled to fill w x h, as '420v' (Y, then interleaved CbCr). False: none yet.
bool frame(int w, int h, std::vector<uint8_t>& y, std::vector<uint8_t>& uv);
// A picture as a JPEG file: bi-planar 4:2:0, or with uv null 4:2:2 'yuvs' (Y Cb Y Cr) in `y`.
bool jpeg(const uint8_t* y, size_t yRow, const uint8_t* uv, size_t uvRow, int w, int h, bool fullRange, float quality,
          std::vector<uint8_t>& out);
// A JPEG file decoded and scaled to fill w x h, as R,G,B,X bytes (w * 4 per row). False: not a picture ImageIO reads.
bool decode(const uint8_t* file, size_t len, int w, int h, std::vector<uint8_t>& rgbx);
}  // namespace camera
}  // namespace media

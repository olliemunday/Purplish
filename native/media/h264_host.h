// Host video decoder for the VXD390 stand-in (media/vxd.cpp). T05 moves the VideoToolbox code behind
// this (media/h264_vt.cpp); T15 implements plat/linux/h264_ffmpeg.cpp. Despite the name it also does
// MPEG-4 Part 2. Synchronous: decode() returns the picture of the access unit given, in decode order
// (no reordering delay). A Decoder belongs to one thread at a time.
// Errors: create_* returns null, decode() returns false (both log).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace media::h264 {
// NV12, BT.601 video range ('420v'): plane 0 Y, plane 1 interleaved CbCr at half height and width.
struct Frame {
    const uint8_t* plane[2] = {};
    size_t stride[2] = {};
    uint32_t width = 0, height = 0;   // of the luma plane
};
using Nal = std::vector<uint8_t>;
class Decoder {
public:
    virtual ~Decoder() = default;
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;
    // au: H.264 = one access unit, each NAL behind a big-endian length of nal_length_size bytes;
    // MPEG-4 = one VOP. *out stays valid until the next decode() or destruction.
    virtual bool decode(const uint8_t* au, size_t n, Frame* out) = 0;
};
std::unique_ptr<Decoder> create_h264(const std::vector<Nal>& sps, const std::vector<Nal>& pps, int nal_length_size);
// vol: the VOS/VO/VOL headers (DecoderSpecificInfo).
std::unique_ptr<Decoder> create_mpeg4(const uint8_t* vol, size_t n, uint32_t width, uint32_t height);
}

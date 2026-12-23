// Checks a guest's control message buffer before it reaches the host's sendmsg. The host kernel
// must never see a malformed one: an SCM_RIGHTS message whose length is not whole fds passes
// unp_internalize and then panics the host in recvmsg ("cp_size > buflen", uipc_syscalls.c; seen
// on macOS 27.2). Also keeps the fd rewrite in sys_sendmsg inside the buffer.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace kern::cmsg {
constexpr uint32_t kHdr = 12;            // Darwin cmsghdr {len, level, type}, 4-byte aligned, ILP32 and LP64
constexpr uint32_t kMaxControl = 2048;   // sockargs() refuses more than MCLBYTES
constexpr uint32_t kSolSocket = 0xffff, kScmRights = 1;

enum class Check {
    Ok,
    Invalid,   // EINVAL
    Drop,      // rights message with no fds: carries nothing, so send without it
};

inline Check check_send(const uint8_t* p, size_t n) {
    if (n < kHdr || n > kMaxControl) return Check::Invalid;   // sendit(), sockargs()
    // A last header that no longer fits ends the walk, as M_NXT_CMSGHDR does.
    for (size_t off = 0; n - off >= kHdr;) {
        uint32_t h[3];
        std::memcpy(h, p + off, sizeof h);
        const uint32_t len = h[0];
        if (len < kHdr || len > n - off) return Check::Invalid;
        if (h[1] == kSolSocket && h[2] == kScmRights) {
            if (off != 0 || len != n) return Check::Invalid;   // unp_internalize: it is the whole buffer
            if ((len - kHdr) % 4) return Check::Invalid;       // the panic case
            return len == kHdr ? Check::Drop : Check::Ok;
        }
        const size_t step = ((size_t)len + 3) & ~(size_t)3;
        if (step >= n - off) break;
        off += step;
    }
    return Check::Ok;
}

// How many fds of a received SCM_RIGHTS message lie inside the `avail` bytes that follow its
// header. A truncated receive (MSG_CTRUNC) keeps the original cmsg_len.
inline size_t rights_count(uint32_t cmsg_len, size_t avail) {
    const size_t want = cmsg_len > kHdr ? (cmsg_len - kHdr) / 4 : 0;
    return want < avail / 4 ? want : avail / 4;
}
}

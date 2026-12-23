// Apple side of plat/sock_abi.h: the guest and host ABI are the same. Included only from there.
#pragma once
#include <cerrno>
#include <cstring>

namespace plat::sock {
inline int family_to_host(int g) { return g; }
inline int family_to_guest(int h) { return h; }
inline bool sockopt_to_host(int gl, int gn, int* hl, int* hn) { *hl = gl; *hn = gn; return true; }
inline int msg_flags_to_host(int g, int* unsupported) { if (unsupported) *unsupported = 0; return g; }
inline int msg_flags_to_guest(int h) { return h; }
inline short poll_to_host(short g) { return g; }
inline short poll_to_guest(short h) { return h; }
inline bool addr_to_host(const void* g, uint32_t glen, sockaddr_storage* out, socklen_t* outlen) {
    if (glen < 2 || glen > sizeof *out) { errno = EINVAL; return false; }
    memset(out, 0, sizeof *out);
    memcpy(out, g, glen);
    *outlen = glen;
    return true;
}
inline uint32_t addr_to_guest(const sockaddr* h, socklen_t hlen, void* g, uint32_t cap) {
    memcpy(g, h, hlen < cap ? hlen : cap);
    return hlen;
}
inline int control_to_host(const void* g, size_t glen, std::vector<uint8_t>& out, const FdMap& map) {
    out.assign((const uint8_t*)g, (const uint8_t*)g + glen);
    for (size_t off = 0; off + sizeof(cmsghdr) <= out.size();) {
        cmsghdr* c = (cmsghdr*)(out.data() + off);
        if (c->cmsg_len < sizeof(cmsghdr) || off + c->cmsg_len > out.size()) break;
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            int* fds = (int*)CMSG_DATA(c);
            for (size_t i = 0; i < (c->cmsg_len - sizeof(cmsghdr)) / 4; i++)
                if ((fds[i] = map(fds[i])) < 0) return EBADF;
        }
        off += (c->cmsg_len + 3) & ~3u;
    }
    return 0;
}
inline size_t control_to_guest(const msghdr& h, void* g, size_t cap, const FdMap& map, bool* truncated) {
    for (cmsghdr* c = CMSG_FIRSTHDR(&h); c; c = CMSG_NXTHDR((msghdr*)&h, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        int* fds = (int*)CMSG_DATA(c);
        for (size_t i = 0; i < (c->cmsg_len - sizeof(cmsghdr)) / 4; i++) fds[i] = map(fds[i]);
    }
    const size_t n = h.msg_controllen < cap ? h.msg_controllen : cap;
    if (n) memcpy(g, h.msg_control, n);
    if (truncated) *truncated = n < h.msg_controllen || (h.msg_flags & MSG_CTRUNC);
    return n;
}
}

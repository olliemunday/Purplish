// Apple side of plat/sock_abi.h: the guest and host ABI are the same. Included only from there.
#pragma once
#include <cerrno>
#include <cstring>
#include <sys/time.h>
#include <unistd.h>

namespace plat::sock {
inline int family_to_host(int g) { return g; }
inline int family_to_guest(int h) { return h; }
inline bool sockopt_to_host(int gl, int gn, int* hl, int* hn) { *hl = gl; *hn = gn; return true; }
inline int msg_flags_to_host(int g, int* unsupported) { if (unsupported) *unsupported = 0; return g; }
inline int msg_flags_to_guest(int h) { return h; }
inline short poll_to_host(short g) { return g; }
inline short poll_to_guest(short h) { return h; }
inline bool addr_to_host(const void* g, uint32_t glen, sockaddr_storage* out, socklen_t* outlen) {
    // xnu getsockaddr takes up to 255 bytes (lockdown_connect passes 210); only sockaddr_storage is kept.
    if (glen > 255) { errno = ENAMETOOLONG; return false; }
    if (glen < 2) { errno = EINVAL; return false; }
    if (glen > sizeof *out) glen = sizeof *out;
    memset(out, 0, sizeof *out);
    memcpy(out, g, glen);
    *outlen = glen;
    return true;
}
inline uint32_t addr_to_guest(const sockaddr* h, socklen_t hlen, void* g, uint32_t cap) {
    if (g && hlen && cap) memcpy(g, h, hlen < cap ? hlen : cap);
    return hlen;
}
// NEVER hand the host kernel an unchecked guest control buffer. Reading xnu: unp_internalize accepts an
// SCM_RIGHTS message whose length is not a multiple of 4 (13, 14, 15 ...), and copyout_control then panics
// on receive ("cp_size > buflen"). A macOS host did panic with that text while such messages were being
// sent (2026-12-23). Refused here with EINVAL, as are the lengths xnu itself refuses.
inline int control_to_host(const void* g, size_t glen, std::vector<uint8_t>& out, const FdMap& map) {
    out.clear();
    if (!glen) return 0;
    if (!g || glen < sizeof(cmsghdr) || glen > kGuestControlMax) return EINVAL;
    out.assign((const uint8_t*)g, (const uint8_t*)g + glen);
    for (size_t off = 0; glen - off >= sizeof(cmsghdr);) {
        cmsghdr c;
        memcpy(&c, out.data() + off, sizeof c);
        if (c.cmsg_len < sizeof c || c.cmsg_len > glen - off) { out.clear(); return EINVAL; }
        if (c.cmsg_level == SOL_SOCKET && c.cmsg_type == SCM_RIGHTS) {
            if (off || c.cmsg_len != glen || (c.cmsg_len & 3)) { out.clear(); return EINVAL; }
            for (size_t at = sizeof c; at < c.cmsg_len; at += 4) {
                int fd;
                memcpy(&fd, out.data() + at, 4);
                if ((fd = map(fd)) < 0) { out.clear(); return EBADF; }
                memcpy(out.data() + at, &fd, 4);
            }
        }
        const size_t step = (c.cmsg_len + 3) & ~(size_t)3;
        if (step >= glen - off) break;
        off += step;
    }
    return 0;
}
// Descriptors that do not fit in `cap` are closed, and the rights message's length says what was
// delivered. Give recvmsg a host buffer larger than the guest's: descriptors xnu cuts off are lost.
inline size_t control_to_guest(const msghdr& h, void* g, size_t cap, const FdMap& map, bool* truncated) {
    const uint8_t* in = (const uint8_t*)h.msg_control;
    const size_t total = in ? h.msg_controllen : 0;
    if (!g) cap = 0;
    size_t n = total < cap ? total : cap;
    if (n) memcpy(g, in, n);
    for (size_t off = 0; off < total && total - off >= sizeof(cmsghdr);) {
        cmsghdr c;
        memcpy(&c, in + off, sizeof c);
        if (c.cmsg_len < sizeof c) break;
        const size_t len = c.cmsg_len < total - off ? c.cmsg_len : total - off;
        if (c.cmsg_level == SOL_SOCKET && c.cmsg_type == SCM_RIGHTS) {
            const size_t nfds = (len - sizeof c) / 4;
            const bool header = off + sizeof c <= n;
            size_t fit = header ? (n - off - sizeof c) / 4 : 0;
            if (fit > nfds) fit = nfds;
            for (size_t i = 0; i < nfds; i++) {
                int fd;
                memcpy(&fd, in + off + sizeof c + 4 * i, 4);
                if (i >= fit) { close(fd); continue; }
                fd = map(fd);
                memcpy((uint8_t*)g + off + sizeof c + 4 * i, &fd, 4);
            }
            if (header && fit < nfds) {
                c.cmsg_len = (socklen_t)(sizeof c + 4 * fit);
                memcpy((uint8_t*)g + off, &c, sizeof c);
                n = off + c.cmsg_len;
                if (truncated) *truncated = true;
                return n;
            }
        }
        off += (len + 3) & ~(size_t)3;
    }
    if (truncated) *truncated = (n < total && cap) || (h.msg_flags & MSG_CTRUNC);
    return n;
}
inline size_t control_to_guest_abi(const msghdr& h, void* g, size_t cap, const FdMap& map, bool* truncated, bool) {
    return control_to_guest(h, g, cap, map, truncated);
}
// Option values are the host's, except struct timeval for a 32-bit guest (8 bytes, the host's is 16).
inline bool opt_is_timeval32(int level, int name, const OptCtx& c) {
    return !c.is64 && level == SOL_SOCKET && (name == SO_SNDTIMEO || name == SO_RCVTIMEO);
}
inline int opt_set_to_host(int level, int name, const void* gval, uint32_t glen, const OptCtx& ctx, HostOpt* out) {
    out->level = level;
    out->name = name;
    out->len = glen;
    out->ext = gval;
    if (!opt_is_timeval32(level, name, ctx)) return 0;
    int32_t g[2];
    if (glen != sizeof g) return EINVAL;
    memcpy(g, gval, sizeof g);
    timeval tv{};
    tv.tv_sec = g[0];
    tv.tv_usec = g[1];
    memcpy(out->val, &tv, sizeof tv);
    out->len = sizeof tv;
    out->ext = nullptr;
    return 0;
}
inline int opt_get_query(int level, int name, const OptCtx&, OptQuery* q) {
    *q = OptQuery{level, name, kOptValueMax, 0};
    return 0;
}
inline int opt_value_to_guest(int level, int name, const void* hval, socklen_t hlen, const OptCtx& ctx, void* gval,
                              uint32_t cap, uint32_t* glen) {
    int32_t g[2];
    if (opt_is_timeval32(level, name, ctx) && hlen >= sizeof(timeval)) {
        timeval tv;
        memcpy(&tv, hval, sizeof tv);
        g[0] = (int32_t)tv.tv_sec;
        g[1] = (int32_t)tv.tv_usec;
        hval = g;
        hlen = sizeof g;
    }
    const uint32_t n = hlen < cap ? (uint32_t)hlen : cap;
    if (n && gval) memcpy(gval, hval, n);
    if (glen) *glen = n;
    return 0;
}
}

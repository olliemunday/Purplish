// What plat/sock_abi.h cannot say with numbers alone: option VALUES, the guest's pointer size in control
// messages, and recvmsg's msg_flags. Proposed addition to plat/sock_abi.h (T14); kept apart until the lead
// approves it. Off Apple only: on Apple the guest ABI is the host's. Pure converters, no host calls (the
// caller keeps its hostio:: calls). Thread safe. Errors are HOST errno values.
#pragma once
#include "plat/sock_abi.h"

namespace plat::sock {

struct OptCtx {
    bool is64 = false;   // arm64 guest: struct timeval is 16 bytes
    int domain = 0;      // guest AF_ of the socket: AF_UNIX makes level 0 SOL_LOCAL, not IPPROTO_IP
};

// opt_set_to_host / opt_get_query: the option is accepted and there is no host call to make.
constexpr int kOptIgnore = -1;

struct HostOpt {
    int level = 0, name = 0;
    socklen_t len = 0;
    alignas(8) uint8_t val[64] = {};
};

// Guest setsockopt -> host setsockopt(fd, out->level, out->name, out->val, out->len).
// 0: make that call. kOptIgnore: report success. Else fail (ENOPROTOOPT, EINVAL, EDOM).
int opt_set_to_host(int glevel, int gname, const void* gval, uint32_t glen, const OptCtx&, HostOpt* out);

struct OptQuery {
    int level = 0, name = 0;
    socklen_t len = 0;           // host buffer size to pass to getsockopt
    unsigned long ioctl = 0;     // non-zero: call ioctl(fd, ioctl, &int) instead, len is 4
};

// Which host call answers a guest getsockopt. 0: make it. kOptIgnore: make none, pass len 0 to
// opt_value_to_guest. Else fail.
int opt_get_query(int glevel, int gname, const OptCtx&, OptQuery* q);

// The host answer in the guest's layout and meaning. Writes min(cap, size) bytes to gval and that
// count to *glen (xnu sooptcopyout). 0 or errno.
int opt_value_to_guest(int glevel, int gname, const void* hval, socklen_t hlen, const OptCtx&, void* gval, uint32_t cap,
                       uint32_t* glen);

// Host msg_control size for recvmsg, whatever the guest's controllen is: host headers are wider than
// the guest's, and control_to_guest does the guest-sized truncation itself.
constexpr size_t kHostControlCap = 4096;

// xnu sockargs: a control buffer above one cluster is EINVAL.
constexpr size_t kGuestControlMax = 2048;

// control_to_guest with the guest's pointer size (SCM_TIMESTAMP carries a struct timeval). The
// contract's control_to_guest is this with is64 = false.
size_t control_to_guest_abi(const msghdr& host, void* guest, size_t cap, const FdMap& fd_to_guest, bool* truncated,
                            bool is64);

// recvmsg's out msg_flags as xnu builds them: the caller's input flags stay set (xnu recvit starts from
// uap->flags). Take MSG_CTRUNC for the guest from control_to_guest's `truncated` as well.
inline int recv_flags_to_guest(int guest_in, int host_out) { return guest_in | msg_flags_to_guest(host_out); }

}  // namespace plat::sock

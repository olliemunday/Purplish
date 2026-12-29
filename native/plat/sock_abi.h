// Guest (Darwin) <-> host socket ABI. Implemented by T14 (plat/linux/sock_abi.cpp), wired in by T25.
// On Apple the guest ABI is the host's: identity inlines. Guest layouts and numbers: kern/guest_abi.h.
// Pure and thread safe (FdMap is called on the caller's thread). Errors: false / -1 / a HOST errno.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <sys/socket.h>
#include <vector>

namespace plat::sock {
// A listening TCP socket that only this machine's own programs can reach: the kernel drops what comes from another
// address, so to the network the port does not answer. The guest sees no difference. False: errno says why.
bool local_only(int hfd);
int family_to_host(int guest);                       // AF_*; -1 unknown
int family_to_guest(int host);
bool sockopt_to_host(int glevel, int gname, int* hlevel, int* hname);   // false: no host equivalent
int msg_flags_to_host(int guest, int* unsupported);  // MSG_*; guest bits with no host meaning -> *unsupported
int msg_flags_to_guest(int host);
short poll_to_host(short guest);                     // POLLWRNORM / POLLWRBAND differ
short poll_to_guest(short host);
// Guest sockaddr (sa_len, sa_family) to host. AF_UNIX paths are copied as they are (the caller maps
// guest paths to host paths first). False: too short or unknown family (errno set).
bool addr_to_host(const void* guest, uint32_t glen, sockaddr_storage* out, socklen_t* outlen);
// Writes at most cap bytes; returns the full guest length.
uint32_t addr_to_guest(const sockaddr* host, socklen_t hlen, void* guest, uint32_t cap);
// Control messages (guest cmsghdr is 12 bytes, 4-byte aligned). SCM_RIGHTS fds go through the map;
// -1 from fd_to_host fails the call with EBADF. fd_to_guest takes ownership of each host fd it is given.
using FdMap = std::function<int(int)>;
constexpr size_t kGuestControlMax = 2048;   // xnu sockargs: a bigger control buffer is EINVAL
// Host msg_control size for recvmsg, whatever the guest's controllen is: host headers may be wider, and
// control_to_guest does the guest-sized truncation itself.
constexpr size_t kHostControlCap = 4096;
int control_to_host(const void* guest, size_t glen, std::vector<uint8_t>& out, const FdMap& fd_to_host);   // 0 or errno
size_t control_to_guest(const msghdr& host, void* guest, size_t cap, const FdMap& fd_to_guest, bool* truncated);
// The same with the guest's pointer size (SCM_TIMESTAMP carries a struct timeval); control_to_guest is
// is64 = false. Apple copies the host's timestamp unchanged.
size_t control_to_guest_abi(const msghdr& host, void* guest, size_t cap, const FdMap& fd_to_guest, bool* truncated,
                            bool is64);
// recvmsg's out msg_flags as xnu builds them: the caller's input flags stay set. Take MSG_CTRUNC for the
// guest from control_to_guest's `truncated` as well.
inline int recv_flags_to_guest(int guest_in, int host_out) { return guest_in | msg_flags_to_guest(host_out); }

// Option VALUES. Converters only: the caller keeps its own setsockopt / getsockopt / ioctl calls.
struct OptCtx {
    bool is64 = false;   // arm64 guest: struct timeval is 16 bytes
    int domain = 0;      // guest AF_ of the socket: AF_UNIX makes level 0 SOL_LOCAL, not IPPROTO_IP
};
constexpr int kOptIgnore = -1;          // accepted, and there is no host call to make
constexpr size_t kOptValueMax = 512;    // a host value buffer of this size fits any OptQuery::len
struct HostOpt {
    int level = 0, name = 0;
    socklen_t len = 0;
    const void* ext = nullptr;   // set when the guest's own bytes are passed through
    alignas(8) uint8_t val[64] = {};
    const void* data() const { return ext ? ext : val; }
};
// Guest setsockopt -> setsockopt(fd, out->level, out->name, out->data(), out->len).
// 0: make that call. kOptIgnore: report success. Else fail with that errno.
int opt_set_to_host(int glevel, int gname, const void* gval, uint32_t glen, const OptCtx&, HostOpt* out);
struct OptQuery {
    int level = 0, name = 0;
    socklen_t len = 0;         // host buffer size to pass to getsockopt
    unsigned long ioctl = 0;   // non-zero: call ioctl(fd, ioctl, &int) instead; the value's length is 4
};
// Which host call answers a guest getsockopt. 0: make it. kOptIgnore: make none, and pass length 0 to
// opt_value_to_guest. Else fail.
int opt_get_query(int glevel, int gname, const OptCtx&, OptQuery* q);
// The host answer in the guest's layout and meaning: writes min(cap, size) bytes and that count to *glen.
int opt_value_to_guest(int glevel, int gname, const void* hval, socklen_t hlen, const OptCtx&, void* gval,
                       uint32_t cap, uint32_t* glen);
}
#ifdef __APPLE__
#include "plat/darwin/sock_abi_inline.h"
#endif

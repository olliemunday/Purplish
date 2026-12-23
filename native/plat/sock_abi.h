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
int control_to_host(const void* guest, size_t glen, std::vector<uint8_t>& out, const FdMap& fd_to_host);   // 0 or errno
size_t control_to_guest(const msghdr& host, void* guest, size_t cap, const FdMap& fd_to_guest, bool* truncated);
}
#ifdef __APPLE__
#include "plat/darwin/sock_abi_inline.h"
#endif

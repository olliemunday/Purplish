// T03 stub for plat/sock_abi.h. Owner: T14.
#include "plat/sock_abi.h"
#include "plat/linux/stub.h"

namespace plat::sock {
int family_to_host(int) { PLAT_STUB_ABORT("T14"); }
int family_to_guest(int) { PLAT_STUB_ABORT("T14"); }
bool sockopt_to_host(int, int, int*, int*) { PLAT_STUB_ABORT("T14"); }
int msg_flags_to_host(int, int*) { PLAT_STUB_ABORT("T14"); }
int msg_flags_to_guest(int) { PLAT_STUB_ABORT("T14"); }
short poll_to_host(short) { PLAT_STUB_ABORT("T14"); }
short poll_to_guest(short) { PLAT_STUB_ABORT("T14"); }
bool addr_to_host(const void*, uint32_t, sockaddr_storage*, socklen_t*) { PLAT_STUB_ABORT("T14"); }
uint32_t addr_to_guest(const sockaddr*, socklen_t, void*, uint32_t) { PLAT_STUB_ABORT("T14"); }
int control_to_host(const void*, size_t, std::vector<uint8_t>&, const FdMap&) { PLAT_STUB_ABORT("T14"); }
size_t control_to_guest(const msghdr&, void*, size_t, const FdMap&, bool*) { PLAT_STUB_ABORT("T14"); }
}

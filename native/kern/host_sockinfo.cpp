// Host kernel socket ids for AF_UNIX peer credentials (kern/bsd_net.cpp peer_opt). Own file:
// libproc.h brings Mach macros that clash with kern/ipc names.
#include <cstdint>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#include <unistd.h>
#endif

namespace kern {
// so = this socket's id (soi_so), conn = the connected peer's id (unsi_conn_so; 0 if none / not AF_UNIX).
bool host_sockinfo(int hfd, uint64_t* so, uint64_t* conn) {
#ifdef __APPLE__
    socket_fdinfo si{};
    if (proc_pidfdinfo(getpid(), hfd, PROC_PIDFDSOCKETINFO, &si, sizeof si) != (int)sizeof si) return false;
    if (so) *so = si.psi.soi_so;
    if (conn) *conn = si.psi.soi_kind == SOCKINFO_UN ? si.psi.soi_proto.pri_un.unsi_conn_so : 0;
    return true;
#else
    (void)hfd; (void)so; (void)conn;
    return false;
#endif
}
}  // namespace kern

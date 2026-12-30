// Host kernel socket ids for AF_UNIX peer credentials (kern/bsd_net.cpp peer_opt). Own file:
// libproc.h brings Mach macros that clash with kern/ipc names.
// Nothing else asks about sockets: the guest's proc_pidfdinfo (kern/proc.cpp) answers files only.
#include <cstdint>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#include <unistd.h>
#else
// Linux tells a process neither a socket's peer (that needs netlink sock_diag, which Android refuses
// to apps) nor who connected (SO_PEERCRED names the emulator for every guest task). Both ends are in
// this process, so the links are recorded here: the id is the socket's inode (the same through dup and
// SCM_RIGHTS), a socketpair is linked at once, and a connector is found by its socket name, one it
// is given (autobind, an abstract name) before connect() if it has none. No /proc, no netlink.
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#endif

namespace kern {
#ifndef __APPLE__
namespace {
std::mutex g_mu;
std::unordered_map<uint64_t, uint64_t> g_link;            // socket id -> its peer's id
std::unordered_map<std::string, uint64_t> g_listeners;    // AF_UNIX name -> the socket listening on it
std::unordered_map<std::string, uint64_t> g_connecting;   // a connector's name -> it, until accepted

uint64_t id_of(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode) ? (uint64_t)st.st_ino : 0;
}
// A path (up to its NUL) or an abstract name (all its bytes); empty: unnamed.
std::string name_of(const sockaddr* a, socklen_t len) {
    const size_t off = offsetof(sockaddr_un, sun_path);
    if (len <= off || a->sa_family != AF_UNIX) return {};
    const char* p = (const char*)a + off;
    const size_t n = len - off;
    return std::string(p, p[0] ? strnlen(p, n) : n);
}
std::string local_name(int fd) {
    sockaddr_un u{};
    socklen_t l = sizeof u;
    if (getsockname(fd, (sockaddr*)&u, &l)) return {};
    return name_of((const sockaddr*)&u, l);
}
}  // namespace

void sock_peer_forget(int hfd) {
    const uint64_t id = id_of(hfd);
    std::lock_guard<std::mutex> g(g_mu);
    g_link.erase(id);
}
void sock_peer_pair(int a, int b) {
    const uint64_t x = id_of(a), y = id_of(b);
    if (!x || !y) return;
    std::lock_guard<std::mutex> g(g_mu);
    g_link[x] = y;
    g_link[y] = x;
}
void sock_peer_listen(int hfd) {
    const uint64_t id = id_of(hfd);
    const std::string n = local_name(hfd);
    if (!id || n.empty()) return;
    std::lock_guard<std::mutex> g(g_mu);
    g_listeners[n] = id;
}
// Before connect(). True: recorded, so call sock_peer_connect_failed if it fails. Stream sockets only
// (XNU has no peer credentials for datagrams), and not one that is already connected.
bool sock_peer_connecting(int hfd, const sockaddr* to, socklen_t tolen) {
    int type = 0;
    socklen_t tl = sizeof type;
    if (getsockopt(hfd, SOL_SOCKET, SO_TYPE, &type, &tl) || (type != SOCK_STREAM && type != SOCK_SEQPACKET)) return false;
    sockaddr_storage peer;
    socklen_t pl = sizeof peer;
    if (getpeername(hfd, (sockaddr*)&peer, &pl) == 0) return false;
    std::string mine = local_name(hfd);
    if (mine.empty()) {
        sockaddr_un u{};
        u.sun_family = AF_UNIX;
        if (bind(hfd, (const sockaddr*)&u, sizeof(sa_family_t))) return false;   // Linux autobind
        mine = local_name(hfd);
    }
    const uint64_t id = id_of(hfd);
    if (!id || mine.empty()) return false;
    std::lock_guard<std::mutex> g(g_mu);
    g_connecting[mine] = id;
    // Until the server accepts, the peer is the listener (XNU gives the client its credentials).
    if (auto it = g_listeners.find(name_of(to, tolen)); it != g_listeners.end()) g_link[id] = it->second;
    return true;
}
void sock_peer_connect_failed(int hfd) {
    const uint64_t id = id_of(hfd);
    const std::string mine = local_name(hfd);
    std::lock_guard<std::mutex> g(g_mu);
    g_link.erase(id);
    g_connecting.erase(mine);
}
void sock_peer_accepted(int hfd) {
    sockaddr_un u{};
    socklen_t l = sizeof u;
    if (getpeername(hfd, (sockaddr*)&u, &l)) return;
    const std::string n = name_of((const sockaddr*)&u, l);
    const uint64_t id = id_of(hfd);
    if (!id || n.empty()) return;
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_connecting.find(n);
    if (it == g_connecting.end()) return;
    g_link[id] = it->second;
    g_link[it->second] = id;
    g_connecting.erase(it);
}
#endif

// so = this socket's id (soi_so), conn = the connected peer's id (unsi_conn_so; 0 if none / not AF_UNIX).
bool host_sockinfo(int hfd, uint64_t* so, uint64_t* conn) {
#ifdef __APPLE__
    socket_fdinfo si{};
    if (proc_pidfdinfo(getpid(), hfd, PROC_PIDFDSOCKETINFO, &si, sizeof si) != (int)sizeof si) return false;
    if (so) *so = si.psi.soi_so;
    if (conn) *conn = si.psi.soi_kind == SOCKINFO_UN ? si.psi.soi_proto.pri_un.unsi_conn_so : 0;
    return true;
#else
    const uint64_t id = id_of(hfd);
    if (!id) return false;
    if (so) *so = id;
    if (conn) {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_link.find(id);
        *conn = it == g_link.end() ? 0 : it->second;
    }
    return true;
#endif
}
}  // namespace kern

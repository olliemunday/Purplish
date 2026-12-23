// iOS 10.x (xnu-3789) syscall table: the iOS 9 table plus the xnu-3789 deltas. Numbers and arguments from
// xnu-3789.x (macOS 10.12) bsd/kern/syscalls.master, which iOS 10 shares.
#include "plat/clock.h"
#include "plat/errno_map.h"
#include "kern/guest_abi.h"
#include "kern/kernel.h"
#include "kern/task.h"
#include "kern/hostio.h"
#include "net/net.h"

#include <arpa/inet.h>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <map>
#include <cstdlib>
#include <sys/time.h>
#include <mach/mach_time.h>
#include <vector>

namespace kern {

namespace {

// getentropy(void* buffer, size_t size) (xnu-3789 kern_random: at most 256 bytes, else EINVAL).
Ret sys_getentropy(Kernel& k, const uint32_t* a) {
    const uint32_t buf = a[0], len = a[1];
    if (len > 256) return Ret::fail(EIO);
    std::vector<uint8_t> v(len);
    arc4random_buf(v.data(), len);
    if (len && !k.mem().write(buf, v.data(), len)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

// __ulock_wait(op, addr, value, timeout_us) / __ulock_wake(op, addr, wake_value): libplatform's os_unfair_lock and
// libdispatch's gate/once slow paths (xnu-3789 bsd/kern/sys_ulock.c). Waiters queue on (task, address); a wake is a
// token per waiter (ULF_WAKE_ALL: all of them), and a wake with no waiter is ENOENT. No priority donation.
struct UlockQ { int waiting = 0, tokens = 0; };
std::map<std::pair<Task*, uint32_t>, UlockQ> g_ulock;
constexpr uint32_t kUlfWakeAll = 0x100, kUlfNoErrno = 0x1000000;

Ret ulock_ret(uint32_t op, int err) {
    if (op & kUlfNoErrno) return Ret::ok((uint32_t)-plat::darwin_errno(err));
    return Ret::fail(err);
}

Ret sys_ulock_wait(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    const uint32_t op = a[0], addr = a[1], value = a[2], usec = a[3];
    const uint32_t kind = op & 0xff;
    if (kind != 1 && kind != 2) return ulock_ret(op, EINVAL);
    if (!addr || (addr & 3)) return ulock_ret(op, EINVAL);
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    uint32_t cur;
    if (!k.mem().read(addr, &cur, 4)) return ulock_ret(op, EFAULT);
    if (cur != value) return Ret::ok(0);   // the value changed: no sleep (xnu returns the waiter count)
    UlockQ& q = g_ulock[{&t, addr}];
    q.waiting++;
    const auto deadline = usec ? std::chrono::steady_clock::now() + std::chrono::microseconds(usec)
                               : std::chrono::steady_clock::now() + std::chrono::hours(24);
    int err = 0;
    for (;;) {
        if (q.tokens > 0) { q.tokens--; break; }
        if (t.exiting || k.thread().kicked) { err = EINTR; break; }
        if (std::chrono::steady_clock::now() >= deadline) { if (usec) err = ETIMEDOUT; break; }
        k.ipc.cv.wait_key_until(lk, &q, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
    q.waiting--;
    const int left = q.waiting;
    if (!q.waiting) g_ulock.erase({&t, addr});
    if (err) return ulock_ret(op, err);
    return Ret::ok((uint32_t)left);
}

Ret sys_ulock_wake(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    const uint32_t op = a[0], addr = a[1];
    const uint32_t kind = op & 0xff;
    if (kind != 1 && kind != 2) return ulock_ret(op, EINVAL);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    auto it = g_ulock.find({&t, addr});
    if (it == g_ulock.end() || it->second.waiting - it->second.tokens <= 0) return ulock_ret(op, ENOENT);
    UlockQ& q = it->second;
    q.tokens += (op & kUlfWakeAll) ? q.waiting - q.tokens : 1;
    k.ipc.cv.notify_key(&q);
    return Ret::ok(0);
}

// gettimeofday(struct timeval* tp, struct timezone* tzp, uint64_t* mach_absolute_time) (xnu-3789 kern_time.c): the
// kernel stores the time itself (earlier stubs stored r0/r1) and returns 0. A 32-bit timeval is two int32.
Ret sys_gettimeofday10(Kernel& k, const uint32_t* a) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    if (a[0]) {   // struct timeval: {long sec; int usec}, 16 bytes for arm64
        const int32_t v32[2] = {(int32_t)tv.tv_sec, (int32_t)tv.tv_usec};
        const int64_t v64[2] = {(int64_t)tv.tv_sec, (int64_t)tv.tv_usec};
        const bool w = k.mem().is64;
        if (!k.mem().write(a[0], w ? (const void*)v64 : v32, w ? 16 : 8)) return Ret::fail(EFAULT);
    }
    if (a[1]) { int32_t tz[2] = {0, 0}; k.mem().write(a[1], tz, 8); }
    if (a[2]) { uint64_t m = plat::ticks(); k.mem().write(a[2], &m, 8); }
    return Ret::ok(0);
}

// fsetattrlist(fd, attrlist, buf, size, options): accepted untouched (logd and others set file attributes we do not keep).
Ret sys_fsetattrlist(Kernel& k, const uint32_t* a) {
    if (!k.task().fds.get((int)a[0])) return Ret::fail(EBADF);
    return Ret::ok(0);
}

// persona(op, flags, info, id, idlen): no personas here. xnu-3789 reports a process without one as ESRCH, which
// libdispatch tolerates (ENOSYS made it log "BUG in libdispatch ... 0x4e").
Ret sys_persona(Kernel&, const uint32_t*) { return Ret::fail(ESRCH); }

// terminate_with_payload(pid, namespace, code u64, payload, size, reason, flags) / abort_with_payload(namespace, code,
// payload, size, reason, flags): dyld and libc die through these. A 64-bit code takes one register, else two.
void exit_reason(Kernel& k, const char* call, uint32_t ns, uint64_t code, uint32_t reason) {
    fprintf(stderr, "[proc] pid %d %s namespace %u code %llu: %s\n", k.task().pid, call, ns, (unsigned long long)code,
            reason ? k.str(reason).c_str() : "");
}
Ret sys_abort_with_payload(Kernel& k, const uint32_t* a) {
    const bool w = k.mem().is64;
    exit_reason(k, "abort_with_payload", a[0], w ? a[1] : a[1] | (uint64_t)a[2] << 32, a[w ? 4 : 5]);
    k.exit_task(k.task(), 128 + 6);
    return Ret::ok(0);
}

// --- NECP client fds (xnu-3789 bsd/net/necp_client.c) ---------------------------------------------------------
// necp_open(flags) makes a DTYPE_NETPOLICY fd (exec- and fork-close); necp_client_action(fd, action, client_id,
// client_id_len, buffer, buffer_size) registers clients on it and reads back their results. No NECP policies or
// network agents exist here, so a client's result is what necp_application_find_policy_match_internal gives with
// none: the route for its remote address (lo0 index 1, en0 index 2 with the default route, see net/net.cpp), the
// IS_LOCAL/IS_DIRECT/HAS_IPV4 flags and the routed interface. The fd is the read end of a host pipe holding one byte
// while some client has an unread result (necp_fd_poll), so kevent/select on it behave like xnu's.
struct NecpClient {
    uint8_t id[16];
    std::vector<uint8_t> params, result;
    bool read = false;
};
struct NecpFd {
    std::mutex mu;
    uint32_t flags = 0;
    int wfd = -1, rfd = -1;
    bool signaled = false;
    std::vector<NecpClient> clients;
    ~NecpFd() { if (wfd >= 0) hostio::close(wfd); }
    void sync() {   // pipe readable <=> some client result unread
        bool unread = false;
        for (auto& c : clients) unread |= !c.read;
        if (unread && !signaled) { uint8_t b = 1; if (hostio::write(wfd, &b, 1) == 1) signaled = true; }
        else if (!unread && signaled) { uint8_t b; if (hostio::read(rfd, &b, 1) == 1) signaled = false; }
    }
};
constexpr uint32_t kNecpOpenObserver = 1;
constexpr uint32_t kNecpMaxParams = 1024, kNecpMaxResult = 512;

void tlv(std::vector<uint8_t>& v, uint8_t type, const void* p, uint32_t len) {
    v.push_back(type);
    const uint8_t* l = (const uint8_t*)&len;
    v.insert(v.end(), l, l + 4);
    v.insert(v.end(), (const uint8_t*)p, (const uint8_t*)p + len);
}

// The interfaces net.cpp shows the guest: lo0 (index 1, loopback) and, with networking on, en0 (index 2, Wi-Fi).
struct NecpIf { const char* name; uint32_t index, functional_type, mtu; };
std::vector<NecpIf> necp_ifs() {
    std::vector<NecpIf> v{{"lo0", 1, 1 /* IFRTYPE_FUNCTIONAL_LOOPBACK */, 16384}};
    if (net::enabled()) v.push_back({"en0", 2, 3 /* IFRTYPE_FUNCTIONAL_WIFI_INFRA */, 1500});
    return v;
}

// necp_update_client_result with no policies or agents.
std::vector<uint8_t> necp_result(const NecpClient& c) {
    // necp_client_parse_parameters: the fields this model acts on.
    uint32_t required_if = 0, valid = 0;
    std::vector<uint8_t> req_types, proh_types;
    std::vector<std::string> proh_names;
    int rfam = 0, lfam = 0;
    uint32_t raddr4 = 0, laddr4 = 0;
    uint8_t raddr6[16] = {}, laddr6[16] = {};
    const std::vector<uint8_t>& p = c.params;
    auto sa = [](const uint8_t* s, uint32_t len, int& fam, uint32_t& a4, uint8_t* a6) {
        if (len < 2 || s[0] > len) return false;
        if (s[1] == gabi::AF_INET_ && len >= 8) { fam = gabi::AF_INET_; memcpy(&a4, s + 4, 4); a4 = ntohl(a4); return true; }
        if (s[1] == gabi::AF_INET6_ && len >= 24) { fam = gabi::AF_INET6_; memcpy(a6, s + 8, 16); return true; }
        return false;
    };
    for (size_t off = 0; off + 5 <= p.size();) {
        uint8_t type = p[off];
        uint32_t len; memcpy(&len, &p[off + 1], 4);
        if (len > p.size() - (off + 5)) break;
        const uint8_t* val = &p[off + 5];
        if (len > 0) switch (type) {
        case 9: {   // BOUND_INTERFACE: interface name
            if (len <= 24) {
                std::string n((const char*)val, strnlen((const char*)val, len));
                for (auto& i : necp_ifs()) if (n == i.name) { required_if = i.index; valid |= 0x4; }
            }
            break;
        }
        case 12: if (len >= 29 && sa(val + 1, len - 1, lfam, laddr4, laddr6)) valid |= 0x1; break;   // LOCAL_ADDRESS
        case 13: if (len >= 29 && sa(val + 1, len - 1, rfam, raddr4, raddr6)) valid |= 0x2; break;   // REMOTE_ADDRESS
        case 200: if (len >= 28 && sa(val, len, lfam, laddr4, laddr6)) valid |= 0x1; break;          // LOCAL_ENDPOINT
        case 201: if (len >= 28 && sa(val, len, rfam, raddr4, raddr6)) valid |= 0x2; break;          // REMOTE_ENDPOINT
        case 100: if (len <= 24) { proh_names.emplace_back((const char*)val, strnlen((const char*)val, len)); valid |= 0x8; } break;
        case 111: req_types.push_back(val[0]); valid |= 0x10; break;
        case 101: proh_types.push_back(val[0]); valid |= 0x20; break;
        case 112: valid |= 0x40; break;    // REQUIRE_AGENT
        case 102: valid |= 0x80; break;    // PROHIBIT_AGENT
        case 122: valid |= 0x100; break;   // PREFER_AGENT
        case 113: valid |= 0x200; break;   // REQUIRE_AGENT_TYPE
        case 103: valid |= 0x400; break;   // PROHIBIT_AGENT_TYPE
        case 123: valid |= 0x800; break;   // PREFER_AGENT_TYPE
        default: break;
        }
        off += 5 + len;
    }
    const net::Config& cfg = net::config();
    auto has_local = [&](const NecpIf& i) {
        if (lfam == gabi::AF_INET_) return i.index == 1 ? (laddr4 >> 24) == 127 : laddr4 == cfg.addr;
        if (lfam == gabi::AF_INET6_) { static const uint8_t lo6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}; return i.index == 1 && !memcmp(laddr6, lo6, 16); }
        return false;
    };
    // necp_ifnet_matches_parameters (no agents exist: any required agent or agent type fails).
    auto matches = [&](const NecpIf& i) {
        if ((valid & 0x1) && !has_local(i)) return false;
        for (uint8_t t : req_types) if (t && t != i.functional_type) return false;
        for (uint8_t t : proh_types) if (t && t == i.functional_type) return false;
        for (auto& n : proh_names) if (n == i.name) return false;
        if (valid & (0x40 | 0x200)) return false;
        return true;
    };
    // necp_find_matching_interface_index. The ordered list holds en0 (the primary interface); lo0 is not in it.
    bool found = true;
    uint32_t match_if = 0;
    const uint32_t interesting = 0xffb, scoped = 0x1 | 0x10 | 0x40 | 0x100 | 0x200 | 0x800, preferred = 0x100 | 0x800;
    if (required_if) match_if = required_if;
    else if (valid & interesting) {
        auto ifs = necp_ifs();
        const NecpIf* ordered = ifs.size() > 1 ? &ifs[1] : nullptr;
        if (!(valid & scoped) && ordered && matches(*ordered)) found = true;
        else {
            if (ordered && matches(*ordered)) match_if = ordered->index;
            if ((valid & scoped) && !(valid & 0x10) && !match_if && matches(ifs[0])) match_if = ifs[0].index;
            if (valid == (valid & preferred)) match_if = 0, found = true;
            else found = match_if != 0;
        }
    }
    if (match_if) required_if = match_if;
    uint32_t routing = 0, param = 0, routed = 0, flags = 0;
    if (found) {
        // Route lookup (rtalloc1_scoped) for the remote address, scoped to the required interface if any.
        bool no_remote = rfam == 0 || (rfam == gabi::AF_INET_ && raddr4 == 0);
        if (rfam == gabi::AF_INET6_) { static const uint8_t z[16] = {}; no_remote = !memcmp(raddr6, z, 16); }
        static const uint8_t lo6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        bool gateway = false, rt_local = false, have_rt = false;
        uint32_t rt_if = 0;
        if (!no_remote && rfam == gabi::AF_INET_ && ((raddr4 >> 24) == 127 || (net::enabled() && raddr4 == cfg.addr))) {
            rt_if = 1; have_rt = true; rt_local = raddr4 == 0x7f000001 || raddr4 == cfg.addr;
        } else if (!no_remote && rfam == gabi::AF_INET6_ && !memcmp(raddr6, lo6, 16)) {
            rt_if = 1; have_rt = true; rt_local = true;
        } else if ((no_remote || rfam == gabi::AF_INET_) && net::enabled() && (!required_if || required_if == 2)) {
            rt_if = 2; have_rt = true;   // en0: subnet route or the default route via the router
            gateway = no_remote || (raddr4 & cfg.mask) != (cfg.addr & cfg.mask);
        }
        if (have_rt && required_if && rt_if != required_if && rt_if != 1) have_rt = false;
        if (have_rt) routed = rt_if;
        // A given local address must be on the routed interface (lo0 accepts any).
        if (routed && routed != 1 && lfam && !(lfam == gabi::AF_INET_ && laddr4 == 0)) {
            NecpIf e{"en0", 2, 3, 1500};
            if (!has_local(e)) { routed = 0; have_rt = false; }
        }
        if (rt_local) flags |= 0x1 | 0x2;
        else if (have_rt && !gateway) flags |= 0x2;
        if (routed == 2) flags |= 0x4;   // en0 has an IPv4 default route; no IPv6 routes here
        if (routed && required_if == routed) { routing = 12; param = routed; }   // NECP_KERNEL_POLICY_RESULT_SOCKET_SCOPED
    }
    std::vector<uint8_t> r;
    tlv(r, 1, c.id, 16);
    tlv(r, 2, &routing, 4);
    if (param) tlv(r, 3, &param, 4);
    if (routed) tlv(r, 5, &routed, 4);
    if (flags) tlv(r, 7, &flags, 4);
    uint32_t direct = routed ? routed : required_if;
    if (direct) { uint32_t ifs[2] = {1 /* generation */, direct}; tlv(r, 8, ifs, 8); }
    return r;
}

Ret sys_necp_open(Kernel& k, const uint32_t* a) {
    const uint32_t flags = a[0];
    if ((flags & kNecpOpenObserver) && k.task().euid != 0) return Ret::fail(EACCES);
    int p[2];
    if (hostio::pipe(p) < 0) return Ret::fail(errno);
    for (int h : p) hostio::fcntl(h, F_SETFL, O_NONBLOCK);
    auto st = std::make_shared<NecpFd>();
    st->flags = flags;
    st->rfd = p[0];
    st->wfd = p[1];
    auto f = std::make_shared<HostFile>(p[0]);
    f->necp = st;
    int fd = k.task().fds.install(f, 0, true);   // UF_EXCLOSE | UF_FORKCLOSE (fork: FdTable::copy_from)
    if (fd < 0) return Ret::fail(EMFILE);
    return Ret::ok((uint32_t)fd);
}

Ret sys_necp_client_action(Kernel& k, const uint32_t* a) {
    const uint32_t action = a[1], idp = a[2], idlen = a[3], buf = a[4], bufsz = a[5];
    FileRef f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    auto st = std::static_pointer_cast<NecpFd>(f->necp);
    if (!st) return Ret::fail(ENODEV);   // necp_find_fd_data: not DTYPE_NETPOLICY
    static const bool log = k.trace || getenv("IOSUSER_NECP_LOG");   // debug knob
    if (log) fprintf(stderr, "[necp] %d fd %d action %u id_len %u buf_size %u\n", k.task().pid, (int)a[0], action, idlen, bufsz);
    std::lock_guard<std::mutex> g(st->mu);
    auto find = [&](const uint8_t* id) -> NecpClient* {
        for (auto& c : st->clients) if (!memcmp(c.id, id, 16)) return &c;
        return nullptr;
    };
    auto get_id = [&](uint8_t* id) { return k.mem().read(idp, id, 16); };
    switch (action) {
    case 1: {   // ADD
        if (!idp || idlen != 16 || !bufsz || bufsz > kNecpMaxParams || !buf) return Ret::fail(EINVAL);
        NecpClient c;
        c.params.resize(bufsz);
        if (!k.mem().read(buf, c.params.data(), bufsz)) return Ret::fail(EFAULT);
        arc4random_buf(c.id, 16);
        c.id[6] = (c.id[6] & 0x0f) | 0x40; c.id[8] = (c.id[8] & 0x3f) | 0x80;   // uuid_generate_random
        if (!k.mem().write(idp, c.id, 16)) return Ret::fail(EFAULT);
        c.result = necp_result(c);
        if (c.result.size() > kNecpMaxResult) c.result.resize(kNecpMaxResult);
        st->clients.insert(st->clients.begin(), std::move(c));   // LIST_INSERT_HEAD
        st->sync();
        return Ret::ok(0);
    }
    case 2: {   // REMOVE (no match is not an error)
        uint8_t id[16];
        if (!idp || idlen != 16) return Ret::fail(EINVAL);
        if (!get_id(id)) return Ret::fail(EFAULT);
        st->clients.erase(std::remove_if(st->clients.begin(), st->clients.end(),
                                         [&](const NecpClient& c) { return !memcmp(c.id, id, 16); }), st->clients.end());
        st->sync();
        return Ret::ok(0);
    }
    case 3: case 4: {   // COPY_PARAMETERS / COPY_RESULT (null id + COPY_RESULT: the first client with an unread result)
        if (!bufsz || !buf) return Ret::fail(EINVAL);
        uint8_t id[16] = {};
        if (idp) {
            if (idlen != 16) return Ret::fail(ERANGE);
            if (!get_id(id)) return Ret::fail(EFAULT);
        }
        static const uint8_t zero[16] = {};
        NecpClient* c = nullptr;
        if (action == 4 && !memcmp(id, zero, 16)) { for (auto& x : st->clients) if (!x.read) { c = &x; break; } }
        else c = find(id);
        if (!c) return Ret::fail(ENOENT);   // observers could look at other fds' clients; none are shared here
        const std::vector<uint8_t>& v = action == 3 ? c->params : c->result;
        if (bufsz < v.size()) return Ret::fail(EINVAL);
        if (!v.empty() && !k.mem().write(buf, v.data(), v.size())) return Ret::fail(EFAULT);
        if (action == 4) { c->read = true; st->sync(); }
        return Ret::ok((uint32_t)v.size());
    }
    case 5: {   // COPY_LIST: observers only
        if (bufsz < 4 || !buf) return Ret::fail(EINVAL);
        if (!(st->flags & kNecpOpenObserver)) return Ret::fail(EACCES);
        uint32_t req = k.mem().r32(buf);
        if (bufsz != 4 + req * 16) return Ret::fail(EINVAL);
        uint32_t n = (uint32_t)st->clients.size();   // this fd's clients (other processes' fds are not visible here)
        k.mem().write(buf, &n, 4);
        for (uint32_t i = 0; i < req && i < n; i++) k.mem().write(buf + 4 + i * 16, st->clients[i].id, 16);
        return Ret::ok(0);
    }
    case 6: case 7: case 12: {   // REQUEST_NEXUS_INSTANCE / AGENT / AGENT_USE: no nexus or network agents exist
        uint8_t id[16];
        if (!idp || idlen != 16) return Ret::fail(EINVAL);
        if (action == 7 && (!bufsz || !buf)) return Ret::fail(EINVAL);
        if (action == 12 && (bufsz != 24 || !buf)) return Ret::fail(EINVAL);
        if (!get_id(id)) return Ret::fail(EFAULT);
        return Ret::fail(ENOENT);
    }
    case 8: {   // COPY_AGENT: netagent_copyout of an unknown agent
        if (!idp || idlen != 16 || !bufsz || !buf) return Ret::fail(EINVAL);
        return Ret::fail(ENOENT);
    }
    case 9: {   // COPY_INTERFACE: struct necp_interface_details (88 bytes); an unknown index gives all zeros
        if (!idp || idlen != 4 || bufsz < 88 || !buf) return Ret::fail(EINVAL);
        uint32_t idx = k.mem().r32(idp);
        if (!idx) return Ret::fail(ENOENT);
        uint8_t d[88] = {};
        for (auto& i : necp_ifs()) {
            if (i.index != idx) continue;
            strlcpy((char*)d, i.name, 24);
            uint32_t w[6] = {i.index, 1 /* generation */, i.functional_type, 0, 0, i.mtu};
            memcpy(d + 24, w, sizeof w);
        }
        if (!k.mem().write(buf, d, sizeof d)) return Ret::fail(EFAULT);
        return Ret::ok(0);
    }
    case 10: {   // SET_STATISTICS: no ntstat consumers; accepted for a known client
        uint8_t id[16];
        if (!idp || idlen != 16) return Ret::fail(EINVAL);
        if (!get_id(id)) return Ret::fail(EFAULT);
        return find(id) ? Ret::ok(0) : Ret::fail(ENOENT);
    }
    default:
        return Ret::fail(EINVAL);
    }
}

}  // namespace

Ret sys_memorystatus_control10(Kernel& k, const uint32_t* a);   // proc.cpp

const SyscallTable& ios10_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios9_table();
        s.bsd[500] = sys_getentropy;
        s.bsd_names[500] = "getentropy";
        s.bsd[229] = sys_fsetattrlist;
        s.bsd_names[229] = "fsetattrlist";
        s.bsd[494] = sys_persona;
        s.bsd_names[494] = "persona";
        s.bsd[116] = sys_gettimeofday10;
        s.bsd[515] = sys_ulock_wait;
        s.bsd_names[515] = "ulock_wait";
        s.bsd[516] = sys_ulock_wake;
        s.bsd_names[516] = "ulock_wake";
        s.bsd[501] = sys_necp_open;
        s.bsd_names[501] = "necp_open";
        s.bsd[502] = sys_necp_client_action;
        s.bsd_names[502] = "necp_client_action";
        s.bsd[520] = [](Kernel& k, const uint32_t* a) {
            const bool w = k.mem().is64;
            exit_reason(k, "terminate_with_payload", a[1], w ? a[2] : a[2] | (uint64_t)a[3] << 32, a[w ? 5 : 6]);
            if ((int)a[0] == k.task().pid) { k.exit_task(k.task(), 128 + 9); return Ret::ok(0); }
            const uint32_t kill[8] = {a[0], 9, 1};
            return ios9_table().bsd.at(37)(k, kill);
        };
        s.bsd_names[520] = "terminate_with_payload";
        s.bsd[521] = sys_abort_with_payload;
        s.bsd_names[521] = "abort_with_payload";
        // csrctl (483): CONFIG_CSR is not in iOS kernel configs, so syscalls.master makes it enosys (no SIGSYS).
        s.bsd[483] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); };
        s.bsd_names[483] = "csrctl";
        // clonefileat(src_dirfd, src, dst_dirfd, dst, flags) / fclonefileat(src_fd, dst_dirfd, dst, flags): the volumes
        // here report "hfs" (statfs), and HFS+ has no VNOP_CLONEFILE: ENOTSUP, which copyfile(COPYFILE_CLONE) takes
        // as the cue to copy instead. Only CLONE_NOFOLLOW (1) is a valid flag.
        s.bsd[462] = [](Kernel&, const uint32_t* a) { return Ret::fail(a[4] & ~1u ? EINVAL : ENOTSUP); };
        s.bsd_names[462] = "clonefileat";
        s.bsd[517] = [](Kernel& k, const uint32_t* a) {
            if (a[3] & ~1u) return Ret::fail(EINVAL);
            return Ret::fail(k.task().fds.get((int)a[0]) ? ENOTSUP : EBADF);
        };
        s.bsd_names[517] = "fclonefileat";
        // microstackshot(tracebuf, size, flags) (bsd/kern/stackshot.c, osfmk/kern/kern_stackshot.c): root only;
        // telemetry is never sampled here, so STACKSHOT_GET_MICROSTACKSHOT (0x10) gathers 0 bytes (telemetry_gather
        // with no records). Enable/disable (0x20/0x40) succeed; other data requests return -1 like the kernel.
        s.bsd[492] = [](Kernel& k, const uint32_t* a) {
            if (k.task().euid != 0) return Ret::fail(EPERM);
            const uint32_t buf = a[0], size = a[1], flags = a[2];
            if (flags & 0x60) return Ret::ok(0);
            if (!buf || !size) return Ret::fail(EINVAL);
            if (flags & 0x10) return size > 0x800000 /* SANE_TRACEBUF_SIZE */ ? Ret::fail(EINVAL) : Ret::ok(0);
            return Ret::ok(0xffffffffu);
        };
        s.bsd_names[492] = "microstackshot";
        // 503..: enosys in xnu-3789 (nexus_open / Skywalk came later); os_nexus_controller_create probes it.
        s.bsd[503] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); };
        s.bsd_names[503] = "enosys";
        s.bsd[440] = sys_memorystatus_control10;   // proc.cpp: jetsam bands for the guest memorystatus
        return s;
    }();
    return t;
}

}  // namespace kern

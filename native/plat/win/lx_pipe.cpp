// Pipes, FIFOs and local sockets of the POSIX layer. All of it is memory in this process.
#include "plat/win/lx_int.h"

#include <deque>

namespace lx {
bool iov_take(const lx_iovec* v, size_t n, size_t skip, void* b, size_t len) {
    for (size_t i = 0; i < n && len; i++) {
        if (skip >= v[i].iov_len) { skip -= v[i].iov_len; continue; }
        const size_t c = std::min(v[i].iov_len - skip, len);
        if (!safe_copy(b, (const char*)v[i].iov_base + skip, c)) return false;
        b = (char*)b + c;
        len -= c;
        skip = 0;
    }
    return true;
}
bool iov_give(const lx_iovec* v, size_t n, size_t skip, const void* b, size_t len) {
    for (size_t i = 0; i < n && len; i++) {
        if (skip >= v[i].iov_len) { skip -= v[i].iov_len; continue; }
        const size_t c = std::min(v[i].iov_len - skip, len);
        if (!safe_copy((char*)v[i].iov_base + skip, b, c)) return false;
        b = (const char*)b + c;
        len -= c;
        skip = 0;
    }
    return true;
}
void put_cmsg(lx_msghdr* m, size_t& used, int level, int type, const void* data, size_t len) {
    const size_t room = m->msg_control && m->msg_controllen > used ? m->msg_controllen - used : 0;
    if (room < CMSG_LEN(len)) { m->msg_flags |= MSG_CTRUNC; return; }
    lx_cmsghdr* c = (lx_cmsghdr*)((char*)m->msg_control + used);
    c->cmsg_len = CMSG_LEN(len);
    c->cmsg_level = level;
    c->cmsg_type = type;
    memcpy(CMSG_DATA(c), data, len);
    used += std::min(CMSG_SPACE(len), room);
}
void put_name(void* to, uint32_t* l, const void* from, size_t n) {
    if (to && l) memcpy(to, from, std::min<size_t>(*l, n));
    if (l) *l = (uint32_t)n;
}

namespace {
// ---- pipes --------------------------------------------------------------------------------------------------
constexpr size_t kPipe = 65536, kAtomic = 4096;
struct Pipe {
    Lock mu;
    std::unique_ptr<char[]> buf{new char[kPipe]};
    size_t at = 0, n = 0;
    int readers = 0, writers = 0;
    uint64_t opened_r = 0, opened_w = 0;   // opens so far, for a FIFO's open() to wait on
    WaitQ q;
};
Lock g_fifo_mu;
std::map<uint64_t, std::weak_ptr<Pipe>>& fifos() { static auto* m = new std::map<uint64_t, std::weak_ptr<Pipe>>; return *m; }

struct PipeEnd : Obj {
    std::shared_ptr<Pipe> p;
    uint64_t file;   // a FIFO's file id, or 0
    uint64_t seen_w; // writers that ever were when this end was opened
    PipeEnd(std::shared_ptr<Pipe> x, int fl, uint64_t id) : Obj(Kind::Pipe), p(std::move(x)), file(id) {
        flags = fl;
        Hold g(p->mu);
        seen_w = p->writers ? 0 : p->opened_w;
        if (rd()) { p->readers++; p->opened_r++; }
        if (wr()) { p->writers++; p->opened_w++; }
    }
    ~PipeEnd() override {
        unsigned m = 0;
        {
            Hold g(p->mu);
            if (rd() && --p->readers == 0) m |= POLLERR | POLLOUT;
            if (wr() && --p->writers == 0) m |= POLLHUP | POLLIN;
        }
        if (m) p->q.notify(m);
    }
    bool rd() const { return (flags & O_ACCMODE) != O_WRONLY; }
    bool wr() const { return (flags & O_ACCMODE) != O_RDONLY; }
    WaitQ& q() override { return p->q; }
    ssize_t readv(const lx_iovec* v, int c) override {
        const size_t want = iov_len(v, c);
        if (!want) return 0;
        size_t k;
        {
            Hold g(p->mu);
            if (!p->n) return p->writers ? -EAGAIN : 0;
            k = std::min(want, p->n);
            const size_t a = std::min(k, kPipe - p->at);
            if (!iov_give(v, c, 0, &p->buf[p->at], a) || !iov_give(v, c, a, &p->buf[0], k - a)) return -EFAULT;
            p->at = (p->at + k) % kPipe;
            p->n -= k;
            if (!p->n) p->at = 0;
        }
        p->q.notify(POLLOUT | POLLWRNORM);
        return (ssize_t)k;
    }
    ssize_t writev(const lx_iovec* v, int c) override {
        const size_t want = iov_len(v, c);
        size_t k;
        {
            Hold g(p->mu);
            if (!p->readers) return -EPIPE;
            if (!want) return 0;
            const size_t room = kPipe - p->n;
            if (!room || (want <= kAtomic && room < want)) return -EAGAIN;
            k = std::min(want, room);
            const size_t to = (p->at + p->n) % kPipe, a = std::min(k, kPipe - to);
            if (!iov_take(v, c, 0, &p->buf[to], a) || !iov_take(v, c, a, &p->buf[0], k - a)) return -EFAULT;
            p->n += k;
        }
        p->q.notify(POLLIN | POLLRDNORM);
        return (ssize_t)k;
    }
    unsigned poll_mask(bool) override {
        Hold g(p->mu);
        unsigned m = 0;
        if (rd()) {
            if (p->n) m |= POLLIN | POLLRDNORM;
            if (!p->writers && p->opened_w != seen_w) m |= POLLHUP;
        }
        if (wr()) {
            if (kPipe - p->n >= kAtomic) m |= POLLOUT | POLLWRNORM;
            if (!p->readers) m |= POLLERR;
        }
        return m;
    }
    int stat(struct lx_stat* st) override {
        Obj::stat(st);
        st->st_ino = file ? file : (uint64_t)(uintptr_t)p.get() >> 4;
        return 0;
    }
    std::string name() override { return "pipe:[" + std::to_string(file ? file : (uint64_t)(uintptr_t)p.get() >> 4) + "]"; }
    int64_t ioctl(unsigned long req, void* arg) override {
        if (req != FIONREAD) return Obj::ioctl(req, arg);
        Hold g(p->mu);
        *(int*)arg = (int)p->n;
        return 0;
    }
};

// ---- local sockets --------------------------------------------------------------------------------------------
// One lock for all of them: a send touches two, a connect three. Nothing that can take it again happens under it, so
// descriptors in flight are released and observers told after it is dropped (Tell, Trash).
Lock g_ux;
constexpr int kBuf = 212992;
struct Core;
using CoreP = std::shared_ptr<Core>;
struct Msg {
    std::string data;
    size_t off = 0;
    std::vector<Ref> fds;
    lx_ucred cred{};
    std::string from;   // the sender's address
    size_t left() const { return data.size() - off; }
};
struct Core {
    enum State { Idle, Listening, Connected, Dead } state = Idle;
    const int type;
    CoreP peer;                        // stream: both ways; datagram: where send() goes
    std::deque<Msg> in;
    size_t bytes = 0;
    bool shut_r = false, shut_w = false, passcred = false;
    int err = 0, sndbuf = kBuf, rcvbuf = kBuf;
    std::deque<CoreP> pending;
    int backlog = 0;
    std::string addr;                  // sockaddr_un, as bind() had it
    uint64_t file = 0;
    lx_ucred cred{}, peer_cred{0, ~0u, ~0u};
    std::vector<std::weak_ptr<Core>> blocked;   // whoever waits for room here
    WaitQ q;
    explicit Core(int t) : type(t) { cred = {lx_getpid(), lx_getuid(), lx_getgid()}; }
    bool room(size_t limit) const { return bytes < limit - limit / 4; }
};
struct Tell {
    std::vector<std::pair<CoreP, unsigned>> v;
    void add(const CoreP& c, unsigned m) { if (c) v.emplace_back(c, m); }
    ~Tell() { for (auto& [c, m] : v) c->q.notify(m); }
};
std::map<uint64_t, std::weak_ptr<Core>>& by_file() { static auto* m = new std::map<uint64_t, std::weak_ptr<Core>>; return *m; }
std::map<std::string, std::weak_ptr<Core>>& by_name() { static auto* m = new std::map<std::string, std::weak_ptr<Core>>; return *m; }

void drained(Core& c, Tell& tell) {   // g_ux
    if (c.type == SOCK_STREAM && c.peer && c.peer->state == Core::Connected && c.room((size_t)c.peer->sndbuf)) tell.add(c.peer, POLLOUT | POLLWRNORM);
    for (auto& w : c.blocked) if (CoreP s = w.lock()) tell.add(s, POLLOUT | POLLWRNORM);
    c.blocked.clear();
}
void block_on(const CoreP& to, const CoreP& who) {
    for (auto& w : to->blocked) if (w.lock() == who) return;
    to->blocked.push_back(who);
}
std::string path_of(const lx_sockaddr* a, uint32_t l) {
    const lx_sockaddr_un* u = (const lx_sockaddr_un*)a;
    return std::string(u->sun_path, strnlen(u->sun_path, l - 2));
}

struct UnixSock : Obj, SockOps {
    CoreP c;
    explicit UnixSock(CoreP x) : Obj(Kind::Unix), c(std::move(x)) {
        flags = O_RDWR;
        stream = c->type == SOCK_STREAM;
    }
    ~UnixSock() override {
        std::vector<CoreP> trash;
        std::deque<Msg> old;
        Tell tell;
        Hold g(g_ux);
        const bool connected = c->state == Core::Connected && c->type != SOCK_DGRAM;
        c->state = Core::Dead;
        if (c->file) { auto it = by_file().find(c->file); if (it != by_file().end() && it->second.lock() == c) by_file().erase(it); }
        if (!c->file && !c->addr.empty()) by_name().erase(c->addr);
        if (connected && c->peer) {
            c->peer->shut_r = c->peer->shut_w = true;
            if (!c->in.empty()) c->peer->err = ECONNRESET;
            tell.add(c->peer, POLLIN | POLLOUT | POLLHUP | POLLRDHUP | POLLRDNORM);
        }
        for (auto& p : c->pending) {
            p->state = Core::Dead;
            if (p->peer) {
                p->peer->shut_r = p->peer->shut_w = true;
                p->peer->err = ECONNRESET;
                tell.add(p->peer, POLLIN | POLLOUT | POLLHUP | POLLRDHUP);
                trash.push_back(std::move(p->peer));
            }
            trash.push_back(p);
        }
        c->pending.clear();
        old.swap(c->in);
        c->bytes = 0;
        for (auto& w : c->blocked) if (CoreP s = w.lock()) tell.add(s, POLLOUT | POLLERR);
        c->blocked.clear();
        if (c->peer) trash.push_back(std::move(c->peer));
    }
    WaitQ& q() override { return c->q; }

    int64_t find(const lx_sockaddr* a, uint32_t l, CoreP& to) {   // takes no lock itself; call without g_ux
        if (!a || l <= 2 || a->sa_family != AF_UNIX) return -EINVAL;
        const lx_sockaddr_un* u = (const lx_sockaddr_un*)a;
        if (!u->sun_path[0]) {
            Hold g(g_ux);
            auto it = by_name().find(std::string((const char*)a, l));
            if (it != by_name().end()) to = it->second.lock();
            return to ? 0 : -ECONNREFUSED;
        }
        uint32_t mode;
        uint64_t id;
        const int r = node_id(path_of(a, l).c_str(), &mode, &id);
        if (r < 0) return r;
        if ((mode & S_IFMT) != S_IFSOCK) return -ECONNREFUSED;
        Hold g(g_ux);
        auto it = by_file().find(id);
        if (it != by_file().end()) to = it->second.lock();
        return to ? 0 : -ECONNREFUSED;
    }
    int64_t bind(const lx_sockaddr* a, uint32_t l) override {
        if (a && l == 2 && a->sa_family == AF_UNIX) {   // autobind: five hex digits of its own choice
            static std::atomic<uint32_t> next{0};
            lx_sockaddr_un u{};
            u.sun_family = AF_UNIX;
            for (int i = 0; i < 0x100000; i++) {
                snprintf(u.sun_path + 1, 6, "%05x", next++ & 0xfffff);
                if (const int64_t r = bind((const lx_sockaddr*)&u, 8); r != -EADDRINUSE) return r;
            }
            return -ENOSPC;
        }
        if (!a || l <= 2 || l > sizeof(lx_sockaddr_un) + 1 || a->sa_family != AF_UNIX) return -EINVAL;
        { HoldShared g(g_ux); if (!c->addr.empty()) return -EINVAL; }
        const lx_sockaddr_un* u = (const lx_sockaddr_un*)a;
        if (!u->sun_path[0]) {
            Hold g(g_ux);
            const std::string key((const char*)a, l);
            auto& slot = by_name()[key];
            if (slot.lock()) return -EADDRINUSE;
            slot = c;
            c->addr = key;
            return 0;
        }
        const std::string path = path_of(a, l);
        uint64_t id = 0;
        const int r = make_socket_node(path.c_str(), 0777, &id);
        if (r < 0) return r == -EEXIST ? -EADDRINUSE : r;
        Hold g(g_ux);
        by_file()[id] = c;
        c->file = id;
        c->addr.assign((const char*)a, 2);
        c->addr += path;
        c->addr += '\0';
        return 0;
    }
    int64_t connect(const lx_sockaddr* a, uint32_t l) override {
        if (a && l >= 2 && a->sa_family == AF_UNSPEC && !stream) {
            CoreP old;
            Hold g(g_ux);
            old = std::move(c->peer);
            c->state = Core::Idle;
            return 0;
        }
        CoreP to, old;
        const int64_t r = find(a, l, to);
        if (r < 0) return r;
        Tell tell;
        Hold g(g_ux);
        if (to->type != c->type) return -EPROTOTYPE;
        if (to->state == Core::Dead) return -ECONNREFUSED;
        if (c->type == SOCK_DGRAM) {
            old = std::move(c->peer);
            c->peer = to;
            c->state = Core::Connected;
            return 0;
        }
        if (c->state == Core::Connected) return -EISCONN;
        if (c->state != Core::Idle) return -EINVAL;
        if (to->state != Core::Listening || to->shut_r) return -ECONNREFUSED;
        if ((int)to->pending.size() > to->backlog) { block_on(to, c); return -EAGAIN; }
        CoreP s = std::make_shared<Core>(c->type);
        s->state = c->state = Core::Connected;
        s->addr = to->addr;
        s->file = 0;
        s->cred = to->cred;
        s->peer = c;
        s->peer_cred = c->cred;
        c->peer = s;
        c->peer_cred = to->cred;
        to->pending.push_back(s);
        tell.add(to, POLLIN | POLLRDNORM);
        tell.add(c, POLLOUT | POLLWRNORM);
        return 0;
    }
    int64_t listen(int n) override {
        if (c->type == SOCK_DGRAM) return -EOPNOTSUPP;
        Hold g(g_ux);
        if (c->addr.empty() || (c->state != Core::Idle && c->state != Core::Listening)) return -EINVAL;
        c->state = Core::Listening;
        c->backlog = std::min(std::max(n, 0), 4096);
        return 0;
    }
    int64_t accept(Obj** out) override {
        CoreP s;
        {
            Tell tell;
            Hold g(g_ux);
            if (c->state != Core::Listening) return -EINVAL;
            if (c->pending.empty()) return c->shut_r ? -EINVAL : -EAGAIN;
            s = std::move(c->pending.front());
            c->pending.pop_front();
            drained(*c, tell);
        }
        *out = new UnixSock(std::move(s));
        return 0;
    }
    int64_t shutdown(int how) override {
        if (how < 0 || how > 2) return -EINVAL;
        Tell tell;
        Hold g(g_ux);
        const bool r = how != SHUT_WR, w = how != SHUT_RD;
        if (c->type != SOCK_DGRAM && c->state == Core::Idle) return -ENOTCONN;
        if (r) c->shut_r = true;
        if (w) c->shut_w = true;
        if (c->peer && c->type != SOCK_DGRAM) {
            if (w) c->peer->shut_r = true;
            if (r) c->peer->shut_w = true;
            tell.add(c->peer, (w ? POLLIN | POLLRDNORM | POLLRDHUP : 0) | (r ? POLLOUT | POLLWRNORM : 0) | (c->peer->shut_r && c->peer->shut_w ? POLLHUP : 0));
        }
        tell.add(c, POLLIN | POLLOUT | POLLRDHUP | (c->shut_r && c->shut_w ? POLLHUP : 0));
        return 0;
    }
    int64_t sockname(void* to, uint32_t* l, bool peer) override {
        static const uint16_t none = AF_UNIX;
        HoldShared g(g_ux);
        const Core* x = c.get();
        if (peer) {
            if (c->state != Core::Connected || !c->peer) return -ENOTCONN;
            x = c->peer.get();
        }
        if (x->addr.empty()) put_name(to, l, &none, 2);
        else put_name(to, l, x->addr.data(), x->addr.size());
        return 0;
    }
    int64_t setopt(int lvl, int name, const void* v, uint32_t l) override {
        if (lvl != SOL_SOCKET) return -EOPNOTSUPP;
        if (l < 4) return -EINVAL;
        int x;
        memcpy(&x, v, 4);
        Hold g(g_ux);
        switch (name) {
        case SO_SNDBUF: c->sndbuf = std::min(std::max(x, 2304), kBuf) * 2; break;
        case SO_RCVBUF: c->rcvbuf = std::min(std::max(x, 1152), kBuf) * 2; break;
        case SO_PASSCRED: c->passcred = x; break;
        case SO_TYPE: case SO_ERROR: case SO_PEERCRED: case SO_ACCEPTCONN: case SO_DOMAIN: case SO_PROTOCOL: return -ENOPROTOOPT;
        }
        return 0;
    }
    int64_t getopt(int lvl, int name, void* v, uint32_t* l) override {
        if (lvl != SOL_SOCKET) return -EOPNOTSUPP;
        Hold g(g_ux);
        int x = 0;
        switch (name) {
        case SO_TYPE: x = c->type; break;
        case SO_ERROR: x = std::exchange(c->err, 0); break;
        case SO_SNDBUF: x = c->sndbuf; break;
        case SO_RCVBUF: x = c->rcvbuf; break;
        case SO_ACCEPTCONN: x = c->state == Core::Listening; break;
        case SO_DOMAIN: x = AF_UNIX; break;
        case SO_PASSCRED: x = c->passcred; break;
        case SO_RCVLOWAT: x = 1; break;
        case SO_PEERCRED: put_name(v, l, &c->peer_cred, std::min<size_t>(*l, sizeof c->peer_cred)); return 0;
        }
        put_name(v, l, &x, std::min<size_t>(*l, 4));
        return 0;
    }

    int64_t sendmsg(const lx_msghdr* m, int fl) override {
        (void)fl;
        const size_t want = iov_len(m->msg_iov, m->msg_iovlen);
        Msg msg;
        for (lx_cmsghdr* h = CMSG_FIRSTHDR(m); h; h = CMSG_NXTHDR(m, h)) {
            if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
            const size_t n = (h->cmsg_len - CMSG_LEN(0)) / 4;
            if (n > 253) return -EINVAL;
            for (size_t i = 0; i < n; i++) {
                int fd;
                memcpy(&fd, CMSG_DATA(h) + i * 4, 4);
                Ref o = get(fd);
                if (!o) return -EBADF;
                msg.fds.push_back(std::move(o));
            }
        }
        CoreP to, keep;
        if (!stream && m->msg_name && m->msg_namelen) {
            if (c->type == SOCK_SEQPACKET) return -EISCONN;
            const int64_t r = find((const lx_sockaddr*)m->msg_name, m->msg_namelen, to);
            if (r < 0) return r;
        }
        // Copy before the lock: as much as could fit, known only roughly.
        size_t take = want;
        if (stream) {
            HoldShared g(g_ux);
            const size_t used = c->peer ? c->peer->bytes : 0;
            take = std::min(want, (size_t)c->sndbuf > used ? (size_t)c->sndbuf - used : 0);
        } else if (want > (size_t)c->sndbuf) {
            return -EMSGSIZE;
        }
        msg.data.resize(take);
        if (take && !iov_take(m->msg_iov, m->msg_iovlen, 0, msg.data.data(), take)) return -EFAULT;
        Tell tell;
        Hold g(g_ux);
        if (c->shut_w) return -EPIPE;
        if (!to) {
            if (c->state != Core::Connected || !c->peer) return c->type == SOCK_DGRAM ? -ENOTCONN : c->state == Core::Dead ? -EPIPE : -ENOTCONN;
            to = c->peer;
        }
        if (to->state == Core::Dead) return stream ? -EPIPE : -ECONNREFUSED;
        if (to->shut_r) return -EPIPE;
        if (to->type != c->type) return -EPROTOTYPE;
        const size_t limit = (size_t)c->sndbuf;
        if (stream) {
            if (!want) return 0;
            const size_t room = limit > to->bytes ? limit - to->bytes : 0;
            if (!room || !take) return -EAGAIN;
            if (room < take) msg.data.resize(take = room);
            if (msg.fds.empty() && !to->in.empty() && to->in.back().fds.empty() && to->in.back().data.size() + take <= 16384) {
                to->in.back().data += msg.data;
                to->bytes += take;
                tell.add(to, POLLIN | POLLRDNORM);
                return (int64_t)take;
            }
        } else if (to->bytes && to->bytes + take > limit) {
            block_on(to, c);
            return -EAGAIN;
        }
        msg.cred = c->cred;
        if (!stream) msg.from = c->addr;
        to->in.push_back(std::move(msg));
        to->bytes += take;
        tell.add(to, POLLIN | POLLRDNORM);
        return (int64_t)take;
    }
    int64_t recvmsg(lx_msghdr* m, int fl) override {
        const bool peek = fl & MSG_PEEK;
        const size_t want = iov_len(m->msg_iov, m->msg_iovlen);
        m->msg_flags = 0;
        std::vector<Ref> fds;
        std::deque<Msg> old;
        lx_ucred cred{};
        bool have_cred = false;
        size_t done = 0;
        int64_t result = 0;
        {
            Tell tell;
            Hold g(g_ux);
            if (stream && c->state == Core::Idle) return -EINVAL;
            if (c->state == Core::Listening) return -EINVAL;
            if (c->in.empty()) {
                if (c->err) return -std::exchange(c->err, 0);
                if (c->shut_r) { m->msg_namelen = 0; m->msg_controllen = 0; return 0; }
                if (c->type == SOCK_SEQPACKET && c->state != Core::Connected) return -ENOTCONN;
                return -EAGAIN;
            }
            if (!stream) {
                Msg& f = c->in.front();
                done = std::min(want, f.data.size());
                if (!iov_give(m->msg_iov, m->msg_iovlen, 0, f.data.data(), done)) return -EFAULT;
                if (done < f.data.size()) m->msg_flags |= MSG_TRUNC;
                result = (int64_t)((fl & MSG_TRUNC) ? f.data.size() : done);
                if (m->msg_name) put_name(m->msg_name, &m->msg_namelen, f.from.data(), f.from.size());
                else m->msg_namelen = 0;
                fds = f.fds;
                cred = f.cred;
                have_cred = true;
                if (!peek) {
                    c->bytes -= f.data.size();
                    old.push_back(std::move(f));
                    c->in.pop_front();
                }
            } else {
                m->msg_namelen = 0;
                for (size_t i = 0; done < want && i < c->in.size();) {
                    Msg& f = c->in[i];
                    if (done && !f.fds.empty()) break;
                    const size_t k = std::min(want - done, f.left());
                    if (!iov_give(m->msg_iov, m->msg_iovlen, done, f.data.data() + f.off, k)) {
                        if (done) break;
                        return -EFAULT;
                    }
                    const bool had = !f.fds.empty();
                    if (!have_cred) { cred = f.cred; have_cred = true; }
                    if (had) { if (peek) fds = f.fds; else fds = std::move(f.fds); f.fds.resize(peek ? f.fds.size() : 0); }
                    done += k;
                    if (peek) i++;
                    else {
                        f.off += k;
                        c->bytes -= k;
                        if (!f.left()) { old.push_back(std::move(f)); c->in.pop_front(); }
                    }
                    if (had) break;
                }
                result = (int64_t)done;
            }
            if (!peek) drained(*c, tell);
        }
        size_t used = 0;
        if (c->passcred && have_cred) put_cmsg(m, used, SOL_SOCKET, SCM_CREDENTIALS, &cred, sizeof cred);
        if (!fds.empty()) {
            const size_t room = m->msg_control && m->msg_controllen > used + CMSG_LEN(0) ? (m->msg_controllen - used - CMSG_LEN(0)) / 4 : 0;
            std::vector<int> n;
            for (auto& r : fds) {
                if (n.size() >= room) { m->msg_flags |= MSG_CTRUNC; break; }
                const int fd = install(std::exchange(r.p, nullptr), fl & MSG_CMSG_CLOEXEC);
                if (fd < 0) { m->msg_flags |= MSG_CTRUNC; break; }
                n.push_back(fd);
            }
            if (!n.empty()) put_cmsg(m, used, SOL_SOCKET, SCM_RIGHTS, n.data(), n.size() * 4);
        }
        m->msg_controllen = used;
        return result;
    }
    ssize_t readv(const lx_iovec* v, int n) override {
        lx_msghdr m{};
        m.msg_iov = const_cast<lx_iovec*>(v);
        m.msg_iovlen = (size_t)n;
        return recvmsg(&m, 0);
    }
    ssize_t writev(const lx_iovec* v, int n) override {
        lx_msghdr m{};
        m.msg_iov = const_cast<lx_iovec*>(v);
        m.msg_iovlen = (size_t)n;
        return sendmsg(&m, 0);
    }
    unsigned poll_mask(bool) override {
        Hold g(g_ux);
        unsigned m = 0;
        if (c->err) m |= POLLERR;
        if (c->state == Core::Listening) return m | (c->pending.empty() ? 0 : POLLIN | POLLRDNORM);
        if (!c->in.empty()) m |= POLLIN | POLLRDNORM;
        if (c->shut_r) m |= POLLIN | POLLRDNORM | POLLRDHUP;
        if (c->shut_r && c->shut_w) m |= POLLHUP;
        if (c->type != SOCK_DGRAM && c->state == Core::Idle) return m | POLLHUP | POLLOUT | POLLWRNORM;
        if (c->shut_w || !c->peer || c->peer->state == Core::Dead || c->peer->room((size_t)c->sndbuf)) m |= POLLOUT | POLLWRNORM;
        else if (c->type != SOCK_STREAM) block_on(c->peer, c);
        return m;
    }
    int64_t ioctl(unsigned long req, void* arg) override {
        if (req != FIONREAD && req != SIOCOUTQ) return Obj::ioctl(req, arg);
        HoldShared g(g_ux);
        if (c->state == Core::Listening) return -EINVAL;   // kqueue.cpp tells listeners by this
        if (req == FIONREAD) *(int*)arg = (int)(stream ? c->bytes : c->in.empty() ? 0 : c->in.front().data.size());
        else *(int*)arg = stream && c->peer ? (int)c->peer->bytes : 0;
        return 0;
    }
};
}  // namespace

int open_fifo(uint64_t ino, int fl) {
    std::shared_ptr<Pipe> p;
    {
        Hold g(g_fifo_mu);
        auto& slot = fifos()[ino];
        p = slot.lock();
        if (!p) slot = p = std::make_shared<Pipe>();
        if ((fl & O_ACCMODE) == O_WRONLY && (fl & O_NONBLOCK)) {
            Hold h(p->mu);
            if (!p->readers) return -ENXIO;
        }
    }
    const int keep = fl & (O_ACCMODE | O_NONBLOCK | O_APPEND);
    Ref e(new PipeEnd(p, keep, ino));
    const int acc = fl & O_ACCMODE;
    p->q.notify(POLLPRI);   // whoever waits in open() for this end
    if (acc != O_RDWR && !(fl & O_NONBLOCK)) {
        uint64_t before;
        { Hold g(p->mu); before = acc == O_RDONLY ? p->opened_w : p->opened_r; }
        const int64_t r = wait_on(e.get(), [&]() -> int64_t {
            Hold g(p->mu);
            if (acc == O_RDONLY) return p->writers || p->opened_w != before ? 0 : -EAGAIN;
            return p->readers || p->opened_r != before ? 0 : -EAGAIN;
        });
        if (r < 0) return (int)r;
    }
    return install(std::exchange(e.p, nullptr), fl & O_CLOEXEC);
}
int unix_socket(int type, bool cloexec, bool nonblock) {
    if (type == SOCK_RAW) type = SOCK_DGRAM;
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET) return -ESOCKTNOSUPPORT;
    UnixSock* s = new UnixSock(std::make_shared<Core>(type));
    if (nonblock) s->flags |= O_NONBLOCK;
    return install(s, cloexec);
}
SockOps* unix_ops(Obj* o) { return o->kind == Kind::Unix ? static_cast<UnixSock*>(o) : nullptr; }
}  // namespace lx
using namespace lx;

extern "C" {
int lx_pipe2(int fd[2], int fl) {
    auto p = std::make_shared<Pipe>();
    const int keep = fl & O_NONBLOCK;
    Ref r(new PipeEnd(p, O_RDONLY | keep, 0)), w(new PipeEnd(p, O_WRONLY | keep, 0));
    const int a = install(std::exchange(r.p, nullptr), fl & O_CLOEXEC);
    if (a < 0) return ret(a);
    const int b = install(std::exchange(w.p, nullptr), fl & O_CLOEXEC);
    if (b < 0) { close_fd(a); return ret(b); }
    fd[0] = a;
    fd[1] = b;
    return 0;
}
int lx_pipe(int fd[2]) { return lx_pipe2(fd, 0); }
int lx_socketpair(int dom, int type, int, int sv[2]) {
    if (dom != AF_UNIX) return ret(-EOPNOTSUPP);
    const int t = type & 0xf;
    if (t != SOCK_STREAM && t != SOCK_DGRAM && t != SOCK_SEQPACKET) return ret(-ESOCKTNOSUPPORT);
    auto x = std::make_shared<Core>(t), y = std::make_shared<Core>(t);
    x->state = y->state = Core::Connected;
    x->peer = y;
    y->peer = x;
    x->peer_cred = y->peer_cred = x->cred;
    Obj *ox = new UnixSock(x), *oy = new UnixSock(y);
    if (type & SOCK_NONBLOCK) { ox->flags |= O_NONBLOCK; oy->flags |= O_NONBLOCK; }
    const int a = install(ox, type & SOCK_CLOEXEC);
    if (a < 0) { oy->unref(); return ret(a); }
    const int b = install(oy, type & SOCK_CLOEXEC);
    if (b < 0) { close_fd(a); return ret(b); }
    sv[0] = a;
    sv[1] = b;
    return 0;
}
}

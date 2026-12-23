// Pseudo terminals (xnu bsd/kern/tty_ptmx.c + the tty.c line discipline, the parts a shell needs).
//
// A pty is a host stream socketpair: the master's guest fd holds one end (m), the slave's guest fds hold
// dups of the other (s). Reads are plain host reads, so read/select/kqueue readiness comes for free.
// Writes go through here: what the master writes is terminal input (ICRNL, ISIG, ICANON line editing,
// ECHO back to the master), what the slave writes is output (OPOST/ONLCR). The termios, window size,
// session and foreground process group live in the Pty, not in the host sockets.
// Not done: VEOF on an empty line (a stream socket cannot carry a zero-length read), packet mode,
// SIGHUP when the master closes (the slave sees EOF instead, as after the hangup).
#include "kern/pty.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "kern/guest_abi.h"
#include "kern/hostio.h"

namespace kern {

#pragma pack(push, 4)
struct PtyTermios { uint32_t iflag, oflag, cflag, lflag; uint8_t cc[20]; uint32_t ispeed, ospeed; };   // armv7 (44)
#pragma pack(pop)
static_assert(sizeof(PtyTermios) == 44);

// Darwin termios bits (bsd/sys/termios.h)
enum : uint32_t {
    kINLCR = 0x40, kIGNCR = 0x80, kICRNL = 0x100, kISTRIP = 0x20,
    kOPOST = 0x1, kONLCR = 0x2, kOCRNL = 0x10,
    kECHOE = 0x2, kECHOK = 0x4, kECHO = 0x8, kECHONL = 0x10, kECHOCTL = 0x40, kISIG = 0x80, kICANON = 0x100,
    kIEXTEN = 0x400, kNOFLSH = 0x80000000u,
};
enum { kVEOF = 0, kVEOL = 1, kVEOL2 = 2, kVERASE = 3, kVWERASE = 4, kVKILL = 5, kVREPRINT = 6, kVINTR = 8, kVQUIT = 9,
       kVSUSP = 10, kVLNEXT = 14 };
constexpr uint8_t kDisabled = 0xff;   // _POSIX_VDISABLE

struct Pty {
    int idx = -1;
    int m = -1;                 // master end: owned by the master's HostFile
    int s = -1;                 // slave end: the Pty's own copy, dup'd for every slave open
    std::mutex mu;
    PtyTermios t{};
    uint16_t ws[4] = {24, 80, 0, 0};   // struct winsize: rows, cols, xpixel, ypixel
    int sid = 0, pgrp = 0;      // controlling session and its foreground process group (0 = none)
    bool locked = true;         // unlockpt() not called yet: slave open fails
    bool master_open = true;
    int slaves = 0;             // live slave HostFiles
    bool lnext = false;         // VLNEXT seen: next byte is literal
    std::string line;           // ICANON: the line being edited
    uint32_t uid = 501, gid = 4;   // slave owner (grantpt gives it to the caller, mobile) and group tty; chown changes them
    uint16_t mode = 0620;          // slave permissions; chmod changes them
    ~Pty() { if (s >= 0) hostio::close(s); }
};

struct PtyEnd {
    std::shared_ptr<Pty> p;
    bool master;
    PtyEnd(std::shared_ptr<Pty> q, bool mst) : p(std::move(q)), master(mst) {}
    ~PtyEnd() {
        std::lock_guard<std::mutex> g(p->mu);
        if (master) { p->master_open = false; return; }
        // Last slave gone (its host fd is already closed: ~HostFile closes fd before its members):
        // drop our copy too, so the master reads EOF (ptmx_read: !TS_CONNECTED).
        if (--p->slaves == 0 && p->s >= 0) {
#ifndef __APPLE__
            // Linux gives the master ECONNRESET, not EOF, if its peer closes with input unread.
            char b[4096];
            while (hostio::recvfrom(p->s, b, sizeof b, MSG_DONTWAIT, nullptr, nullptr) > 0) {}
#endif
            hostio::close(p->s);
            p->s = -1;
        }
    }
};

namespace pty {
namespace {

std::mutex g_mu;
std::map<int, std::weak_ptr<Pty>> g_ptys;

void default_termios(PtyTermios& t) {
    memset(&t, 0, sizeof t);
    t.iflag = 0x2b02;   // BRKINT | ICRNL | IXON | IXANY | IMAXBEL (ttydefaults.h TTYDEF_IFLAG)
    t.oflag = 0x3;      // OPOST | ONLCR
    t.cflag = 0x4b00;   // CREAD | CS8 | HUPCL
    t.lflag = 0x5cb;    // ECHOKE | ECHOE | ECHOK | ECHO | ECHOCTL | ISIG | ICANON | IEXTEN
    static const uint8_t cc[20] = {4, 0xff, 0xff, 0x7f, 23, 21, 18, 0xff, 3, 28, 26, 25, 17, 19, 22, 15, 1, 0, 20, 0xff};
    memcpy(t.cc, cc, sizeof cc);
    t.ispeed = t.ospeed = 38400;
}

int session_of(const Task& t) { return t.sid ? t.sid : t.pid; }
int pgrp_of(const Task& t) { return t.pgid ? t.pgid : t.pid; }

std::shared_ptr<Pty> find(int idx) {
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_ptys.find(idx);
    if (it == g_ptys.end()) return nullptr;
    auto p = it->second.lock();
    if (!p) g_ptys.erase(it);
    return p;
}

// The pty whose controlling session is the caller's (for /dev/tty).
std::shared_ptr<Pty> ctty_of(const Task& t) {
    const int sid = session_of(t);
    std::lock_guard<std::mutex> g(g_mu);
    for (auto it = g_ptys.begin(); it != g_ptys.end();) {
        auto p = it->second.lock();
        if (!p) { it = g_ptys.erase(it); continue; }
        if (p->sid == sid) return p;
        ++it;
    }
    return nullptr;
}

void signal_pgrp(Kernel& k, int pgrp, int sig) {
    if (pgrp <= 0) return;
    std::lock_guard<std::mutex> g(k.ipc.mu);
    for (auto& tp : k.tasks) {
        Task* t = tp.get();
        if (t->zombie || t->reaped || t->pid <= 1 || pgrp_of(*t) != pgrp) continue;
        k.post_signal(*t, sig);
    }
}

// xnu: a session leader's exit takes the session off its controlling tty (t_session cleared), so another session
// may claim it. Ours keeps the sid: one whose leader is gone counts as free. apt (Cydia) runs each dpkg step in a
// new session on the same pty: TIOCSCTTY for the second one failed with EPERM and Cydia waited forever.
static bool session_live(Kernel& k, int sid) {
    if (sid <= 0) return false;
    std::lock_guard<std::mutex> g(k.ipc.mu);
    for (auto& tp : k.tasks)
        if (tp->pid == sid && !tp->zombie && !tp->reaped) return true;
    return false;
}

void write_all(int fd, const std::string& b) {
    size_t off = 0;
    while (off < b.size()) {
        ssize_t n = hostio::write(fd, b.data() + off, b.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;   // EAGAIN on a non-blocking end, or the other side is gone
        off += (size_t)n;
    }
}

// Throw away what the slave has not read yet (TIOCFLUSH FREAD, TCSAFLUSH, a signal character).
void drain(int fd) {
    if (fd < 0) return;
    char b[4096];
    while (hostio::recvfrom(fd, b, sizeof b, MSG_DONTWAIT, nullptr, nullptr) > 0) {}
}

// Output processing (tty.c ttyoutput): OPOST with ONLCR / OCRNL.
void out_char(const PtyTermios& t, std::string& o, uint8_t c) {
    if (t.oflag & kOPOST) {
        if (c == '\n' && (t.oflag & kONLCR)) { o += "\r\n"; return; }
        if (c == '\r' && (t.oflag & kOCRNL)) { o += '\n'; return; }
    }
    o += (char)c;
}

// ECHO of one input byte (tty.c ttyecho): control characters as ^X with ECHOCTL.
void echo_char(const PtyTermios& t, std::string& e, uint8_t c) {
    if ((t.lflag & kECHOCTL) && ((c < 0x20 && c != '\t' && c != '\n') || c == 0x7f)) {
        e += '^';
        e += (char)(c == 0x7f ? '?' : c + '@');
        return;
    }
    out_char(t, e, c);
}

bool is_cc(const PtyTermios& t, int i, uint8_t c) { return t.cc[i] != kDisabled && t.cc[i] == c; }

// Terminal input (tty.c ttyinput), called with p.mu held. Bytes for the slave go to `in`, echo for the
// master to `echo`, signals for the foreground group to `sigs`.
void input(Pty& p, const uint8_t* b, size_t n, std::string& in, std::string& echo, std::vector<int>& sigs) {
    const PtyTermios& t = p.t;
    const bool canon = t.lflag & kICANON, doecho = t.lflag & kECHO;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (t.iflag & kISTRIP) c &= 0x7f;
        if (p.lnext) {   // literal
            p.lnext = false;
            if (canon) p.line += (char)c; else in += (char)c;
            if (doecho) echo_char(t, echo, c);
            continue;
        }
        if ((t.lflag & kIEXTEN) && is_cc(t, kVLNEXT, c)) {
            p.lnext = true;
            if (doecho && (t.lflag & kECHOE)) echo += "^\b";
            continue;
        }
        if (c == '\r') {
            if (t.iflag & kIGNCR) continue;
            if (t.iflag & kICRNL) c = '\n';
        } else if (c == '\n' && (t.iflag & kINLCR)) {
            c = '\r';
        }
        if (t.lflag & kISIG) {
            int sig = is_cc(t, kVINTR, c) ? gabi::SIGINT_ : is_cc(t, kVQUIT, c) ? gabi::SIGQUIT_ : is_cc(t, kVSUSP, c) ? gabi::SIGTSTP_ : 0;
            if (sig) {
                if (!(t.lflag & kNOFLSH)) { p.line.clear(); in.clear(); drain(p.s); }
                if (doecho) echo_char(t, echo, c);
                sigs.push_back(sig);
                continue;
            }
        }
        if (canon) {
            if (is_cc(t, kVERASE, c) || c == '\b') {
                if (!p.line.empty()) {
                    p.line.pop_back();
                    if (doecho) echo += (t.lflag & kECHOE) ? "\b \b" : "\b";
                }
                continue;
            }
            if (is_cc(t, kVKILL, c)) {
                if (doecho && (t.lflag & kECHOE)) for (size_t j = 0; j < p.line.size(); j++) echo += "\b \b";
                else if (doecho) { echo_char(t, echo, c); if (t.lflag & kECHOK) out_char(t, echo, '\n'); }
                p.line.clear();
                continue;
            }
            if ((t.lflag & kIEXTEN) && is_cc(t, kVWERASE, c)) {
                auto erase1 = [&] { p.line.pop_back(); if (doecho) echo += "\b \b"; };
                while (!p.line.empty() && (p.line.back() == ' ' || p.line.back() == '\t')) erase1();
                while (!p.line.empty() && p.line.back() != ' ' && p.line.back() != '\t') erase1();
                continue;
            }
            if ((t.lflag & kIEXTEN) && is_cc(t, kVREPRINT, c)) {
                if (doecho) { echo_char(t, echo, c); out_char(t, echo, '\n'); for (char ch : p.line) echo_char(t, echo, (uint8_t)ch); }
                continue;
            }
            if (is_cc(t, kVEOF, c)) {   // line goes to the reader without the EOF byte
                in += p.line;
                p.line.clear();
                continue;
            }
            p.line += (char)c;
            if (doecho) echo_char(t, echo, c);
            else if (c == '\n' && (t.lflag & kECHONL)) out_char(t, echo, c);
            if (c == '\n' || is_cc(t, kVEOL, c) || is_cc(t, kVEOL2, c)) {
                in += p.line;
                p.line.clear();
            }
            continue;
        }
        in += (char)c;
        if (doecho) echo_char(t, echo, c);
    }
}

std::shared_ptr<HostFile> new_end(int fd, const std::shared_ptr<Pty>& p, bool master) {
    auto f = std::make_shared<HostFile>(fd);
    f->gpath = master ? "/dev/ptmx" : "/dev/ttys" + std::string(3 - std::min<size_t>(3, std::to_string(p->idx).size()), '0') + std::to_string(p->idx);
    f->pty = std::make_shared<PtyEnd>(p, master);
    return f;
}

// Slave open (ptsd_open). A session leader without a controlling terminal gets this one unless O_NOCTTY.
bool open_slave(Kernel& k, const std::shared_ptr<Pty>& p, int flags, Ret& r) {
    int fd;
    const bool has_ctty = ctty_of(k.task()) != nullptr;
    {
        std::lock_guard<std::mutex> g(p->mu);
        if (p->locked || p->s < 0 || !p->master_open) { r = Ret::fail(EIO); return true; }
        fd = hostio::fcntl(p->s, F_DUPFD, 0);
        if (fd < 0) { r = Ret::fail(errno); return true; }
        p->slaves++;
        Task& t = k.task();
        if (!(flags & gabi::O_NOCTTY_) && session_of(t) == t.pid && !p->sid && !has_ctty) {
            p->sid = t.pid;
            p->pgrp = pgrp_of(t);
        }
    }
    if (flags & gabi::O_NONBLOCK_) hostio::fcntl(fd, F_SETFL, hostio::fcntl(fd, F_GETFL) | O_NONBLOCK);
    auto f = new_end(fd, p, false);
    int gfd = k.task().fds.install(f, 0, (flags & gabi::O_CLOEXEC_) != 0);
    r = gfd < 0 ? Ret::fail(EMFILE) : Ret::ok(gfd);
    return true;
}

}  // namespace

bool open_hook(Kernel& k, const std::string& guest_path, int flags, Ret& r) {
    const std::string g = k.vfs.normalize(guest_path, k.cwd());
    if (g == "/dev/ptmx") {   // ptmx_open: a new master
        int sv[2];
        if (hostio::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { r = Ret::fail(errno); return true; }
        auto p = std::make_shared<Pty>();
        p->m = sv[0];
        p->s = sv[1];
        default_termios(p->t);
        {
            std::lock_guard<std::mutex> l(g_mu);
            int idx = 0;
            for (auto it = g_ptys.begin(); it != g_ptys.end();) {   // lowest free index; drop dead entries
                if (it->second.expired()) { it = g_ptys.erase(it); continue; }
                if (it->first == idx) idx++;
                ++it;
            }
            p->idx = idx;
            g_ptys[idx] = p;
        }
        if (flags & gabi::O_NONBLOCK_) hostio::fcntl(p->m, F_SETFL, hostio::fcntl(p->m, F_GETFL) | O_NONBLOCK);
        auto f = new_end(p->m, p, true);
        int gfd = k.task().fds.install(f, 0, (flags & gabi::O_CLOEXEC_) != 0);
        r = gfd < 0 ? Ret::fail(EMFILE) : Ret::ok(gfd);
        if (k.trace) fprintf(stderr, "[pty] %d open /dev/ptmx -> fd %d (ttys%03d)\n", k.task().pid, gfd, p->idx);
        return true;
    }
    if (g.rfind("/dev/ttys", 0) == 0 && g.size() == 12 && isdigit((unsigned char)g[9]) && isdigit((unsigned char)g[10]) &&
        isdigit((unsigned char)g[11])) {
        auto p = find(atoi(g.c_str() + 9));
        if (!p) { r = Ret::fail(ENXIO); return true; }
        return open_slave(k, p, flags, r);
    }
    if (g == "/dev/tty") {   // cttyopen: the caller's controlling terminal, if it is one of ours
        auto p = ctty_of(k.task());
        if (!p) return false;   // host /dev/tty path (vfs.cpp)
        return open_slave(k, p, flags | gabi::O_NOCTTY_, r);
    }
    return false;
}

bool write_hook(Kernel& k, HostFile& f, const void* buf, size_t n, Ret& r) {
    if (!f.pty) return false;
    Pty& p = *f.pty->p;
    std::string out, echo;
    std::vector<int> sigs;
    int echo_fd = -1, pgrp = 0;
    {
        std::lock_guard<std::mutex> g(p.mu);
        if (f.pty->master) {
            input(p, static_cast<const uint8_t*>(buf), n, out, echo, sigs);
            echo_fd = p.s;
            pgrp = p.pgrp;
        } else {
            for (size_t i = 0; i < n; i++) out_char(p.t, out, static_cast<const uint8_t*>(buf)[i]);
        }
    }
    if (!f.pty->master) {   // slave output: one write, so a short count maps back to input bytes poorly; keep it simple
        if (out.size() == n) {
            ssize_t w = hostio::write(f.fd, out.data(), out.size());
            r = w < 0 ? Ret::fail(errno) : Ret::ok(w);
        } else {
            ssize_t w = hostio::write(f.fd, out.data(), out.size());
            if (w < 0) { r = Ret::fail(errno); return true; }
            if ((size_t)w < out.size()) write_all(f.fd, out.substr((size_t)w));
            r = Ret::ok((int64_t)n);
        }
        return true;
    }
    if (!echo.empty() && echo_fd >= 0) write_all(echo_fd, echo);
    if (!out.empty()) write_all(f.fd, out);
    for (int sig : sigs) signal_pgrp(k, pgrp, sig);
    r = Ret::ok((int64_t)n);
    return true;
}

bool ioctl_hook(Kernel& k, HostFile& f, uint32_t cmd, uint32_t arg, Ret& r) {
    if (!f.pty) return false;
    Pty& p = *f.pty->p;
    auto& mem = k.mem();
    switch (cmd) {
    case 0x20007454: r = f.pty->master ? Ret::ok(0) : Ret::fail(ENOTTY); return true;   // TIOCPTYGRANT
    case 0x20007452: {                                                                   // TIOCPTYUNLK
        if (!f.pty->master) { r = Ret::fail(ENOTTY); return true; }
        std::lock_guard<std::mutex> g(p.mu);
        p.locked = false;
        r = Ret::ok(0);
        return true;
    }
    case 0x40807453: {                                                                   // TIOCPTYGNAME (128 bytes)
        if (!f.pty->master) { r = Ret::fail(ENOTTY); return true; }
        char name[128] = {};
        snprintf(name, sizeof name, "/dev/ttys%03d", p.idx);
        r = mem.write(arg, name, sizeof name) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x402c7413: {                                                                   // TIOCGETA
        PtyTermios t;
        { std::lock_guard<std::mutex> g(p.mu); t = p.t; }
        r = mem.write(arg, &t, sizeof t) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x802c7414: case 0x802c7415: case 0x802c7416: {                                 // TIOCSETA / SETAW / SETAF
        PtyTermios t;
        if (!mem.read(arg, &t, sizeof t)) { r = Ret::fail(EFAULT); return true; }
        std::lock_guard<std::mutex> g(p.mu);
        const bool was_canon = p.t.lflag & kICANON;
        p.t = t;
        if (cmd == 0x802c7416) { p.line.clear(); drain(p.s); }
        // Leaving canonical mode hands the partial line to the reader (ttsetattr: ttypend).
        if (was_canon && !(t.lflag & kICANON) && !p.line.empty() && p.master_open) { write_all(p.m, p.line); p.line.clear(); }
        r = Ret::ok(0);
        return true;
    }
    case 0x40087468: {                                                                   // TIOCGWINSZ
        uint16_t w[4];
        { std::lock_guard<std::mutex> g(p.mu); memcpy(w, p.ws, sizeof w); }
        r = mem.write(arg, w, sizeof w) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x80087467: {                                                                   // TIOCSWINSZ: SIGWINCH on change
        uint16_t w[4];
        if (!mem.read(arg, w, sizeof w)) { r = Ret::fail(EFAULT); return true; }
        int pg;
        bool changed;
        {
            std::lock_guard<std::mutex> g(p.mu);
            changed = memcmp(w, p.ws, sizeof w) != 0;
            memcpy(p.ws, w, sizeof w);
            pg = p.pgrp;
        }
        if (changed) signal_pgrp(k, pg, gabi::SIGWINCH_);
        r = Ret::ok(0);
        return true;
    }
    case 0x20007461: {                                                                   // TIOCSCTTY
        Task& t = k.task();
        if (session_of(t) != t.pid) { r = Ret::fail(EPERM); return true; }   // session leaders only
        auto cur = ctty_of(t);
        int held;
        { std::lock_guard<std::mutex> g(p.mu); held = p.sid; }
        const bool held_live = held && held != t.pid && session_live(k, held);
        std::lock_guard<std::mutex> g(p.mu);
        if ((cur && cur.get() != &p) || (p.sid && p.sid != t.pid && (p.sid != held || held_live))) { r = Ret::fail(EPERM); return true; }
        p.sid = t.pid;
        p.pgrp = pgrp_of(t);
        r = Ret::ok(0);
        return true;
    }
    case 0x20007471: {                                                                   // TIOCNOTTY
        std::lock_guard<std::mutex> g(p.mu);
        if (p.sid == session_of(k.task())) { if (p.sid == k.task().pid) { p.sid = 0; p.pgrp = 0; } r = Ret::ok(0); }
        else r = Ret::fail(ENOTTY);
        return true;
    }
    case 0x40047477: {                                                                   // TIOCGPGRP
        int32_t pg;
        { std::lock_guard<std::mutex> g(p.mu); pg = p.pgrp ? p.pgrp : 0; }
        r = mem.write(arg, &pg, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x80047476: {                                                                   // TIOCSPGRP
        int32_t pg;
        if (!mem.read(arg, &pg, 4)) { r = Ret::fail(EFAULT); return true; }
        std::lock_guard<std::mutex> g(p.mu);
        p.pgrp = pg;
        r = Ret::ok(0);
        return true;
    }
    case 0x40047463: {                                                                   // TIOCGSID
        int32_t sid;
        { std::lock_guard<std::mutex> g(p.mu); sid = p.sid; }
        if (!sid) { r = Ret::fail(ENOTTY); return true; }
        r = mem.write(arg, &sid, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x80047410: {                                                                   // TIOCFLUSH
        std::lock_guard<std::mutex> g(p.mu);
        p.line.clear();
        drain(p.s);
        r = Ret::ok(0);
        return true;
    }
    case 0x4004667a: {                                                                   // FIODTYPE: D_TTY (ttyname, isatty)
        int32_t d = 3;
        r = mem.write(arg, &d, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x40047473: case 0x4004741a: {                                                  // TIOCOUTQ, TIOCGETD: 0
        int32_t z = 0;
        r = mem.write(arg, &z, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        return true;
    }
    case 0x8004741b: case 0x2000740d: case 0x2000740e: case 0x2000745e:                  // TIOCSETD, EXCL, NXCL, DRAIN
    case 0x2000746f: case 0x2000746e: case 0x80047470:                                   // TIOCSTOP, TIOCSTART, TIOCPKT
        r = Ret::ok(0);
        return true;
    case 0x80017472: {                                                                   // TIOCSTI: as if typed
        uint8_t c;
        if (!mem.read(arg, &c, 1)) { r = Ret::fail(EFAULT); return true; }
        std::string out, echo;
        std::vector<int> sigs;
        int pg;
        { std::lock_guard<std::mutex> g(p.mu); input(p, &c, 1, out, echo, sigs); pg = p.pgrp; }
        std::lock_guard<std::mutex> g(p.mu);
        if (!echo.empty() && p.s >= 0) write_all(p.s, echo);
        if (!out.empty() && p.master_open) write_all(p.m, out);
        for (int sig : sigs) signal_pgrp(k, pg, sig);
        r = Ret::ok(0);
        return true;
    }
    }
    return false;   // FIONBIO, FIONREAD, FIOCLEX...: the generic handlers work on the host socket
}

// st_rdev goes to the guest, so it is Darwin's encoding (major << 24 | minor), not the host's.
static inline dev_t tty_dev(int major, int minor) {
#ifdef __APPLE__
    return makedev(major, minor);
#else
    return (dev_t)major << 24 | (dev_t)minor;
#endif
}

bool fstat_hook(HostFile& f, struct stat& s) {
    if (!f.pty) return false;
    // ptmx and ptsd majors are dynamic in xnu (cdevsw_add(-15)); the first free slots on iOS 6 are 15 / 16.
    s.st_mode = S_IFCHR | (f.pty->master ? 0666 : f.pty->p->mode);
    s.st_rdev = f.pty->master ? tty_dev(15, 0) : tty_dev(16, f.pty->p->idx);
    if (!f.pty->master) { s.st_uid = f.pty->p->uid; s.st_gid = f.pty->p->gid; }
    s.st_size = 0;
    s.st_blocks = 0;
    s.st_nlink = 1;
    return true;
}

std::vector<std::string> dev_names() {
    std::vector<std::string> v{"ptmx"};
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [idx, w] : g_ptys) {
        if (w.expired()) continue;
        char n[16];
        snprintf(n, sizeof n, "ttys%03d", idx);
        v.push_back(n);
    }
    return v;
}

// The pty a guest path names: true for /dev/ptmx (p stays null) or a live /dev/ttysNNN.
static bool node(Kernel& k, const std::string& guest_path, std::shared_ptr<Pty>& p) {
    const std::string g = k.vfs.normalize(guest_path, k.cwd());
    if (g == "/dev/ptmx") return true;
    if (g.rfind("/dev/ttys", 0) != 0 || g.size() != 12 || !isdigit((unsigned char)g[9]) || !isdigit((unsigned char)g[10]) ||
        !isdigit((unsigned char)g[11]))
        return false;
    p = find(atoi(g.c_str() + 9));
    return p != nullptr;   // no such pty: ENOENT from the host lookup
}

bool stat_hook(Kernel& k, const std::string& guest_path, struct stat& s) {
    std::shared_ptr<Pty> p;
    if (!node(k, guest_path, p)) return false;
    const int idx = p ? p->idx : -1;
    memset(&s, 0, sizeof s);
    s.st_mode = S_IFCHR | (p ? p->mode : 0666);
    s.st_rdev = idx < 0 ? tty_dev(15, 0) : tty_dev(16, idx);
    s.st_nlink = 1;
    s.st_uid = p ? p->uid : 0;
    s.st_gid = p ? p->gid : 4;   // tty
    s.st_blksize = 4096;
    s.st_dev = k.vfs.guest_dev("/dev");
    return true;
}

static void set_attr(Pty& p, int mode, uint32_t uid, uint32_t gid) {
    if (mode >= 0) p.mode = (uint16_t)(mode & 07777);
    if (uid != 0xffffffffu) p.uid = uid;
    if (gid != 0xffffffffu) p.gid = gid;
}

// SCM_RIGHTS passes only the host fd. The pty travels beside it, keyed by the socket's inode (xnu soo_stat:
// unique per socket), and holds the end alive until the receiver takes it (the sender may close first).
namespace {
std::mutex g_sent_mu;
std::map<ino_t, std::shared_ptr<PtyEnd>> g_sent;
ino_t sock_ino(int fd) {
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode) ? st.st_ino : 0;
}
}  // namespace

void note_send(const HostFile& f) {
    if (!f.pty) return;
    if (ino_t i = sock_ino(f.fd)) {
        std::lock_guard<std::mutex> g(g_sent_mu);
        g_sent[i] = f.pty;
    }
}

void note_recv(HostFile& f) {
    ino_t i = sock_ino(f.fd);
    if (!i) return;
    std::shared_ptr<PtyEnd> e;
    {
        std::lock_guard<std::mutex> g(g_sent_mu);
        auto it = g_sent.find(i);
        if (it == g_sent.end()) return;
        e = std::move(it->second);
        g_sent.erase(it);
    }
    f.pty = e;   // the sender's end, shared as dup() shares it
    char name[24];
    snprintf(name, sizeof name, "/dev/ttys%03d", e->p->idx);
    f.gpath = e->master ? "/dev/ptmx" : name;
}

bool set_attr_hook(Kernel& k, const std::string& guest_path, int mode, uint32_t uid, uint32_t gid) {
    std::shared_ptr<Pty> p;
    if (!node(k, guest_path, p)) return false;
    if (p) set_attr(*p, mode, uid, gid);   // ptmx itself: accepted, nothing kept
    return true;
}

bool fset_attr_hook(HostFile& f, int mode, uint32_t uid, uint32_t gid) {
    if (!f.pty) return false;
    if (!f.pty->master) set_attr(*f.pty->p, mode, uid, gid);
    return true;
}

}  // namespace pty
}  // namespace kern

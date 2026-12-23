// The emulated pty (kern/pty.cpp: Darwin termios over a socketpair) next to a real Linux pty fed the same
// bytes: echo, what the reader gets, the signal raised, output processing. The guest -> Linux tables are
// here only; the core never hands termios, tty ioctls or signals to the host. Linux only.
// Build: ninja pty_test. Under sanitizers: g++ -std=c++20 -fsigned-char -fsanitize=address,undefined
//   -ffunction-sections -fdata-sections -Wl,--gc-sections -Iplat/linux/compat -I. plat/tests/pty_test.cpp
//   plat/linux/kqueue.cpp
#ifndef __linux__
#include <cstdio>
int main() { puts("pty_test: Linux only, skipped"); return 0; }
#else
#include "kern/pty.cpp"

#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <string>

// hostio's io hooks (host/perf.cpp is not linked).
namespace perf { bool on = false; uint64_t now_ns() { return 0; } void io_end_slow(int, uint64_t) {} }

using namespace kern;
using namespace kern::pty;

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

struct Bit { uint32_t guest; tcflag_t host; };
static const Bit kIflag[] = {{kISTRIP, ISTRIP}, {kINLCR, INLCR}, {kIGNCR, IGNCR}, {kICRNL, ICRNL}};
static const Bit kOflag[] = {{kOPOST, OPOST}, {kONLCR, ONLCR}, {kOCRNL, OCRNL}};
static const Bit kLflag[] = {{0x1 /* ECHOKE */, ECHOKE}, {kECHOE, ECHOE}, {kECHOK, ECHOK}, {kECHO, ECHO}, {kECHONL, ECHONL},
                             {kECHOCTL, ECHOCTL}, {kISIG, ISIG}, {kICANON, ICANON}, {kIEXTEN, IEXTEN},
                             {kNOFLSH, NOFLSH}};
static const int kCc[][2] = {{kVEOF, VEOF}, {kVEOL, VEOL}, {kVEOL2, VEOL2}, {kVERASE, VERASE},
                             {kVWERASE, VWERASE}, {kVKILL, VKILL}, {kVREPRINT, VREPRINT}, {kVINTR, VINTR},
                             {kVQUIT, VQUIT}, {kVSUSP, VSUSP}, {kVLNEXT, VLNEXT}};
static const int kSig[][2] = {{gabi::SIGINT_, SIGINT}, {gabi::SIGQUIT_, SIGQUIT}, {gabi::SIGTSTP_, SIGTSTP},
                              {gabi::SIGWINCH_, SIGWINCH}};

template <size_t N> static tcflag_t to_host(const Bit (&t)[N], uint32_t g) {
    tcflag_t h = 0;
    for (const Bit& b : t) if (g & b.guest) h |= b.host;
    return h;
}
template <size_t N> static uint32_t to_guest(const Bit (&t)[N], tcflag_t h) {
    uint32_t g = 0;
    for (const Bit& b : t) if (h & b.host) g |= b.guest;
    return g;
}
static int guest_sig(int host) {
    for (auto& s : kSig) if (s[1] == host) return s[0];
    return 0;
}

static std::string show(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        char b[8];
        if (c >= 0x20 && c < 0x7f) o += (char)c; else { snprintf(b, sizeof b, "\\x%02x", c); o += b; }
    }
    return o;
}
// Everything readable until 100 ms of quiet.
static std::string read_all(int fd) {
    std::string out;
    pollfd p{fd, POLLIN, 0};
    char b[512];
    while (poll(&p, 1, 100) > 0 && (p.revents & POLLIN)) {
        ssize_t n = ::read(fd, b, sizeof b);
        if (n <= 0) break;
        out.append(b, (size_t)n);
    }
    return out;
}

// A real pty whose foreground group is a child that reports the signals the line discipline raises.
struct Real {
    int m = -1, s = -1, sigs[2] = {-1, -1};
    pid_t child = -1;
    static inline int report = -1;
    static void handler(int sig) { uint8_t c = (uint8_t)sig; (void)!::write(report, &c, 1); }

    explicit Real(const PtyTermios& g) {
        m = posix_openpt(O_RDWR | O_NOCTTY);
        if (m < 0 || grantpt(m) || unlockpt(m)) { perror("openpt"); exit(1); }
        const std::string name = ptsname(m);
        s = ::open(name.c_str(), O_RDWR | O_NOCTTY);
        termios t{};
        tcgetattr(s, &t);
        t.c_iflag = to_host(kIflag, g.iflag);
        t.c_oflag = to_host(kOflag, g.oflag);
        t.c_lflag = to_host(kLflag, g.lflag);
        t.c_cflag = CREAD | CS8;
        for (auto& c : kCc) t.c_cc[c[1]] = g.cc[c[0]] == kDisabled ? 0 /* Linux _POSIX_VDISABLE */ : g.cc[c[0]];
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(s, TCSANOW, &t);
        (void)!pipe(sigs);
        fflush(stdout);
        child = fork();
        if (child == 0) {
            report = sigs[1];
            setsid();
            int c = ::open(name.c_str(), O_RDWR);   // becomes the controlling terminal
            ioctl(c, TIOCSCTTY, 0);
            struct sigaction sa{};
            sa.sa_handler = handler;
            for (auto& x : kSig) sigaction(x[1], &sa, nullptr);
            uint8_t ready = 0;
            (void)!::write(report, &ready, 1);
            for (;;) pause();
        }
        uint8_t ready;
        (void)!::read(sigs[0], &ready, 1);
    }
    ~Real() {
        kill(child, SIGKILL);
        waitpid(child, nullptr, 0);
        ::close(m); ::close(s); ::close(sigs[0]); ::close(sigs[1]);
    }
    std::vector<int> signals() {
        std::vector<int> v;
        for (unsigned char c : read_all(sigs[0])) v.push_back(guest_sig(c));
        return v;
    }
};

static PtyTermios defaults() {
    PtyTermios t;
    default_termios(t);
    return t;
}

// `chunks` are typed one after another; the master reads the echo in between (a signal character drops
// echo nobody has read yet).
template <class F> static void in_case(const char* name, std::initializer_list<std::string> chunks, F&& tweak) {
    Pty p;
    default_termios(p.t);
    tweak(p.t);
    std::string in, echo;
    std::vector<int> sigs;
    Real r(p.t);
    std::string recho;
    for (const std::string& c : chunks) {
        input(p, (const uint8_t*)c.data(), c.size(), in, echo, sigs);
        (void)!::write(r.m, c.data(), c.size());
        recho += read_all(r.m);
    }
    const std::string rin = read_all(r.s);
    const std::vector<int> rsigs = r.signals();
    CHECK(echo == recho, "%s echo: emulated '%s' real '%s'", name, show(echo).c_str(), show(recho).c_str());
    CHECK(in == rin, "%s input: emulated '%s' real '%s'", name, show(in).c_str(), show(rin).c_str());
    CHECK(sigs == rsigs, "%s signals: emulated %zu (first %d) real %zu (first %d)", name, sigs.size(),
          sigs.empty() ? 0 : sigs[0], rsigs.size(), rsigs.empty() ? 0 : rsigs[0]);
}

static void out_case(const char* name, const std::string& bytes, uint32_t oflag) {
    PtyTermios t = defaults();
    t.oflag = oflag;
    std::string out;
    for (unsigned char c : bytes) out_char(t, out, c);
    Real r(t);
    (void)!::write(r.s, bytes.data(), bytes.size());
    const std::string real = read_all(r.m);
    CHECK(out == real, "%s output: emulated '%s' real '%s'", name, show(out).c_str(), show(real).c_str());
}

int main() {
    // Tables: guest -> Linux -> guest.
    for (const Bit& b : kIflag) CHECK(to_guest(kIflag, to_host(kIflag, b.guest)) == b.guest, "iflag %x", b.guest);
    for (const Bit& b : kOflag) CHECK(to_guest(kOflag, to_host(kOflag, b.guest)) == b.guest, "oflag %x", b.guest);
    for (const Bit& b : kLflag) CHECK(to_guest(kLflag, to_host(kLflag, b.guest)) == b.guest, "lflag %x", b.guest);
    for (auto& s : kSig) CHECK(guest_sig(s[1]) == s[0], "signal %d", s[0]);

    auto same = [](PtyTermios&) {};
    auto raw = [](PtyTermios& t) { t.lflag &= ~(kICANON | kECHO | kISIG | kIEXTEN); t.iflag = 0; };
    in_case("line", {"hello\r"}, same);
    in_case("erase", {"abc\x7f\r"}, same);
    in_case("erase at start", {"\x7f" "a\r"}, same);
    // Linux erases a killed line only with ECHOK too; Darwin needs just ECHOKE (its default lacks ECHOK).
    in_case("kill", {"abc\x15xy\r"}, [](PtyTermios& t) { t.lflag |= kECHOK; });
    in_case("werase", {"one two\x17\r"}, same);
    in_case("eof", {"abc\x04"}, same);
    in_case("intr", {"\x03"}, same);
    in_case("quit", {"\x1c"}, same);
    in_case("susp", {"\x1a"}, same);
    in_case("intr drops the line", {"abc", "\x03" "d\r"}, same);
    in_case("literal next", {"\x16\x03\r"}, same);
    in_case("no icrnl", {"a\r\n"}, [](PtyTermios& t) { t.iflag &= ~kICRNL; });
    in_case("igncr", {"a\r\n"}, [](PtyTermios& t) { t.iflag |= kIGNCR; });
    in_case("inlcr", {"a\n"}, [](PtyTermios& t) { t.iflag |= kINLCR; t.iflag &= ~kICRNL; t.lflag &= ~kICANON; });
    in_case("istrip", {"\xc1\r"}, [](PtyTermios& t) { t.iflag |= kISTRIP; });
    in_case("echonl", {"ab\r"}, [](PtyTermios& t) { t.lflag &= ~kECHO; t.lflag |= kECHONL; });
    in_case("raw", {"a\x03\x7f\r"}, raw);
    in_case("disabled intr", {"\x03\r"}, [](PtyTermios& t) { t.cc[kVINTR] = kDisabled; });
    out_case("onlcr", "a\nb\r", kOPOST | kONLCR);
    out_case("ocrnl", "a\rb", kOPOST | kOCRNL);
    out_case("no opost", "a\nb\r", kONLCR);

    // Window size: the guest's four uint16 are the host struct; a change raises SIGWINCH on both.
    {
        Real r(defaults());
        const uint16_t ws[4] = {50, 132, 640, 480};
        static_assert(sizeof(winsize) == sizeof ws);
        CHECK(ioctl(r.m, TIOCSWINSZ, ws) == 0, "TIOCSWINSZ");
        winsize got{};
        ioctl(r.s, TIOCGWINSZ, &got);
        CHECK(got.ws_row == 50 && got.ws_col == 132 && got.ws_xpixel == 640 && got.ws_ypixel == 480, "winsize");
        CHECK(r.signals() == std::vector<int>{gabi::SIGWINCH_}, "SIGWINCH");
    }
    // Wait status: the shape the kernel builds for the guest (kern/proc.cpp) is Linux's for exit, kill, stop.
    {
        auto status = [](int how) {
            pid_t c = fork();
            if (c == 0) { if (how == SIGKILL || how == SIGSTOP) raise(how); _exit(3); }
            int st = 0;
            waitpid(c, &st, WUNTRACED);
            if (WIFSTOPPED(st)) { kill(c, SIGKILL); waitpid(c, nullptr, 0); }
            return st;
        };
        CHECK(status(0) == 3 << 8, "exit status");
        CHECK(status(SIGKILL) == gabi::SIGKILL_, "killed status");
        const int st = status(SIGSTOP);   // the number inside is the host's: 19, the guest's SIGSTOP is 17
        CHECK((st & 0xff) == 0x7f && (st >> 8) == SIGSTOP && SIGSTOP != gabi::SIGSTOP_, "stopped status 0x%x", st);
    }
    // st_rdev goes to the guest in Darwin's encoding.
    CHECK(tty_dev(16, 3) == ((16u << 24) | 3), "rdev");
    // Last slave closed with input unread: the master reads EOF (as on Darwin), not ECONNRESET.
    {
        int sv[2];
        (void)!::socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
        auto p = std::make_shared<Pty>();
        p->m = sv[0];
        p->s = sv[1];
        p->slaves = 1;
        (void)!::write(sv[0], "unread", 6);
        (void)!::write(sv[1], "out", 3);
        { PtyEnd end(p, false); }
        char b[16];
        CHECK(::read(sv[0], b, sizeof b) == 3, "queued output");
        const ssize_t n = ::read(sv[0], b, sizeof b);
        CHECK(n == 0, "EOF after slave close: %zd errno %d", n, errno);
        ::close(sv[0]);
    }
    printf("pty_test: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
#endif

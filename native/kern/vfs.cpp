#include "profile/profile.h"
#include "kern/vfs.h"
#include "kern/gattr.h"
#ifndef __APPLE__
#include "kern/file_abi.h"
#include "kern/vfs_nfd.h"
#include "plat/xattr.h"
#endif

#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
#ifndef __APPLE__
#include <fcntl.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace kern {

// The iPhone app sandbox refuses to create files named like iOS's own container metadata (EPERM), anywhere in the
// app's container. iOS 8 containermanagerd writes exactly that name into every container it makes, so on the
// iPhone host the file lives under another host name; the guest always sees the real one.
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(IOS_USER_MCM_ALIAS)
static const std::string kMcmGuest = ".com.apple.mobile_container_manager.metadata.plist";
static const std::string kMcmHost = ".purplish-mcm-metadata.plist";
static std::string swap_leaf(const std::string& s, const std::string& from, const std::string& to) {
    if (s.size() > from.size() && s.compare(s.size() - from.size(), from.size(), from) == 0 && s[s.size() - from.size() - 1] == '/')
        return s.substr(0, s.size() - from.size()) + to;
    return s;
}
std::string vfs_host_name(const std::string& s) { return swap_leaf(s, kMcmGuest, kMcmHost); }
std::string vfs_guest_name(const std::string& s) { return s == kMcmHost ? kMcmGuest : swap_leaf(s, kMcmHost, kMcmGuest); }
#else
std::string vfs_host_name(const std::string& s) { return s; }
std::string vfs_guest_name(const std::string& s) { return s; }
#endif

unsigned long long root_disk_bytes() { return profile::current().root_disk_bytes; }


static std::vector<std::string> split(const std::string& in) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= in.size()) {
        size_t j = in.find('/', i);
        if (j == std::string::npos) j = in.size();
        std::string p = in.substr(i, j - i);
        if (!p.empty() && p != ".") parts.push_back(p);
        i = j + 1;
    }
    return parts;
}

std::string Vfs::normalize(const std::string& g, const std::string& cwd) const {
    std::string in = (!g.empty() && g[0] == '/') ? g : (cwd + "/" + g);
    std::vector<std::string> parts;
    for (auto& p : split(in)) {
        if (p == "..") { if (!parts.empty()) parts.pop_back(); }
        else parts.push_back(p);
    }
    std::string out;
    for (auto& p : parts) out += "/" + p;
    return out.empty() ? "/" : out;
}

static std::string g_bt_uart;   // host path the guest's /dev/cu.bluetooth resolves to (start_bt_uart), or ""
static int g_bt_uart_fd = -1;   // guest end of the UART socketpair; each guest open gets a dup of it
static std::atomic<unsigned> g_bt_uart_gen{0};   // bumped on each guest open

static const char* kBtUartPath = "/dev/.ios-user-bt-uart";   // never exists on the host: sys_open maps it to a dup

bool Vfs::start_bt_uart() {
    if (!g_bt_uart.empty()) return true;
    // A socketpair, not a pty: the iOS app sandbox refuses openpty (BlueTool then found no /dev/cu.bluetooth,
    // failed its reset and launchd respawned it in a loop). The guest's serial ioctls are answered in sys_ioctl.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return false;
    int m = sv[0], s = sv[1];
    // Our guest end stays open, so the thread never reads EOF when BlueTool exits. The thread reads what
    // the guest writes (so its writes never block on a full buffer) and answers like a CSR controller:
    //  - H4 (BlueTool's scripts): HCI commands (01 op op len ...) get Command Complete, CSR BCCMD (vendor
    //    opcode 0xfc00) its GETRESP, stray autobaud bytes one HCI Hardware Error event per burst.
    //  - H5 three-wire UART (BTServer after power-on, SLIP frames c0 ... c0): link SYNC/CONFIG answered,
    //    reliable packets acked, HCI commands answered with HCI events on the reliable channel.
    std::thread([m] {
        std::vector<uint8_t> in;
        uint8_t buf[1024];
        static const bool tr = getenv("IOSUSER_BT_TRACE");
        uint8_t txseq = 0, rxack = 0;   // H5: our next sequence number; next sequence we expect from the host
        bool crc = false;               // H5: the host sends a CRC, so we do too
        unsigned gen = 0;
        auto hexlog = [](const char* tag, const uint8_t* p, size_t n) {
            fprintf(stderr, "[bt] %s", tag); for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", p[i]); fprintf(stderr, "\n");
        };
        auto put = [m](const std::vector<uint8_t>& v) { return write(m, v.data(), v.size()) == (ssize_t)v.size(); };
        // HCI event(s) answering one command (event code, len, params), without the H4 0x04 prefix.
        auto answer = [](uint16_t op, const uint8_t* par, size_t plen) {
            std::vector<std::vector<uint8_t>> evs;
            auto cc = [&](std::vector<uint8_t> ret) {   // Command Complete: 1 command allowed, opcode, return params
                std::vector<uint8_t> e = {0x0e, 0, 0x01, (uint8_t)op, (uint8_t)(op >> 8)};
                e.insert(e.end(), ret.begin(), ret.end());
                e[1] = (uint8_t)(e.size() - 2);
                evs.push_back(e);
            };
            auto cs = [&](uint8_t st) { evs.push_back({0x0f, 4, st, 0x01, (uint8_t)op, (uint8_t)(op >> 8)}); };
            static const uint8_t bdaddr[6] = {0x01, 0x23, 0x45, 0x63, 0x1b, 0x00};   // 00:1b:63:45:23:01
            switch (op) {
            case 0xfc00: {   // CSR BCCMD: descriptor, type, len, seq, varid, status, data -> GETRESP
                std::vector<uint8_t> p(par, par + plen);
                if (p.size() >= 11) { p[1] = 1; p[2] = 0; p[9] = 0; p[10] = 0; }
                std::vector<uint8_t> e = {0xff, (uint8_t)p.size()};
                e.insert(e.end(), p.begin(), p.end());
                evs.push_back(e);
                break;
            }
            case 0x1001: cc({0, 0x03, 0x00, 0x00, 0x03, 0x0a, 0x00, 0x3d, 0x14}); break;   // version: 2.0, CSR
            case 0x1002: { std::vector<uint8_t> r(65, 0xff); r[0] = 0; cc(r); break; }       // supported commands
            case 0x1003: cc({0, 0xff, 0xff, 0x8f, 0xfe, 0x9b, 0xf9, 0x00, 0x80}); break;    // LMP features
            case 0x1004: cc({0, plen ? par[0] : (uint8_t)0, 0, 0, 0, 0, 0, 0, 0, 0, 0}); break;
            case 0x1005: cc({0, 0x53, 0x01, 0x40, 0x08, 0x00, 0x08, 0x00}); break;          // buffer size
            case 0x1009: cc({0, bdaddr[0], bdaddr[1], bdaddr[2], bdaddr[3], bdaddr[4], bdaddr[5]}); break;
            case 0x0c14: { std::vector<uint8_t> r(249, 0); memcpy(&r[1], "iPhone", 6); cc(r); break; }
            case 0x0c23: cc({0, 0x0c, 0x02, 0x5a}); break;                // class of device: phone, smartphone
            case 0x0c17: case 0x0c15: cc({0, 0x00, 0x20}); break;         // page / connection accept timeout
            case 0x0c19: case 0x0c44: case 0x0c38: case 0x0c58: case 0x0c11: cc({0, 0x01}); break;
            case 0x0c1b: case 0x0c1d: cc({0, 0x00, 0x08, 0x12, 0x00}); break;   // scan activity
            case 0x0c25: cc({0, 0x60, 0x00}); break;                      // voice setting
            case 0x0c39: cc({0, 0x01, 0x33, 0x8b, 0x9e}); break;          // current IAC LAP: GIAC
            case 0x0c0d: cc({0, 0x10, 0x00, 0x00, 0x00}); break;          // read stored link key: room for 16, none
            case 0x0c12: cc({0, 0x00, 0x00}); break;                      // delete stored link key: 0 deleted
            case 0x0401: cs(0); evs.push_back({0x01, 1, 0}); break;       // inquiry: nothing found
            case 0x0405: cs(0); evs.push_back({0x03, 11, 0x04, 0, 0, plen >= 6 ? par[0] : (uint8_t)0, plen >= 6 ? par[1] : (uint8_t)0,
                         plen >= 6 ? par[2] : (uint8_t)0, plen >= 6 ? par[3] : (uint8_t)0, plen >= 6 ? par[4] : (uint8_t)0,
                         plen >= 6 ? par[5] : (uint8_t)0, 0x01, 0x00}); break;   // create connection: page timeout
            case 0x0419: { cs(0); std::vector<uint8_t> e(2 + 255, 0); e[0] = 0x07; e[1] = 255; e[2] = 0x04;
                           if (plen >= 6) memcpy(&e[3], par, 6); evs.push_back(e); break; }   // remote name: page timeout
            case 0x0406: case 0x0409: case 0x040f: case 0x0411: case 0x0413: case 0x041b: case 0x041c:
            case 0x041d: case 0x0428: case 0x0429: cs(0); break;
            default: cc({0}); break;
            }
            return evs;
        };
        auto bitrev16 = [](uint16_t v) { uint16_t r = 0; for (int i = 0; i < 16; i++) r |= ((v >> i) & 1) << (15 - i); return r; };
        auto crc16 = [&](const std::vector<uint8_t>& d) {   // CRC-CCITT, LSB first, sent bit-reversed (H5/BCSP)
            uint16_t c = 0xffff;
            for (uint8_t b : d) { c ^= b; for (int i = 0; i < 8; i++) c = (c & 1) ? (c >> 1) ^ 0x8408 : c >> 1; }
            return bitrev16(c);
        };
        auto h5send = [&](uint8_t type, bool rel, const std::vector<uint8_t>& pl) {
            std::vector<uint8_t> pk(4);
            pk[0] = (uint8_t)((rel ? txseq : 0) | (rxack << 3) | (crc ? 0x40 : 0) | (rel ? 0x80 : 0));
            pk[1] = (uint8_t)(type | (pl.size() & 0xf) << 4);
            pk[2] = (uint8_t)(pl.size() >> 4);
            pk[3] = (uint8_t)~(pk[0] + pk[1] + pk[2]);
            pk.insert(pk.end(), pl.begin(), pl.end());
            if (crc) { uint16_t c = crc16(pk); pk.push_back((uint8_t)(c >> 8)); pk.push_back((uint8_t)c); }
            if (rel) txseq = (txseq + 1) & 7;
            std::vector<uint8_t> out = {0xc0};
            for (uint8_t b : pk) {
                if (b == 0xc0) out.push_back(0xdb), out.push_back(0xdc);
                else if (b == 0xdb) out.push_back(0xdb), out.push_back(0xdd);
                else out.push_back(b);
            }
            out.push_back(0xc0);
            if (tr) hexlog(">", out.data(), out.size());
            return put(out);
        };
        // One SLIP-decoded H5 packet from the host.
        auto h5recv = [&](std::vector<uint8_t> pk) {
            if (pk.size() < 4 || (uint8_t)(pk[0] + pk[1] + pk[2] + pk[3]) != 0xff) return true;   // bad header
            bool rel = pk[0] & 0x80, hascrc = pk[0] & 0x40;
            uint8_t seq = pk[0] & 7, type = pk[1] & 0xf;
            size_t len = (pk[1] >> 4) | (size_t)pk[2] << 4;
            if (pk.size() < 4 + len) return true;
            crc = hascrc;
            std::vector<uint8_t> pl(pk.begin() + 4, pk.begin() + 4 + len);
            if (type == 15) {   // link control
                if (pl.size() >= 2 && pl[0] == 0x01 && pl[1] == 0x7e) {   // SYNC: (re)start the link
                    txseq = 0; rxack = 0;
                    return h5send(15, false, {0x02, 0x7d});
                }
                if (pl.size() >= 2 && pl[0] == 0x03 && pl[1] == 0xfc) {   // CONFIG: echo the host's config
                    std::vector<uint8_t> r = {0x04, 0x7b};
                    if (pl.size() > 2) r.push_back(pl[2]);
                    return h5send(15, false, r);
                }
                return true;
            }
            if (!rel) return true;   // pure ack / unreliable data
            if (seq != rxack) return h5send(0, false, {});   // duplicate or out of order: re-ack, drop
            rxack = (rxack + 1) & 7;
            if (type == 1 && pl.size() >= 3) {
                uint16_t op = (uint16_t)(pl[0] | pl[1] << 8);
                auto evs = answer(op, pl.data() + 3, std::min<size_t>(pl[2], pl.size() - 3));
                for (auto& e : evs) if (!h5send(4, true, e)) return false;
                return true;
            }
            if (tr) fprintf(stderr, "[bt] h5 type %u len %zu dropped\n", type, len);
            return h5send(0, false, {});
        };
        for (;;) {
            ssize_t n = read(m, buf, sizeof buf);
            if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
            if (tr) hexlog("<", buf, (size_t)n);
            unsigned g = g_bt_uart_gen.load();
            if (g != gen) { gen = g; in.clear(); }   // a new open: drop a half-read command of the last one
            in.insert(in.end(), buf, buf + n);
            for (;;) {
                if (!in.empty() && in[0] == 0xc0) {   // H5 SLIP frame
                    auto e = std::find(in.begin() + 1, in.end(), (uint8_t)0xc0);
                    if (e == in.end()) break;
                    std::vector<uint8_t> pk;
                    for (auto it = in.begin() + 1; it != e; ++it) {
                        if (*it == 0xdb && it + 1 != e) {
                            ++it;
                            pk.push_back(*it == 0xdc ? 0xc0 : *it == 0xdd ? 0xdb : *it == 0xde ? 0x11 : *it == 0xdf ? 0x13 : *it);
                        } else pk.push_back(*it);
                    }
                    in.erase(in.begin(), e);   // keep the closing c0: it may open the next frame
                    if (!pk.empty() && !h5recv(pk)) return;
                    continue;
                }
                // BlueTool's autobaud (1A543a 0x3fb4) writes probe bytes (aa 55 a5 5a ...) one at a time and
                // takes any reply as the chip being at its baud rate; then it drains and sends HCI_Reset.
                // A real CSR chip answers stray bytes with an HCI Hardware Error event: send one per burst.
                bool stray = false;
                while (!in.empty() && in[0] != 0x01 && in[0] != 0xc0) in.erase(in.begin()), stray = true;
                if (stray) {
                    static const uint8_t hwerr[] = {0x04, 0x10, 0x01, 0x00};
                    if (write(m, hwerr, sizeof hwerr) < 0) return;
                    continue;
                }
                if (in.empty() || in[0] != 0x01) break;
                if (in.size() < 4 || in.size() < 4u + in[3]) break;
                uint16_t op = (uint16_t)(in[1] | in[2] << 8);
                auto evs = answer(op, in.data() + 4, in[3]);
                in.erase(in.begin(), in.begin() + 4 + in[3]);
                for (auto& e : evs) {
                    e.insert(e.begin(), 0x04);
                    if (!put(e)) return;
                }
            }
        }
    }).detach();
    g_bt_uart_fd = s;
    g_bt_uart = kBtUartPath;
    return true;
}
bool Vfs::is_bt_uart(const std::string& n) { return !g_bt_uart.empty() && n == "/dev/cu.bluetooth"; }
int Vfs::open_bt_uart(const std::string& host_path) {
    if (g_bt_uart_fd < 0 || host_path != kBtUartPath) return -2;
    // A new open starts clean: replies the last opener never read (BTServer found 22 stale bytes) go.
    uint8_t junk[256];
    while (recv(g_bt_uart_fd, junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    g_bt_uart_gen++;
    return dup(g_bt_uart_fd);
}

// Host device nodes the guest may open; every other /dev path resolves into the rootfs
// (where it does not exist), so e.g. /dev/dtracehelper never reaches the host.
static bool host_dev(const std::string& n) {
    return n == "/dev/null" || n == "/dev/zero" || n == "/dev/urandom" || n == "/dev/random" || n == "/dev/tty" ||
           n == "/dev/console" || Vfs::is_bt_uart(n) || (!g_bt_uart.empty() && n == "/dev/btreset");
}
// /dev/console goes to the host's stderr (the host console device is not ours to open).
static std::string host_dev_path(const std::string& n) {
    if (Vfs::is_bt_uart(n)) return g_bt_uart;
    if (n == "/dev/btreset") return "/dev/null";   // the chip's reset line: BlueTool opens it to hold reset, closes to release
    return n == "/dev/console" ? "/dev/stderr" : n;
}

// True if host path h (in the rootfs) is a symlink; target = its target ("" if readlink failed). Cached when an
// overlay takes all writes (the rootfs is then read-only): canonical() asks this for every path component.
bool Vfs::root_link(const std::string& h, std::string& target) const {
    if (!overlay.empty()) {
        std::shared_lock<std::shared_mutex> g(rlink_mu);
        auto it = rlink.find(h);
        if (it != rlink.end()) {
            if (it->second.size() == 1 && it->second[0] == '\x01') return false;
            target = it->second;
            return true;
        }
    }
    struct stat st;
    bool link = lstat(h.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
    target.clear();
    if (link) {
        char buf[1024];
        ssize_t n = readlink(h.c_str(), buf, sizeof buf - 1);
        if (n > 0) target.assign(buf, (size_t)n);
    }
    if (!overlay.empty()) {
        std::unique_lock<std::shared_mutex> g(rlink_mu);
        if (rlink.size() < 100000) rlink.emplace(h, link ? target : std::string(1, '\x01'));
    }
    return link;
}
static thread_local std::string tl_root;
void Vfs::set_thread_root(const std::string& root) { if (!(tl_root.empty() && root.empty())) tl_root = root; }

std::string Vfs::canonical(const std::string& g, const std::string& cwd, bool follow_last) const {
    const bool rooted = !tl_root.empty();
    auto under_root = [&](const std::string& p) { return p.compare(0, tl_root.size(), tl_root) == 0 && (p.size() == tl_root.size() || p[tl_root.size()] == '/'); };
    std::string in = (!g.empty() && g[0] == '/') ? (rooted && !under_root(g) ? tl_root + g : g) : (cwd + "/" + g);
    if (g.size() > 1 && g.back() == '/') follow_last = true;   // "link/" names the target (POSIX), e.g. lstat("/tmp/")
    if (!overlay.empty()) wh_ensure();
    std::vector<std::string> todo = split(in);
    std::vector<std::string> done;
    const size_t rootdepth = rooted ? split(tl_root).size() : 0;   // ".." stops at the chroot
    int links = 0;
    for (size_t i = 0; i < todo.size(); i++) {
        const std::string& p = todo[i];
        if (p == "..") { if (done.size() > rootdepth) done.pop_back(); continue; }
#ifdef __APPLE__
        done.push_back(p);
#else
        done.push_back(hfs_name(p));   // the host compares bytes: one form for every name, HFS+'s
#endif
        bool last = i + 1 == todo.size();
        if (last && !follow_last) break;
        std::string cur;
        for (auto& d : done) cur += "/" + d;
        if (host_dev(cur)) continue;
        // An overlay symlink wins (the guest replaced a rootfs link, e.g. the time zone link);
        // an overlay file stops the walk; a rootfs symlink (/var, /etc, /tmp) wins over an
        // overlay directory of the same name.
        std::string host;
        struct stat st;
        if (!overlay.empty() && lstat((overlay + cur).c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode)) host = overlay + cur;
            else if (!S_ISDIR(st.st_mode)) continue;
        }
        std::string target;
        if (host.empty()) {
            if (wh_any.load(std::memory_order_relaxed) && is_whiteout(cur)) continue;   // deleted rootfs link
            if (!root_link(root + cur, target)) continue;
            if (++links > 32) break;
            if (target.empty()) continue;
        } else {
            if (++links > 32) break;
            char buf[1024];
            ssize_t n = readlink(host.c_str(), buf, sizeof buf - 1);
            if (n <= 0) continue;
            target.assign(buf, (size_t)n);
        }
        done.pop_back();
        std::vector<std::string> rest(todo.begin() + i + 1, todo.end());
        std::vector<std::string> t = split(target);
        if (!target.empty() && target[0] == '/') { done.clear(); if (rooted) for (auto& d : split(tl_root)) done.push_back(d); }
        t.insert(t.end(), rest.begin(), rest.end());
        // Restart the walk over the link target plus the remaining components.
        std::vector<std::string> nt;
        for (auto& d : done) nt.push_back(d);
        done.clear();
        nt.insert(nt.end(), t.begin(), t.end());
        todo = nt;
        i = (size_t)-1;
    }
    std::string out;
    for (auto& d : done) out += "/" + d;
    return out.empty() ? "/" : out;
}

int Vfs::disk_dev(const std::string& n) {
    if (n.rfind("/dev/", 0) != 0) return 0;
    if (n == "/dev/disk0s1") return 1;
    if (n == "/dev/disk0s2") return 2;
    if (n == "/dev/rdisk0s1") return 0x11;
    if (n == "/dev/rdisk0s2") return 0x12;
    return 0;
}

unsigned Vfs::guest_dev(const std::string& n) const {
    bool data = n == "/private/var" || n.rfind("/private/var/", 0) == 0 || n == "/var" || n.rfind("/var/", 0) == 0;
    // XNU: st_dev of a file is its mount's device, i.e. the fake disk nodes' rdev (makedev(14, 1) root, (14, 2) data).
    // iPhone OS 1.x libc getfsent builds the root fstab entry with devname(stat("/").st_dev, S_IFBLK), so it needs
    // that match (else fs_spec is NULL: fsck -p and mount -a fail and launchd drops to single user). Only for iOS 1
    // for now; the other profiles keep the host st_dev until they are A/B-checked with it.
#ifdef __APPLE__
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') return makedev(14, data ? 2 : 1);
#else   // the guest reads Darwin's encoding, major << 24 | minor, not this host's makedev
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') return (unsigned)fileabi::make_rdev(14, data ? 2 : 1);
#endif
    struct stat st;
    if (data) {
        if (!data_dev) data_dev = stat(overlay.empty() ? "/" : overlay.c_str(), &st) == 0 ? (unsigned)st.st_dev : 2;
        return data_dev;
    }
    if (!root_dev) root_dev = stat(root.c_str(), &st) == 0 ? (unsigned)st.st_dev : 1;
    return root_dev;
}

// --- guest owner and mode (kern/gattr.h) -----------------------------------------------------------------
namespace {
bool below(const std::string& h, const std::string& dir) {
    return !dir.empty() && h.size() > dir.size() && h[dir.size()] == '/' && h.compare(0, dir.size(), dir) == 0;
}
}  // namespace

#ifndef __APPLE__
bool Vfs::rootfs_widened() const {
    int w = widened.load(std::memory_order_relaxed);
    if (w < 0) {
        char v[4];
        w = plat::xattr_get({root.c_str()}, kWidenedXattr, v, sizeof v) > 0;
        widened.store(w, std::memory_order_relaxed);
    }
    return w != 0;
}
#endif

bool Vfs::keeps_attr(const std::string& h) const {
    if (below(h, overlay)) return true;
#ifdef __APPLE__
    return false;
#else
    return (below(h, root) || h == root) && rootfs_widened();
#endif
}

bool Vfs::any_attr() const {
#ifdef __APPLE__
    return !overlay.empty();
#else
    return !overlay.empty() || rootfs_widened();
#endif
}

mode_t Vfs::guest_mode(const std::string& h, mode_t host) const {
    GAttr a;
    return keeps_attr(h) && attr_read(h, -1, a) ? (mode_t)((host & ~07777) | (a.mode & 07777)) : host;
}

// --- set-user-ID marks -------------------------------------------------------------------------------
static const char* kSuidIndex = "/.ios-user-suid";

void Vfs::note_mode(const std::string& h, int fd, uint32_t mode) const {
    struct stat st;
    if (overlay.empty() || (fd >= 0 ? fstat(fd, &st) : stat(h.c_str(), &st)) != 0 || !S_ISREG(st.st_mode)) return;
    const bool want = mode & S_ISUID;
    if (want && (st.st_mode & S_ISUID)) return;   // the host kept it
    std::lock_guard<std::mutex> g(suid_mu);
    if (!suid_loaded) {
        std::ifstream f(overlay + kSuidIndex);
        uint64_t ino;
        while (f >> ino) suid.insert(ino);
        suid_loaded = true;
    }
    const uint64_t ino = (uint64_t)st.st_ino;
    if (want ? !suid.insert(ino).second : suid.erase(ino) == 0) return;
    std::ofstream f(overlay + kSuidIndex, std::ios::trunc);
    for (uint64_t i : suid) f << i << "\n";
}

bool Vfs::is_setuid(const std::string& h) const {
    struct stat st;
    if (stat(h.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_mode & S_ISUID) return true;
    if (overlay.empty() || h.rfind(overlay, 0) != 0) return false;
    std::lock_guard<std::mutex> g(suid_mu);
    // The host may add marks while iOS runs (JailbreakMe's live bootstrap install): read the index again when it changed.
    struct stat ix;
#ifdef __APPLE__
    int64_t m = stat((overlay + kSuidIndex).c_str(), &ix) == 0 ? (int64_t)ix.st_mtimespec.tv_sec * 1000000000 + ix.st_mtimespec.tv_nsec + ix.st_size : 0;
#else
    int64_t m = stat((overlay + kSuidIndex).c_str(), &ix) == 0 ? (int64_t)ix.st_mtim.tv_sec * 1000000000 + ix.st_mtim.tv_nsec + ix.st_size : 0;
#endif
    if (!suid_loaded || m != suid_mtime) {
        suid.clear();
        std::ifstream f(overlay + kSuidIndex);
        uint64_t ino;
        while (f >> ino) suid.insert(ino);
        suid_loaded = true;
        suid_mtime = m;
    }
    return suid.count((uint64_t)st.st_ino) != 0;
}

// --- whiteouts ---------------------------------------------------------------------------------------
static const char* kWhIndex = "/.ios-user-wh";
static const char* kVoid = "/.ios-user-void";   // never exists: host path of a deleted guest path

void Vfs::wh_load() const {
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh_loaded.load()) return;
    if (!overlay.empty()) {
        std::ifstream f(overlay + kWhIndex);
        std::string line;
        while (std::getline(f, line)) {
            if (line.size() < 4 || line[2] != ' ') continue;
            auto& set = line[1] == 'O' ? opq : wh;
#ifndef __APPLE__
            line = hfs_name(line);   // an index written on a Mac holds names as the guest typed them
#endif
            if (line[0] == '+') set.insert(line.substr(3)); else if (line[0] == '-') set.erase(line.substr(3));
        }
    }
    wh_any = !wh.empty() || !opq.empty();
#ifndef __APPLE__
    if (!overlay.empty()) {   // the overlay's other indexes are read when it is first used, too
        plat::xattr_sidecar_open((overlay + "/.ios-user-xattr").c_str());
        ln_load();
    }
#endif
    wh_loaded.store(true, std::memory_order_release);
}

void Vfs::reset_whiteouts() const {
    std::lock_guard<std::mutex> g(wh_mu);
    wh.clear();
    opq.clear();
    wh_any = false;
    wh_loaded.store(false, std::memory_order_release);
}

void Vfs::wh_log(char op, char kind, const std::string& p) const {
    if (overlay.empty()) return;
    if (FILE* f = fopen((overlay + kWhIndex).c_str(), "a")) {
        fprintf(f, "%c%c %s\n", op, kind, p.c_str());
        fclose(f);
    }
}

bool Vfs::is_whiteout(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(wh_mu);
    for (size_t i = 1; i <= n.size(); i++)
        if ((i == n.size() || n[i] == '/') && wh.count(n.substr(0, i))) return true;
    return false;
}

bool Vfs::is_opaque(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(wh_mu);
    return opq.count(n) != 0;
}

bool Vfs::lower_visible(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return true;
    std::lock_guard<std::mutex> g(wh_mu);
    for (size_t i = 1; i < n.size(); i++)
        if (n[i] == '/' && opq.count(n.substr(0, i))) return false;
    return true;
}

bool Vfs::lower_exists(const std::string& n, struct stat* st) const {
    if (is_whiteout(n) || !lower_visible(n)) return false;
    struct stat tmp;
    return lstat((root + n).c_str(), st ? st : &tmp) == 0;
}

void Vfs::add_whiteout(const std::string& n) const {
    if (overlay.empty() || n.size() < 2) return;
    wh_ensure();
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh.insert(n).second) { wh_log('+', 'W', n); wh_any = true; }
}
void Vfs::remove_whiteout(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh.erase(n)) { wh_log('-', 'W', n); wh_any = !wh.empty() || !opq.empty(); }
}
void Vfs::add_opaque(const std::string& n) const {
    if (overlay.empty() || n.size() < 2) return;
    wh_ensure();
    std::lock_guard<std::mutex> g(wh_mu);
    if (opq.insert(n).second) { wh_log('+', 'O', n); wh_any = true; }
}
void Vfs::remove_opaque(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(wh_mu);
    if (opq.erase(n)) { wh_log('-', 'O', n); wh_any = !wh.empty() || !opq.empty(); }
}

// xnu namei(): an empty pathname is ENOENT, never the cwd. "" as the host path gets that from every host call.
// apt 0.7 stat()s "" for a Release.gpg it never had: success there sent If-Modified-Since: now, a 304, and a
// signature check on a file that was never fetched ("Unknown error executing gpgv").
std::string Vfs::resolve(const std::string& g, const std::string& cwd, bool follow_last, std::string* canon) const {
    if (g.empty()) { if (canon) canon->clear(); return ""; }
    std::string n = canonical(g, cwd, follow_last);
    if (canon) *canon = n;
    n = vfs_host_name(n);
    if (host_dev(n)) return host_dev_path(n);
    if (disk_dev(n) && !overlay.empty()) return overlay + n;
    if (!overlay.empty()) {
        wh_ensure();
        bool any = wh_any.load(std::memory_order_relaxed);
        if (any && (n == kWhIndex || is_whiteout(n))) return overlay + kVoid + n;
        std::string o = overlay + n;
        struct stat st;
#ifdef __APPLE__
        if (lstat(o.c_str(), &st) == 0) return o;
#else
        if (lstat(o.c_str(), &st) == 0) return link_target(o);
#endif
        if (any && !lower_visible(n)) return overlay + kVoid + n;
    }
    return root + n;
}

std::string Vfs::resolve_write(const std::string& g, const std::string& cwd, bool follow_last) const {
    if (g.empty()) return "";   // ENOENT, as resolve()
    std::string n = vfs_host_name(canonical(g, cwd, follow_last));
    if (host_dev(n)) return host_dev_path(n);
    if (disk_dev(n) && !overlay.empty()) return overlay + n;
    // Other /dev paths exist nowhere: creating one fails (ENOENT) and never touches the rootfs's /dev
    // (in the apps the rootfs is a plain host dir, so root + n would create files in it).
    if (n.rfind("/dev/", 0) == 0) return overlay.empty() ? root + n : overlay + kVoid + n;
    if (overlay.empty()) return root + n;  // will fail: rootfs is read-only
    std::string o = overlay + n;
    size_t slash = n.rfind('/');
    if (slash == 0 || slash == std::string::npos) {   // directly under /
        if (n == kWhIndex) return overlay + kVoid + n;
    } else {
        std::string parent = n.substr(0, slash);
        struct stat st;
        if (lstat((overlay + parent).c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode)) return o;       // overlay file in the way: ENOTDIR from the host
        } else if (is_whiteout(parent)) {
            return o;                                  // deleted parent: ENOENT from the host
        } else {
            // Copy up the parent chain as directories where the rootfs has them.
            for (size_t i = 1; i <= parent.size(); i++) {
                if (i != parent.size() && parent[i] != '/') continue;
                std::string p = parent.substr(0, i);
                struct stat ls;
                if (lstat((overlay + p).c_str(), &st) == 0) {
                    if (!S_ISDIR(st.st_mode)) return o;
                    continue;
                }
                if (!lower_visible(p) || lstat((root + p).c_str(), &ls) != 0) return o;   // missing: ENOENT
                if (!S_ISDIR(ls.st_mode)) return root + n;                                // rootfs file: ENOTDIR
                mkdir((overlay + p).c_str(), (ls.st_mode & 07777) | 0700);
            }
        }
    }
    // Re-creating a deleted rootfs path: lift the whiteout; a new dir must not show the old contents.
    wh_ensure();
    if (wh_any.load(std::memory_order_relaxed)) {
        bool deleted;
        { std::lock_guard<std::mutex> lk(wh_mu); deleted = wh.count(n) != 0; }
        if (deleted) {
            struct stat ls;
            if (lstat((root + n).c_str(), &ls) == 0 && S_ISDIR(ls.st_mode)) add_opaque(n);
            remove_whiteout(n);
        }
    }
#ifdef __APPLE__
    return o;
#else
    return link_target(o);
#endif
}

std::string Vfs::to_guest(const std::string& h) const {
    std::string s = vfs_guest_name(h);
    if (!overlay.empty() && s.rfind(overlay, 0) == 0) return s.size() == overlay.size() ? "/" : s.substr(overlay.size());
    if (s.rfind(root, 0) == 0) return s.size() == root.size() ? "/" : s.substr(root.size());
    return s;
}

#ifndef __APPLE__
// --- hard links where the host has none --------------------------------------------------------------
// A group is the names of one file. Which name holds the file is read off the disk, not the index: the
// other names are empty files with the modification time kStandInTime (a "stand-in"). So a kill between a
// host rename and the index write leaves the file reachable, and names that no longer exist mean nothing.
// The mark is in the inode: it moves with it, atomically, through rename and exchange, on any file system.
static const char* kLinkIndex = "/.ios-user-links";
static constexpr time_t kStandInTime = 1000000000;   // even: FAT stores two-second steps
static const char* kLinkNew = "/.ios-user-links.new";   // a stand-in being made: it appears complete or not at all
// renameat2 flags, without the libc wrapper (bionic has it from API 30 only)
static int host_rename2(const std::string& a, const std::string& b, unsigned flags) {
    return (int)syscall(SYS_renameat2, AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), flags);
}

static bool is_alias(const std::string& h) {
    struct stat st;
    return lstat(h.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0 &&
           st.st_mtim.tv_sec == kStandInTime && st.st_mtim.tv_nsec == 0;
}
// Off unless IOSUSER_HARDLINKS=1: Android refuses link(), and a Linux run should exercise what Android needs.
static bool real_links() {
    static const bool on = [] { const char* e = getenv("IOSUSER_HARDLINKS"); return e && *e && *e != '0'; }();
    return on;
}

// The name in the group that holds the file ("" if none is left).
std::string Vfs::ln_content(const std::vector<std::string>& g) const {
    struct stat st;
    for (auto& n : g)
        if (lstat((overlay + n).c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && !is_alias(overlay + n)) return n;
    return "";
}

// The index: each name NUL-terminated, an empty name ends a group. Replaced by rename.
void Vfs::ln_parse(const std::string& index) const {
    ln.clear();
    LinkGroup g = std::make_shared<std::vector<std::string>>();
    for (size_t at = 0, end; (end = index.find('\0', at)) != std::string::npos; at = end + 1) {
        if (end != at) { g->push_back(index.substr(at, end - at)); ln[g->back()] = g; }
        else g = std::make_shared<std::vector<std::string>>();
    }
    ln_any.store(!ln.empty(), std::memory_order_release);
}

std::string Vfs::ln_dump() const {
    std::string out;
    std::unordered_set<const std::vector<std::string>*> done;
    for (auto& [name, g] : ln) {
        if (!done.insert(g.get()).second) continue;
        for (auto& n : *g) out += n + '\0';
        out += '\0';
    }
    return out;
}

void Vfs::ln_load() const {
    std::lock_guard<std::mutex> lk(ln_mu);
    std::ifstream f(overlay + kLinkIndex, std::ios::binary);
    std::stringstream all;
    all << f.rdbuf();
    ln_parse(all.str());
}

void Vfs::ln_save() const {
    ln_any.store(!ln.empty(), std::memory_order_release);
    const std::string path = overlay + kLinkIndex, tmp = path + ".tmp";
    bool ok;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << ln_dump();
        f.close();
        ok = !f.fail();
    }
    if (ok) rename(tmp.c_str(), path.c_str()); else unlink(tmp.c_str());
}

void Vfs::ln_add(const LinkGroup& g, const std::string& name) const {
    auto it = ln.find(name);
    if (it != ln.end()) {
        if (it->second == g) return;
        ln_drop(name);
    }
    g->push_back(name);
    ln[name] = g;
}

void Vfs::ln_drop(const std::string& name) const {
    auto it = ln.find(name);
    if (it == ln.end()) return;
    LinkGroup g = it->second;
    ln.erase(it);
    g->erase(std::remove(g->begin(), g->end(), name), g->end());
    if (g->size() < 2) {   // one name left: an ordinary file again
        for (auto& n : *g) ln.erase(n);
        g->clear();
    }
}

std::string Vfs::link_target(const std::string& h) const {
    if (!ln_any.load(std::memory_order_acquire) || h.compare(0, overlay.size(), overlay) != 0) return h;
    std::lock_guard<std::mutex> lk(ln_mu);
    auto it = ln.find(h.substr(overlay.size()));
    if (it == ln.end() || !is_alias(h)) return h;
    const std::string c = ln_content(*it->second);
    return c.empty() ? h : overlay + c;
}

unsigned Vfs::link_count(const std::string& h) const {
    if (!ln_any.load(std::memory_order_acquire) || h.compare(0, overlay.size(), overlay) != 0) return 0;
    std::lock_guard<std::mutex> lk(ln_mu);
    const std::string canon = h.substr(overlay.size());
    auto it = ln.find(canon);
    if (it == ln.end()) return 0;
    const std::string c = ln_content(*it->second);
    if (c.empty() || (c != canon && !is_alias(h))) return 0;   // a new file under an old name
    unsigned n = 0;
    for (auto& m : *it->second) n += m == c || is_alias(overlay + m);
    return n;
}

unsigned Vfs::link_count(int fd) const {
    if (!ln_any.load(std::memory_order_acquire)) return 0;
    char p[MAXPATHLEN];
    return fileabi::fd_path(fd, p) == 0 ? link_count(std::string(p)) : 0;
}

int Vfs::make_link(const std::string& from, const std::string& to) const {
    wh_ensure();
    std::lock_guard<std::mutex> lk(ln_mu);
    auto it = ln.find(from);
    std::string content = from;
    if (it != ln.end() && is_alias(overlay + from)) content = ln_content(*it->second);
    if (content.empty()) return ENOENT;
    const std::string src = overlay + content, dst = overlay + to;
    struct stat st;
    if (lstat(src.c_str(), &st) != 0) return errno;
    if (S_ISDIR(st.st_mode)) return EPERM;
    if (lstat(dst.c_str(), &st) == 0) return EEXIST;
    if (it == ln.end() && real_links()) {   // a file already aliased stays aliased: one count for all names
        if (link(src.c_str(), dst.c_str()) == 0) return 0;
        if (errno != EACCES && errno != EPERM && errno != EOPNOTSUPP && errno != ENOSYS) return errno;
    }
    LinkGroup g;
    if (it != ln.end()) g = it->second;
    else {
        g = std::make_shared<std::vector<std::string>>();
        ln_add(g, content);
    }
    ln_add(g, to);
    ln_save();   // first: a stand-in nobody lists would be an empty file for good
    const std::string tmp = overlay + kLinkNew;
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int e = fd < 0 ? errno : 0;
    if (fd >= 0) {
        const struct timespec mark[2] = {{kStandInTime, 0}, {kStandInTime, 0}};
        if (futimens(fd, mark) != 0) e = errno;
        close(fd);
        if (!e && host_rename2(tmp, dst, 1 /* RENAME_NOREPLACE */) != 0 && (errno == EEXIST || rename(tmp.c_str(), dst.c_str()) != 0))
            e = errno;
        if (e) unlink(tmp.c_str());
    }
    if (e) { ln_drop(to); ln_save(); }
    return e;
}

// canon is about to lose the file: if it holds the content, move that to another of its names. The name
// that holds it is listed first from here on, so whatever appears under canon is never taken for it.
// false (errno set): the content could not be moved, so canon must not be destroyed.
bool Vfs::ln_release_locked(const std::string& canon) const {
    auto it = ln.find(canon);
    if (it == ln.end()) return true;
    std::vector<std::string>& g = *it->second;
    std::string holder = ln_content(g);
    if (holder == canon) {
        for (auto& a : g) {
            if (a == canon || !is_alias(overlay + a)) continue;
            const std::string from = overlay + canon, to = overlay + a, heir = a;
            // Swapping keeps something under `canon` for a rename onto it to replace; else it just moves.
            if (host_rename2(from, to, 2 /* RENAME_EXCHANGE */) != 0 && rename(from.c_str(), to.c_str()) != 0) return false;
            plat::xattr_sidecar_renamed(from.c_str(), to.c_str());
            holder = heir;
            break;
        }
    }
    auto at = std::find(g.begin(), g.end(), holder);
    if (at != g.end()) std::rotate(g.begin(), at, at + 1);
    return true;
}

// The last name of a file goes: a later file that gets its inode must not count as set-user-ID.
void Vfs::forget_suid(const std::string& h) const {
    struct stat st;
    if (lstat(h.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1) note_mode(h, -1, 0);
}

// HFS+ and APFS never give a removed file's number to a new file; ext4 and f2fs do so at once. An iOS cache that asks
// "same number, same second?" would then take a file replaced twice within a second for the old one. The last removed
// small files are kept open: a number stays taken as long as somebody has the file. Caller holds ln_mu.
static void keep_number(const std::string& h) {
    static int held[128];   // 0 = none yet
    static size_t at = 0;
    const int fd = open(h.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size > 256 * 1024) { close(fd); return; }
    int& slot = held[at++ % (sizeof held / sizeof held[0])];
    if (slot > 0) close(slot);
    slot = fd;
}

// The path of a name, not of the file behind it: what unlink and rename act on. resolve() follows a
// stand-in, and by now another thread may have changed which names are stand-ins, so it is rebuilt.
std::string Vfs::ln_name_path(const std::string& canon, const std::string& host) const {
    const std::string dir = overlay + "/";
    if (host.compare(0, dir.size(), dir) != 0 || host.compare(overlay.size(), strlen(kVoid), kVoid) == 0) return host;
    return overlay + vfs_host_name(canon);
}

int Vfs::unlink_file(const std::string& canon, const std::string& host) const {
    std::lock_guard<std::mutex> lk(ln_mu);   // across the host call: no link may appear in between
    const std::string name = ln_name_path(canon, host);
    const bool linked = ln.count(canon) != 0;
    if (linked && !ln_release_locked(canon)) return errno;   // one name of several: the file stays under another
    if (!linked) { forget_suid(name); keep_number(name); }
    if (unlink(name.c_str()) != 0 && !(linked && errno == ENOENT)) return errno;
    plat::xattr_sidecar_removed(name.c_str());
    if (linked) { ln_drop(canon); ln_save(); }
    return 0;
}

// The names at or under `from` (a renamed directory takes its names with it).
static std::vector<std::pair<std::string, std::string>> moves(
    const std::unordered_map<std::string, std::shared_ptr<std::vector<std::string>>>& ln, const std::string& from, const std::string& to) {
    std::vector<std::pair<std::string, std::string>> out;
    for (auto& [name, g] : ln)
        if (name == from || (name.size() > from.size() && name[from.size()] == '/' && name.compare(0, from.size(), from) == 0))
            out.emplace_back(name, to + name.substr(from.size()));
    return out;
}

int Vfs::rename_file(const std::string& from, const std::string& to, std::string from_host, std::string to_host) const {
    std::lock_guard<std::mutex> lk(ln_mu);
    from_host = ln_name_path(from, from_host);
    to_host = ln_name_path(to, to_host);
    const std::string before = ln_dump();
    const auto names = moves(ln, from, to);   // linked names at or under `from`: a directory takes them along
    const bool replaced = ln.count(to) != 0;
    if (replaced && !ln_release_locked(to)) return errno;
    if (!replaced) { forget_suid(to_host); keep_number(to_host); }
    if (!names.empty()) {
        // Both the old and the new names are listed before the host renames, so a kill on either side of it
        // leaves the file reachable. `to` leaves the file it named first: one name, one file.
        if (replaced) {
            auto f = ln.find(from);
            if (f == ln.end() || f->second != ln[to]) ln_drop(to);
        }
        for (auto& [a, b] : names)
            if (!ln.count(b)) ln_add(ln[a], b);
    }
    if (replaced || !names.empty()) ln_save();
    if (rename(from_host.c_str(), to_host.c_str()) != 0) {
        const int e = errno == EEXIST ? ENOTEMPTY : errno;
        if (replaced || !names.empty()) { ln_parse(before); ln_save(); }
        return e;
    }
    for (auto& [a, b] : names) ln_drop(a);
    if (replaced && names.empty()) ln_drop(to);
    if (replaced || !names.empty()) ln_save();
    plat::xattr_sidecar_renamed(from_host.c_str(), to_host.c_str());
    return 0;
}
#endif

}  // namespace kern

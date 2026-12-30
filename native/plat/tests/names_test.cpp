// kern/vfs.cpp on a scratch overlay: hard links without link() (the default) and real ones with
// IOSUSER_HARDLINKS=1, unlink and rename of linked names, restarts, kills and threads. Linux only: on Apple
// hosts the code under test does not exist.
//   names_test DIR [seconds-of-kill-loop] [seconds-of-threads]
#include <cstdio>
#ifdef __APPLE__
int main() { puts("names_test: nothing to test on an Apple host"); return 0; }
#else
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "kern/guestfs.h"
#include "kern/vfs.h"
#include "kern/vfs_nfd.h"
#include "profile/profile.h"

// vfs.cpp reads the profile for the guest's device numbers only.
namespace profile {
const Profile& current() {
    static Os os = [] { Os o{}; o.version = "6.1.3"; return o; }();
    static Profile p = [] { Profile x; x.os = &os; return x; }();
    return p;
}
}

using kern::Vfs;
static int checks = 0, failed = 0;
#define CK(x) do { checks++; if (!(x)) { failed++; printf("FAIL %d: %s (errno %d)\n", __LINE__, #x, errno); } } while (0)

static Vfs v;
static std::string host(const std::string& g) { return v.resolve(g); }
static void write_file(const std::string& g, const std::string& data) {
    int fd = open(v.resolve_write(g).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { if (write(fd, data.data(), data.size()) < 0) {} close(fd); }
}
static std::string read_file(const std::string& g) {
    int fd = open(host(g).c_str(), O_RDONLY);
    if (fd < 0) return "<none>";
    char b[256];
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    return std::string(b, n > 0 ? (size_t)n : 0);
}
static unsigned nlink_of(const std::string& g) {
    struct stat st;
    const std::string h = host(g);
    if (lstat(h.c_str(), &st) != 0) return 0;
    const unsigned n = v.link_count(h);
    return n ? n : (unsigned)st.st_nlink;
}
static int unlink_g(const std::string& g) {
    std::string canon, h = v.resolve(g, "/", false, &canon);
    return v.unlink_file(canon, h);
}
static int rename_g(const std::string& a, const std::string& b) {
    std::string ca, cb, hf = v.resolve(a, "/", false, &ca);
    v.resolve(b, "/", false, &cb);
    if (ca == cb) return 0;
    struct stat s, t;
    if (lstat(hf.c_str(), &s) != 0) return errno;
    if (lstat(host(b).c_str(), &t) == 0 && s.st_ino == t.st_ino && s.st_dev == t.st_dev) return 0;   // as sys_rename
    return v.rename_file(ca, cb, hf, v.resolve_write(b, "/", false));
}
static bool exists(const std::string& g) { struct stat st; return lstat(host(g).c_str(), &st) == 0; }
static void remount(const std::string& dir) {   // what a restart reads back
    v.overlay = dir + "/overlay";
    v.root = dir + "/root";
    v.reset_whiteouts();
    v.canonical("/");
}
static void wipe(const std::string& dir) {
    if (system(("rm -rf '" + dir + "/overlay' '" + dir + "/root'; mkdir -p '" + dir + "/overlay/d' '" + dir + "/root'").c_str())) exit(2);
    remount(dir);
}

static void basics(const std::string& dir, bool fallback) {
    wipe(dir);
    write_file("/d/a", "one");
    CK(v.make_link("/d/a", "/d/b") == 0);
    CK(v.make_link("/d/a", "/d/b") == EEXIST);
    CK(v.make_link("/d", "/e") == EPERM);
    CK(v.make_link("/d/none", "/d/x") == ENOENT);
    struct stat st;
    CK(lstat((v.overlay + "/d/b").c_str(), &st) == 0 && (fallback ? st.st_size == 0 && st.st_nlink == 1 : st.st_nlink == 2));
    CK(read_file("/d/b") == "one");
    CK(nlink_of("/d/a") == 2 && nlink_of("/d/b") == 2);
    if (int fd = open(v.resolve("/d/b", "/", true).c_str(), O_RDONLY); fd >= 0) {
        CK(v.link_count(fd) == (fallback ? 2u : 0u));   // 0: the host's own count is right
        close(fd);
    }
    write_file("/d/b", "two");   // writing one name writes the file
    CK(read_file("/d/a") == "two");
    CK(v.make_link("/d/b", "/d/c") == 0 && nlink_of("/d/c") == 3 && read_file("/d/c") == "two");
    CK(rename_g("/d/b", "/d/a") == 0 && exists("/d/a") && exists("/d/b"));   // two names of one file: nothing
    remount(dir);
    CK(read_file("/d/b") == "two" && nlink_of("/d/a") == 3);
    CK(unlink_g("/d/a") == 0);   // the name that held the file
    CK(!exists("/d/a") && read_file("/d/b") == "two" && read_file("/d/c") == "two" && nlink_of("/d/c") == 2);
    CK(unlink_g("/d/c") == 0 && nlink_of("/d/b") == 1 && read_file("/d/b") == "two");

    // link-then-unlink-temporary leaves an ordinary file
    write_file("/d/tmp", "new");
    CK(v.make_link("/d/tmp", "/d/final") == 0 && unlink_g("/d/tmp") == 0);
    CK(lstat((v.overlay + "/d/final").c_str(), &st) == 0 && st.st_size == 3 && nlink_of("/d/final") == 1);

    // dpkg: keep a backup link, rename the new file over the old name
    write_file("/d/bin", "old");
    CK(v.make_link("/d/bin", "/d/bin.bak") == 0);
    write_file("/d/bin.new", "new");
    CK(rename_g("/d/bin.new", "/d/bin") == 0);
    CK(read_file("/d/bin") == "new" && read_file("/d/bin.bak") == "old");
    CK(nlink_of("/d/bin") == 1 && nlink_of("/d/bin.bak") == 1);

    // rename a stand-in, rename the holder, rename their directory
    write_file("/d/m", "mm");
    CK(v.make_link("/d/m", "/d/n") == 0);
    CK(rename_g("/d/n", "/d/n2") == 0 && !exists("/d/n") && read_file("/d/n2") == "mm" && nlink_of("/d/n2") == 2);
    CK(rename_g("/d/m", "/d/m2") == 0 && !exists("/d/m") && read_file("/d/n2") == "mm" && nlink_of("/d/m2") == 2);
    CK(rename_g("/d", "/d2") == 0 && read_file("/d2/n2") == "mm" && read_file("/d2/m2") == "mm" && nlink_of("/d2/n2") == 2);
    remount(dir);
    CK(read_file("/d2/n2") == "mm" && nlink_of("/d2/n2") == 2);
    // a stand-in of another file renamed over a name
    write_file("/d2/p", "pp");
    CK(v.make_link("/d2/p", "/d2/q") == 0 && rename_g("/d2/q", "/d2/n2") == 0);
    CK(read_file("/d2/n2") == "pp" && read_file("/d2/m2") == "mm" && nlink_of("/d2/m2") == 1 && nlink_of("/d2/n2") == 2);
    // a name of one linked file renamed over a name of another: each keeps its own
    write_file("/d2/r", "rr");
    write_file("/d2/s", "ss");
    CK(v.make_link("/d2/r", "/d2/r2") == 0 && v.make_link("/d2/s", "/d2/s2") == 0);
    CK(rename_g("/d2/r", "/d2/s") == 0 && !exists("/d2/r"));
    CK(read_file("/d2/s") == "rr" && read_file("/d2/r2") == "rr" && read_file("/d2/s2") == "ss");
    CK(nlink_of("/d2/s") == 2 && nlink_of("/d2/r2") == 2 && nlink_of("/d2/s2") == 1);
}

// Two files, "one" under a, b, c and "two" under x, y, z, while a child keeps linking, renaming and
// unlinking and is killed: a name that exists reads one of the two, and each file keeps a name until a
// rename replaces its last one.
static const char* kNames[] = {"/d/a", "/d/b", "/d/c", "/d/x", "/d/y", "/d/z"};
static void churn() {
    unsigned r = (unsigned)getpid();
    for (;;) {
        r = r * 1103515245 + 12345;
        const char* x = kNames[(r >> 8) % 6];
        const char* y = kNames[(r >> 16) % 6];
        if (!exists(x)) continue;
        const std::string mine = read_file(x);
        int names = 0, other = 0;   // of the file under x, and of the file a rename would replace
        for (const char* g : kNames) {
            if (!exists(g)) continue;
            names += read_file(g) == mine;
            other += exists(y) && read_file(g) == read_file(y);
        }
        switch ((r >> 24) % 3) {
            case 0: if (!exists(y)) v.make_link(x, y); break;
            case 1: if (!exists(y) || read_file(y) == mine || other > 1) rename_g(x, y); break;
            default: if (names > 1) unlink_g(x); break;
        }
    }
}
static void kills(const std::string& dir, int seconds) {
    wipe(dir);
    write_file("/d/a", "one");
    write_file("/d/x", "two");
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    int rounds = 0, bad = 0;
    while (std::chrono::steady_clock::now() < end && !bad) {
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) { remount(dir); churn(); _exit(0); }
        usleep(200 + rand() % 20000);
        kill(c, SIGKILL);
        waitpid(c, nullptr, 0);
        rounds++;
        remount(dir);
        int one = 0, two = 0;
        for (const char* g : kNames) {
            if (!exists(g)) continue;
            const std::string got = read_file(g);
            one += got == "one";
            two += got == "two";
            if (got != "one" && got != "two") { bad++; printf("after %d kills %s reads '%s'\n", rounds, g, got.c_str()); }
        }
        if (!one || !two) { bad++; printf("after %d kills a file has no name (%d, %d)\n", rounds, one, two); }
    }
    printf("kill loop: %d kills, %d bad\n", rounds, bad);
    CK(bad == 0);
}

// One name in two Unicode forms is one file, listed decomposed as on HFS+.
// The file manager removes a tree that holds the content of a name outside it.
static void file_manager(const std::string& dir) {
    wipe(dir);
    mkdir((v.overlay + "/d/tree").c_str(), 0755);
    write_file("/d/tree/a", "kept");
    CK(v.make_link("/d/tree/a", "/d/out") == 0);
    CK(purplish_fs_remove(v.root.c_str(), v.overlay.c_str(), "/d/tree") == 0);
    remount(dir);
    CK(!exists("/d/tree") && read_file("/d/out") == "kept" && nlink_of("/d/out") == 1);
}

static void unicode(const std::string& dir) {
    wipe(dir);
    const std::string nfc = "/d/caf\xc3\xa9 \xed\x95\x9c", nfd = "/d/cafe\xcc\x81 \xe1\x84\x92\xe1\x85\xa1\xe1\x86\xab";
    CK(kern::hfs_name(nfc) == nfd && kern::hfs_name(nfd) == nfd);
    CK(kern::hfs_name("plain") == "plain" && kern::hfs_name("\xff\xfe") == "\xff\xfe");
    CK(kern::hfs_name("\xe2\x84\xab") == "\xe2\x84\xab");   // U+212B is in a range HFS+ leaves alone
    CK(kern::hfs_name("a\xcc\x81\xcc\xa3") == "a\xcc\xa3\xcc\x81");   // marks by combining class
    write_file(nfc, "u");
    CK(read_file(nfc) == "u" && read_file(nfd) == "u");
    int entries = 0;
    DIR* d = opendir((v.overlay + "/d").c_str());
    while (dirent* e = d ? readdir(d) : nullptr)
        if (e->d_name[0] != '.') { entries++; CK("/d/" + std::string(e->d_name) == nfd); }
    if (d) closedir(d);
    CK(entries == 1);
    write_file(nfd, "v");
    CK(read_file(nfc) == "v" && unlink_g(nfc) == 0 && !exists(nfd));
    // a rootfs name deleted by the other form stays deleted, also after a restart
    if (system(("printf r > '" + dir + "/root/cafe\xcc\x81'").c_str())) exit(2);
    CK(read_file("/caf\xc3\xa9") == "r" && unlink_g("/caf\xc3\xa9") == 0);
    remount(dir);
    CK(!exists("/cafe\xcc\x81") && !exists("/caf\xc3\xa9"));
}

static void threads(const std::string& dir, int seconds) {
    wipe(dir);
    std::atomic<long> ops{0}, bad{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> t;
    for (int i = 0; i < 4; i++)
        t.emplace_back([&, i] {
            const std::string a = "/d/a" + std::to_string(i), b = "/d/b" + std::to_string(i), c = "/d/c" + std::to_string(i);
            const std::string data = "data" + std::to_string(i);
            while (!stop) {
                write_file(a, data);
                bad += v.make_link(a, b) != 0;
                bad += read_file(b) != data;
                bad += rename_g(b, c) != 0;
                bad += unlink_g(a) != 0;
                bad += read_file(c) != data;
                bad += unlink_g(c) != 0;
                ops += 6;
            }
        });
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    stop = true;
    for (auto& x : t) x.join();
    printf("threads: %ld operations, %ld bad\n", ops.load(), bad.load());
    CK(bad == 0);
}

// A file replaced or made anew gets a number that no recently removed file had (HFS+ and APFS never reuse one).
static void numbers() {
    std::vector<ino_t> seen;
    int again = 0;
    for (int i = 0; i < 60; i++) {
        write_file("/num.new", "x");
        if (i % 3 == 2) CK(unlink_g("/num") == 0);
        CK(rename_g("/num.new", "/num") == 0);
        struct stat st {};
        CK(stat(host("/num").c_str(), &st) == 0);
        for (ino_t n : seen) again += n == st.st_ino;
        seen.push_back(st.st_ino);
    }
    CK(again == 0);
}

int main(int argc, char** argv) {
    if (argc < 2) { puts("usage: names_test DIR [kill-seconds] [thread-seconds]"); return 2; }
    char real[4096];   // as main.cpp does: an app's /data/user/0 is a link, and /proc/self/fd answers with its target
    const std::string dir = std::string(realpath(argv[1], real) ? real : argv[1]) + "/names";
    mkdir(dir.c_str(), 0755);
    const char* on = getenv("IOSUSER_HARDLINKS");
    bool fallback = !(on && *on && *on != '0');
    const std::string a = dir + "/linkprobe", b = a + "2";   // Android refuses link(): stand-ins even when asked for real ones
    close(open(a.c_str(), O_CREAT | O_WRONLY, 0600));
    if (!fallback && link(a.c_str(), b.c_str()) && (errno == EACCES || errno == EPERM)) fallback = true;
    unlink(a.c_str()), unlink(b.c_str());
    printf("real links: %s\n", fallback ? "off" : "on");
    basics(dir, fallback);
    unicode(dir);
    file_manager(dir);
    numbers();
    if (argc > 2 && atoi(argv[2])) kills(dir, atoi(argv[2]));
    if (argc > 3 && atoi(argv[3])) threads(dir, atoi(argv[3]));
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
#endif

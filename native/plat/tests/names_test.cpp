// kern/vfs.cpp on a scratch overlay: hard links where the host has none (IOSUSER_NO_HARDLINKS=1) and
// real ones without it, unlink and rename of linked names, restarts, kills and threads. Linux only:
// on Apple hosts the code under test does not exist.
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

#include "kern/vfs.h"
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
}

// The file under the names a, b, c while a child keeps linking, renaming and unlinking and is killed:
// every name that exists must read the file, and one must exist.
static void churn() {
    static const char* n[] = {"/d/a", "/d/b", "/d/c"};
    unsigned r = (unsigned)getpid();
    for (;;) {
        r = r * 1103515245 + 12345;
        const char* x = n[(r >> 8) % 3];
        const char* y = n[(r >> 16) % 3];
        const int have = exists(n[0]) + exists(n[1]) + exists(n[2]);
        switch ((r >> 24) % 3) {
            case 0: if (exists(x) && !exists(y)) v.make_link(x, y); break;
            case 1: if (exists(x)) rename_g(x, y); break;
            default: if (have > 1 && exists(x)) unlink_g(x); break;
        }
    }
}
static void kills(const std::string& dir, int seconds) {
    wipe(dir);
    write_file("/d/a", "data");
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
        int names = 0;
        for (const char* g : {"/d/a", "/d/b", "/d/c"})
            if (exists(g)) {
                names++;
                if (read_file(g) != "data") { bad++; printf("after %d kills %s reads '%s'\n", rounds, g, read_file(g).c_str()); }
            }
        if (!names) { bad++; printf("after %d kills no name is left\n", rounds); }
    }
    printf("kill loop: %d kills, %d bad\n", rounds, bad);
    CK(bad == 0);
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

int main(int argc, char** argv) {
    if (argc < 2) { puts("usage: names_test DIR [kill-seconds] [thread-seconds]"); return 2; }
    const std::string dir = std::string(argv[1]) + "/names";
    mkdir(dir.c_str(), 0755);
    const char* off = getenv("IOSUSER_NO_HARDLINKS");
    const bool fallback = off && *off && *off != '0';
    printf("real links: %s\n", fallback ? "off" : "on");
    basics(dir, fallback);
    if (argc > 2 && atoi(argv[2])) kills(dir, atoi(argv[2]));
    if (argc > 3 && atoi(argv[3])) threads(dir, atoi(argv[3]));
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
#endif

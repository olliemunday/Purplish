// kern/file_abi.h off Apple, against the real filesystem. Usage: file_abi_test [dir]; it works in a new folder under
// `dir` (default "."), so run it once on ext4 and once on tmpfs. Run as a normal user (root ignores file modes).
// Under sanitizers, without CMake, from native/:
//     g++ -std=c++20 -fsanitize=address,undefined -I . -I plat/linux/compat plat/tests/file_abi_test.cpp
#include <cstdio>
#ifdef __APPLE__
int main() { puts("file_abi: not on Apple (skipped)"); return 0; }
#else
#include <cstdlib>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>

#include "kern/file_abi.h"

namespace fa = kern::fileabi;
namespace g = kern::gabi;

static int g_fail, g_ok;
#define CHECK(x) do { if (x) g_ok++; else { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno); g_fail++; } } while (0)

static std::string dir;
static std::string P(const char* n) { return dir + "/" + n; }
static void make(const std::string& p, const char* text) {
    int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    close(fd);
}
static std::string slurp(const std::string& p) {
    char b[256] = {};
    int fd = open(p.c_str(), O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
    close(fd);
    return n < 0 ? "<error>" : std::string(b, n);
}

static void flags() {
    CHECK(fa::host_open_flags(0) == (O_RDONLY | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_RDWR_ | g::O_CREAT_ | g::O_EXCL_) == (O_RDWR | O_CREAT | O_EXCL | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_EXCL_) == (O_RDONLY | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_NONBLOCK_ | g::O_APPEND_) == (O_NONBLOCK | O_APPEND | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_SYNC_) == (O_SYNC | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_DSYNC_) == (O_DSYNC | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_NOFOLLOW_ | g::O_DIRECTORY_) == (O_NOFOLLOW | O_DIRECTORY | O_NOCTTY));
    CHECK(fa::host_open_flags(g::O_TRUNC_ | g::O_CLOEXEC_) == (O_TRUNC | O_CLOEXEC | O_NOCTTY));
    // Guest-only bits never become some other host flag (0x40 is O_CREAT and 0x80 O_EXCL on Linux).
    CHECK(fa::host_open_flags(g::O_ASYNC_ | g::O_EVTONLY_ | g::O_SHLOCK_ | g::O_EXLOCK_ | g::O_SYMLINK_) == (O_RDONLY | O_NOCTTY));
    for (int f : {0, g::O_WRONLY_, g::O_RDWR_ | g::O_APPEND_, g::O_NONBLOCK_ | g::O_SYNC_, g::O_DSYNC_})
        CHECK(fa::guest_status_flags(fa::host_open_flags(f)) == f);
    CHECK(fa::guest_status_flags(O_RDONLY | O_DIRECTORY | O_NOFOLLOW | 0400000 /* O_LARGEFILE */) == 0);
    CHECK(fa::host_status_flags(g::O_NONBLOCK_ | g::O_ASYNC_ | g::O_SYNC_) == O_NONBLOCK);
    CHECK(fa::host_whence(g::SEEK_HOLE_) == SEEK_HOLE && fa::host_whence(g::SEEK_DATA_) == SEEK_DATA);
    CHECK(fa::host_whence(g::SEEK_SET_) == SEEK_SET && fa::host_whence(g::SEEK_END_) == SEEK_END && fa::host_whence(9) == 9);

    make(P("fl"), "x");
    int fd = fa::open_guest(P("fl").c_str(), g::O_RDWR_, 0);
    CHECK(fa::status_fcntl(fd, g::F_GETFL_, 0) == g::O_RDWR_);
    CHECK(fa::status_fcntl(fd, g::F_SETFL_, g::O_APPEND_ | g::O_NONBLOCK_) == 0);
    CHECK(fa::status_fcntl(fd, g::F_GETFL_, 0) == (g::O_RDWR_ | g::O_APPEND_ | g::O_NONBLOCK_));
    // Guest 5 and 6 are F_GETLK / F_SETLK on Linux. The number is a guest pid: kept, never given to the host.
    CHECK(fa::status_fcntl(fd, g::F_GETOWN_, 0) == -1 && errno == ENOTTY);
    CHECK(fa::status_fcntl(fd, g::F_SETOWN_, 101) == -1 && errno == ENOTTY);
    int sp[2], pp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0 && pipe(pp) == 0);
    CHECK(fa::status_fcntl(sp[0], g::F_SETOWN_, 101) == 0 && fa::status_fcntl(sp[0], g::F_GETOWN_, 0) == 101);
    CHECK(fa::status_fcntl(sp[1], g::F_GETOWN_, 0) == 0);
    CHECK(fa::status_fcntl(pp[0], g::F_SETOWN_, 101) == 0);
    const int back = fa::status_fcntl(pp[0], g::F_GETOWN_, 0);
    CHECK(back == -101 && !fa::status_failed(back));
    CHECK(fcntl(sp[0], F_GETOWN) == 0);   // the host was not told
    for (int x : {sp[0], sp[1], pp[0], pp[1]}) close(x);
    CHECK(fa::status_fcntl(fd, 99, 0) == -1 && errno == EINVAL);
    close(fd);
}

static void opens() {
    mkdir(P("d").c_str(), 0755);
    make(P("f"), "hello");
    CHECK(symlink("f", P("ln").c_str()) == 0);
    auto fails = [&](const char* n, int gf, int want) {
        errno = 0;
        int fd = fa::open_guest(P(n).c_str(), gf, 0644);
        if (fd >= 0) { close(fd); return false; }
        return errno == want;
    };
    auto works = [&](const char* n, int gf) {
        int fd = fa::open_guest(P(n).c_str(), gf, 0644);
        if (fd < 0) return false;
        close(fd);
        return true;
    };
    CHECK(fails("d", g::O_WRONLY_, EISDIR));
    CHECK(fails("d", g::O_RDWR_, EISDIR));
    CHECK(fails("d", g::O_TRUNC_, EISDIR));
    CHECK(works("d", g::O_RDONLY_));
    CHECK(works("d", g::O_CREAT_));                       // xnu allows it, Linux alone would say EISDIR
    CHECK(fails("d", g::O_CREAT_ | g::O_EXCL_, EEXIST));
    CHECK(fails("n", g::O_CREAT_ | g::O_DIRECTORY_, EINVAL));
    CHECK(fails("f", g::O_ACCMODE_, EINVAL));
    CHECK(fails("f", g::O_DIRECTORY_, ENOTDIR));
    CHECK(fails("f", g::O_CREAT_ | g::O_EXCL_ | g::O_WRONLY_, EEXIST));
    CHECK(fails("ln", g::O_CREAT_ | g::O_EXCL_ | g::O_WRONLY_, EEXIST));
    CHECK(fails("ln", g::O_NOFOLLOW_, ELOOP));
    CHECK(fails("ln", g::O_NOFOLLOW_ | g::O_SYMLINK_, ELOOP));
    fa::HStat st;
    int fd = fa::open_guest(P("ln").c_str(), g::O_SYMLINK_, 0);
    CHECK(fd >= 0 && fa::xfstat(fd, &st) == 0 && S_ISLNK(st.st_mode));
    close(fd);

    // O_SHLOCK / O_EXLOCK: flock() taken at open, before O_TRUNC.
    const int nb = g::O_NONBLOCK_;
    int ex = fa::open_guest(P("f").c_str(), g::O_RDWR_ | g::O_EXLOCK_, 0);
    CHECK(ex >= 0);
    CHECK(fails("f", g::O_EXLOCK_ | nb, EWOULDBLOCK));
    CHECK(fails("f", g::O_SHLOCK_ | nb, EWOULDBLOCK));
    CHECK(fails("f", g::O_WRONLY_ | g::O_TRUNC_ | g::O_EXLOCK_ | nb, EWOULDBLOCK));
    CHECK(slurp(P("f")) == "hello");   // a refused lock truncates nothing
    close(ex);
    int sh = fa::open_guest(P("f").c_str(), g::O_SHLOCK_, 0);
    CHECK(sh >= 0 && works("f", g::O_SHLOCK_ | nb));
    CHECK(fails("f", g::O_EXLOCK_ | nb, EWOULDBLOCK));
    close(sh);
    CHECK(works("f", g::O_RDONLY_ | g::O_TRUNC_ | g::O_SHLOCK_) && slurp(P("f")).empty());
}

static void paths_and_append() {
    char p[MAXPATHLEN];
    char rp[MAXPATHLEN];
    CHECK(realpath(dir.c_str(), rp) != nullptr);
    const std::string base = rp;
    make(P("p"), "abc");
    int fd = open(P("p").c_str(), O_RDONLY);
    CHECK(fa::fd_path(fd, p) == 0 && base + "/p" == p);
    CHECK(rename(P("p").c_str(), P("q").c_str()) == 0);
    CHECK(fa::fd_path(fd, p) == 0 && base + "/q" == p);
    CHECK(unlink(P("q").c_str()) == 0);
#ifndef _WIN32   // the name it was opened by
    CHECK(fa::fd_path(fd, p) == 0 && base + "/q" == p);
#endif
    char c = 0;
    CHECK(read(fd, &c, 1) == 1 && c == 'a');   // an unlinked file stays readable
    close(fd);
    make(P("r (deleted)"), "r");
    fd = open(P("r (deleted)").c_str(), O_RDONLY);
    CHECK(fa::fd_path(fd, p) == 0 && base + "/r (deleted)" == p);
    close(fd);
    int pp[2];
    CHECK(pipe(pp) == 0);
    CHECK(fa::fd_path(pp[0], p) == -1 && errno == EBADF);
    close(pp[0]);
    close(pp[1]);
    CHECK(fa::fd_path(9999, p) == -1 && errno == EBADF);
    fd = memfd_create("x", 0);
    CHECK(fd >= 0 && fa::fd_path(fd, p) == -1 && errno == EBADF);
    close(fd);

    make(P("a"), "0123456789");
    fd = fa::open_guest(P("a").c_str(), g::O_WRONLY_ | g::O_APPEND_, 0);
    int fd2 = dup(fd);
    CHECK(fa::pwrite_at(fd, "XY", 2, 2) == 2 && slurp(P("a")) == "01XY456789");   // pwrite ignores append
    CHECK(fcntl(fd2, F_GETFL) & O_APPEND);                                       // the description keeps it
    CHECK(write(fd2, "Z", 1) == 1 && slurp(P("a")) == "01XY456789Z");
    CHECK(chmod(P("a").c_str(), 0400) == 0);   // no second open now: the fallback
    CHECK(fa::pwrite_at(fd, "Q", 1, 0) == 1 && (fcntl(fd2, F_GETFL) & O_APPEND));
    chmod(P("a").c_str(), 0644);
    CHECK(slurp(P("a")) == "Q1XY456789Z");
    close(fd);
    close(fd2);
}

static void stats(const char* fsname) {
    make(P("s"), "stat");
    fa::HStat a, b;
    CHECK(fa::xstat(P("s").c_str(), &a) == 0);
    CHECK(fa::btime_of(a).tv_sec > 0 && fa::btime_of(a).tv_sec <= fa::mtime_of(a).tv_sec);
#ifdef _WIN32
    constexpr int kStep = 100;   // NTFS
#else
    constexpr int kStep = 1;
#endif
    const struct timespec ts[2] = {{1000000, 123456789}, {2000000, 987654321}};
    CHECK(utimensat(AT_FDCWD, P("s").c_str(), ts, 0) == 0);
    CHECK(fa::xstat(P("s").c_str(), &a) == 0);
    CHECK(fa::atime_of(a).tv_sec == 1000000 && fa::atime_of(a).tv_nsec / kStep == 123456789 / kStep);
    CHECK(fa::mtime_of(a).tv_sec == 2000000 && fa::mtime_of(a).tv_nsec / kStep == 987654321 / kStep);
    CHECK(fa::btime_of(a).tv_sec == 2000000);   // pulled back with mtime, as HFS+ does
    int fd = open(P("s").c_str(), O_RDONLY);
    CHECK(fa::xfstat(fd, &b) == 0 && b.st_ino == a.st_ino && fa::btime_of(b).tv_sec == 2000000);

    // chflags storage
    CHECK(fa::flags_of(a) == 0);
    fa::set_flags(P("s").c_str(), -1, true, g::UF_HIDDEN_ | g::UF_IMMUTABLE_);
    CHECK(fa::xstat(P("s").c_str(), &a) == 0);
    if (fa::flags_of(a) == 0) printf("note: %s keeps no user.* attributes, so no flags there\n", fsname);
    else {
        CHECK(fa::flags_of(a) == g::UF_HIDDEN_);   // the immutable bit is not stored
        CHECK(fa::xfstat(fd, &b) == 0 && fa::flags_of(b) == g::UF_HIDDEN_);
        fa::set_flags("", fd, true, g::UF_NODUMP_);
        CHECK(fa::xfstat(fd, &b) == 0 && fa::flags_of(b) == g::UF_NODUMP_);
        fa::set_flags("", fd, true, 0);
        CHECK(fa::xfstat(fd, &b) == 0 && fa::flags_of(b) == 0);
    }

    // A birth time pulled back stays back when mtime moves on again, as HFS+ keeps it.
    const struct timespec later[2] = {{3000000, 0}, {4000000, 0}};
    CHECK(fa::set_times(P("s").c_str(), ts, 0) == 0 && fa::set_ftimes(fd, later) == 0);
    CHECK(fa::xstat(P("s").c_str(), &a) == 0 && fa::mtime_of(a).tv_sec == 4000000);
    if (fa::btime_of(a).tv_sec != 4000000) CHECK(fa::btime_of(a).tv_sec == 2000000);
    else printf("note: %s keeps no user.* attributes, so birth follows mtime there\n", fsname);
    close(fd);
    CHECK(symlink("s", P("sl").c_str()) == 0);
    fa::set_flags(P("sl").c_str(), -1, false, g::UF_HIDDEN_);   // a symlink cannot hold it
    CHECK(fa::xlstat(P("sl").c_str(), &b) == 0 && b.st_mode == (S_IFLNK | 0755) && fa::flags_of(b) == 0);

    // A struct made up elsewhere (pty nodes), and device numbers in Darwin's encoding.
    struct stat raw {};
    raw.st_rdev = fa::make_rdev(15, 7);   // as kern/pty.cpp writes it
    raw.st_ctim = {5, 6};
    const fa::HStat made = fa::from_stat(raw);
    CHECK(made.st_rdev == ((15u << 24) | 7) && fa::btime_of(made).tv_sec == 5 && fa::flags_of(made) == 0);
    CHECK(fa::xstat("/dev/null", &b) == 0 && b.st_rdev == ((1u << 24) | 3));   // a host node, converted

    fa::GStatfs f;
    CHECK(fa::host_statfs(dir.c_str(), &f) == 0);
    CHECK(f.f_bsize >= 512 && f.f_blocks > 0 && f.f_bfree <= f.f_blocks && f.f_iosize == 1 << 20 && f.f_type == 0x11);
    CHECK(f.f_mntonname[0] == 0 && f.f_flags == 0);
    CHECK(fa::host_statfs(P("nothing").c_str(), &f) == -1);
}

// Darwin's /dev/stderr shares the descriptor: no second file offset, no truncation.
static void dev_stderr() {
    const int saved = dup(STDERR_FILENO);
    int log = open(P("err").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(saved >= 0 && log >= 0 && dup2(log, STDERR_FILENO) == STDERR_FILENO && write(STDERR_FILENO, "one ", 4) == 4);
    int fd = fa::open_guest("/dev/stderr", g::O_WRONLY_ | g::O_CREAT_ | g::O_TRUNC_ | g::O_CLOEXEC_, 0644);
    const bool wrote = fd >= 3 && write(fd, "two", 3) == 3 && (fcntl(fd, F_GETFD) & FD_CLOEXEC);
    dup2(saved, STDERR_FILENO);   // restore before any CHECK can print
    CHECK(wrote && slurp(P("err")) == "one two");
    close(fd);
    close(log);
    close(saved);
}

static void listing_and_ids() {
    mkdir(P("t").c_str(), 0755);
    mkdir(P("t/sub").c_str(), 0755);
    make(P("t/one"), "1");
    make(P("t/sub/two"), "2");
    CHECK(fa::dir_entries(P("t").c_str()) == 2);
    CHECK(fa::dir_entries(P("t/sub").c_str()) == 1);
    CHECK(fa::dir_entries(P("t/none").c_str()) == 0);
    struct stat st;
    CHECK(lstat(P("t/sub/two").c_str(), &st) == 0);
    fa::IdPaths ids;
    std::string out;
    CHECK(!ids.remembered(P("t"), st.st_ino, out));
    CHECK(ids.find(P("t"), st.st_ino, out) && out == P("t/sub/two"));   // by search
    CHECK(ids.remembered(P("t"), st.st_ino, out) && out == P("t/sub/two"));
    CHECK(rename(P("t/sub/two").c_str(), P("t/moved").c_str()) == 0);
    CHECK(ids.find(P("t"), st.st_ino, out) && out == P("t/moved"));     // the remembered path is stale
    ids.record(st.st_ino, P("t/moved"));
    CHECK(!ids.find(P("t/sub"), st.st_ino, out));                       // only under the asked directory
    CHECK(unlink(P("t/moved").c_str()) == 0);
    CHECK(!ids.find(P("t"), st.st_ino, out));
}

int main(int argc, char** argv) {
    std::string top = argc > 1 ? argv[1] : ".";
    std::string tmpl = top + "/file_abi.XXXXXX";
    if (!mkdtemp(tmpl.data())) { perror("mkdtemp"); return 1; }
    dir = tmpl;
    umask(022);
    flags();
    opens();
    paths_and_append();
    stats(top.c_str());
    dev_stderr();
    listing_and_ids();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    printf("file_abi: %d passed, %d failed\n", g_ok, g_fail);
    return g_fail != 0;
}
#endif

// plat/xattr.h. The first part uses ordinary calls only and prints what it gets; its lines must be the
// same on a Mac (the system's calls) and on Linux (plat/linux/xattr.cpp). The rest is Linux only: the
// sidecar across restarts, torn writes, kill -9, threads and many entries.
//   xattr_test DIR [seconds-of-kill-loop] [seconds-of-threads] [entries]
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "plat/xattr.h"
#ifndef __APPLE__
#include <signal.h>
#include <sys/wait.h>

#include <atomic>
#include <chrono>
#include <thread>
#endif

using plat::XattrTarget;

static const char* err() {
    switch (errno) {
        case ENOATTR: return "ENOATTR";
        case EEXIST: return "EEXIST";
        case ENOENT: return "ENOENT";
        case ERANGE: return "ERANGE";
        default: { static char b[32]; snprintf(b, sizeof b, "errno %d", errno); return b; }
    }
}
static XattrTarget at(const std::string& p, bool nofollow = false) { return {p.c_str(), -1, nofollow}; }
static std::string pattern(size_t n, char seed) {
    std::string s(n, 0);
    for (size_t i = 0; i < n; i++) s[i] = (char)(seed + i % 23);
    return s;
}
static int set(const XattrTarget& t, const char* name, const std::string& v, unsigned flags = 0) {
    return plat::xattr_set(t, name, v.data(), v.size(), flags);
}
// "<size>:<first bytes>" or the error.
static std::string get(const XattrTarget& t, const char* name, std::string* whole = nullptr) {
    ssize_t n = plat::xattr_get(t, name, nullptr, 0);
    if (n < 0) return err();
    std::string v((size_t)n, 0);
    if (n && plat::xattr_get(t, name, &v[0], v.size()) != n) return err();
    if (whole) *whole = v;
    return std::to_string(n) + ":" + v.substr(0, 8);
}
static std::string list(const XattrTarget& t) {
    ssize_t n, got;
    std::string v;
    for (;;) {   // another thread may add or remove a name between the two calls
        n = plat::xattr_list(t, nullptr, 0);
        if (n < 0) return err();
        v.assign((size_t)n, 0);
        got = n ? plat::xattr_list(t, &v[0], v.size()) : 0;
        if (got >= 0) break;
        if (errno != ERANGE) return err();
    }
    v.resize((size_t)got);
    std::vector<std::string> names;
    for (size_t i = 0; i < v.size(); i += strlen(&v[i]) + 1)
        if (strncmp(&v[i], "com.apple.", 10)) names.push_back(&v[i]);   // the Mac's own marks
    std::sort(names.begin(), names.end());
    std::string out;
    for (auto& s : names) out += s + " ";
    return out;
}
static void say(const char* what, int r) { printf("%-28s %s\n", what, r == 0 ? "0" : err()); }
static void show(const char* what, const std::string& v) { printf("%-28s %s\n", what, v.c_str()); }
static void make(const std::string& p) { int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd >= 0) close(fd); }
static void run(const std::string& cmd) { if (system(cmd.c_str())) { puts("shell failed"); exit(2); } }

static void conformance(const std::string& dir) {
    const std::string f = dir + "/file", d = dir + "/dir", l = dir + "/link", p = dir + "/fifo", dangling = dir + "/dangling";
    make(f);
    mkdir(d.c_str(), 0755);
    if (symlink("file", l.c_str()) || symlink("nowhere", dangling.c_str()) || mkfifo(p.c_str(), 0644)) exit(2);
    const struct { const char* label; std::string path; bool nofollow; } all[] = {
        {"file", f, false}, {"dir", d, false}, {"symlink", l, true}, {"dangling", dangling, true}, {"fifo", p, false}};
    for (auto& x : all) {
        const XattrTarget t = at(x.path, x.nofollow);
        printf("-- %s\n", x.label);
        show("get missing", get(t, "a"));
        say("replace missing", set(t, "a", "x", plat::kXattrReplace));
        say("set", set(t, "a", "hello"));
        say("create existing", set(t, "a", "x", plat::kXattrCreate));
        say("replace", set(t, "a", "world!", plat::kXattrReplace));
        show("get", get(t, "a"));
        char small[2];
        show("get short buffer", plat::xattr_get(t, "a", small, sizeof small) < 0 ? err() : "ok");
        say("set empty", set(t, "e", ""));
        show("get empty", get(t, "e"));
        for (size_t n : {3000u, 3968u, 3969u, 5000u, 100000u}) {   // across the host's limit and back
            const std::string v = pattern(n, 'A');
            std::string back;
            say("set big", set(t, "big", v));
            get(t, "big", &back);
            show("big round trip", back == v ? std::to_string(n) + " ok" : "differs");
        }
        say("big to small", set(t, "big", "tiny"));
        show("get", get(t, "big"));
        for (int i = 0; i < 6; i++) set(t, ("m" + std::to_string(i)).c_str(), pattern(1500, (char)('a' + i)));   // ext4 counts them together
        show("medium 0", get(t, "m0"));
        show("medium 5", get(t, "m5"));
        show("list", list(t));
        say("remove", plat::xattr_remove(t, "a"));
        say("remove again", plat::xattr_remove(t, "a"));
        show("list", list(t));
        show("short list", plat::xattr_list(t, small, sizeof small) < 0 ? err() : "ok");
    }
    puts("-- follow");
    show("through the link", get(at(l), "m0"));
    show("the file has it too", get(at(f), "m0"));
    show("missing file", get(at(dir + "/nothing"), "a"));
    puts("-- fd");
    int fd = open(f.c_str(), O_RDONLY);
    const XattrTarget byfd{nullptr, fd, false};
    say("set by fd", set(byfd, "byfd", pattern(9000, 'f')));
    show("get by path", get(at(f), "byfd"));
    say("remove by fd", plat::xattr_remove(byfd, "byfd"));
    show("get by path", get(at(f), "byfd"));
    close(fd);
    puts("-- rename, replace, remove");
    const std::string moved = d + "/moved";
    set(at(f), "keep", pattern(8000, 'k'));
    say("rename", rename(f.c_str(), moved.c_str()));
    plat::xattr_sidecar_renamed(f.c_str(), moved.c_str());
    show("moved", get(at(moved), "keep"));
    say("rename dir", rename(d.c_str(), (dir + "/dir2").c_str()));
    plat::xattr_sidecar_renamed(d.c_str(), (dir + "/dir2").c_str());
    show("moved with its dir", get(at(dir + "/dir2/moved"), "keep"));
    make(f);
    set(at(f), "other", "1");
    say("replace by rename", rename(f.c_str(), (dir + "/dir2/moved").c_str()));
    plat::xattr_sidecar_renamed(f.c_str(), (dir + "/dir2/moved").c_str());
    show("the replaced one's is gone", get(at(dir + "/dir2/moved"), "keep"));
    show("the new one's is there", get(at(dir + "/dir2/moved"), "other"));
    set(at(l, true), "gone", "1");
    say("unlink symlink", unlink(l.c_str()));
    plat::xattr_sidecar_removed(l.c_str());
    if (symlink("file", l.c_str())) exit(2);
    show("a new symlink has none", get(at(l, true), "gone"));
}

#ifndef __APPLE__
static int checks = 0, failed = 0;
#define CK(x) do { checks++; if (!(x)) { failed++; printf("FAIL %d: %s (%s)\n", __LINE__, #x, err()); } } while (0)

static std::string value_of(const std::string& path, const char* name) {
    std::string v;
    if (get(at(path, true), name, &v)[0] == 'E') return "<none>";
    return v;
}
static off_t size_of(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 ? st.st_size : -1; }

static void restarts(const std::string& dir) {
    const std::string ov = dir + "/ov", index = ov + "/.ios-user-xattr";
    run("rm -rf '" + ov + "' '" + ov + "2'; mkdir -p '" + ov + "/d'");
    plat::xattr_sidecar_open(index.c_str());
    if (symlink("x", (ov + "/d/l").c_str())) exit(2);
    make(ov + "/d/f");
    set(at(ov + "/d/l", true), "a", "of the link");
    set(at(ov + "/d/f"), "big", pattern(20000, 'b'));
    plat::xattr_sidecar_open(index.c_str());
    CK(value_of(ov + "/d/l", "a") == "of the link");
    CK(value_of(ov + "/d/f", "big") == pattern(20000, 'b'));
    // a torn write: half a record, then more records after the reopen must survive the next one
    const off_t good = size_of(index);
    int fd = open(index.c_str(), O_WRONLY | O_APPEND);
    CK(write(fd, "\x40\x00\x00\x00 half a record", 18) == 18);
    close(fd);
    plat::xattr_sidecar_open(index.c_str());
    CK(size_of(index) == good);
    set(at(ov + "/d/l", true), "b", "after");
    plat::xattr_sidecar_open(index.c_str());
    CK(value_of(ov + "/d/l", "a") == "of the link" && value_of(ov + "/d/l", "b") == "after");
    // the overlay copied elsewhere keeps them: keys are relative
    run("cp -a '" + ov + "' '" + ov + "2'");
    plat::xattr_sidecar_open((ov + "2/.ios-user-xattr").c_str());
    CK(value_of(ov + "2/d/l", "a") == "of the link");
    CK(value_of(ov + "2/d/f", "big") == pattern(20000, 'b'));
    // the same overlay through a symlink (fd targets name the real path)
    run("ln -sfn '" + ov + "' '" + ov + "-via'");
    plat::xattr_sidecar_open((ov + "-via/.ios-user-xattr").c_str());
    int ff = open((ov + "-via/d/f").c_str(), O_RDONLY);
    std::string v;
    CK(get({nullptr, ff, false}, "big", &v)[0] != 'E' && v == pattern(20000, 'b'));
    close(ff);
    // overwriting one value many times stays small (compaction)
    plat::xattr_sidecar_open(index.c_str());
    for (int i = 0; i < 2000; i++) set(at(ov + "/d/l", true), "a", pattern(4000, (char)('a' + i % 20)));
    CK(size_of(index) < 2 << 20);
    plat::xattr_sidecar_open(index.c_str());
    CK(value_of(ov + "/d/l", "a") == pattern(4000, (char)('a' + 1999 % 20)) && value_of(ov + "/d/l", "b") == "after");
}

// A child writes generation after generation to a symlink and a file, renaming the symlink, and reports
// each finished one; it is killed at a random moment. The index must load, hold the fixed entry, and hold
// whole values no older than the last one reported.
static void kills(const std::string& dir, int seconds) {
    const std::string ov = dir + "/kill", index = ov + "/.ios-user-xattr";
    run("rm -rf '" + ov + "'; mkdir -p '" + ov + "'");
    if (symlink("x", (ov + "/fixed").c_str()) || symlink("x", (ov + "/l0").c_str())) exit(2);
    make(ov + "/f");
    plat::xattr_sidecar_open(index.c_str());
    set(at(ov + "/fixed", true), "canary", "alive");
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    long gen = 1;
    int rounds = 0, bad = 0;
    auto val = [](long g) { return std::to_string(g) + ":" + pattern(100 + (size_t)(g * 977 % 9000), 'A'); };
    while (std::chrono::steady_clock::now() < end && !bad) {
        int pipefd[2];
        if (pipe(pipefd)) exit(2);
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) {
            close(pipefd[0]);
            plat::xattr_sidecar_open(index.c_str());
            for (long g = gen;; g++) {
                struct stat st;
                const bool at0 = lstat((ov + "/l0").c_str(), &st) == 0;
                const std::string link = ov + (at0 ? "/l0" : "/l1"), to = ov + (at0 ? "/l1" : "/l0");
                if (set(at(link, true), "v", val(g)) || set(at(ov + "/f"), "v", val(g))) _exit(3);
                if (write(pipefd[1], &g, sizeof g) != sizeof g) _exit(3);
                if (rename(link.c_str(), to.c_str())) _exit(3);
                plat::xattr_sidecar_renamed(link.c_str(), to.c_str());
                if (g % 50 == 0) { set(at(ov + "/f"), "tmp", pattern(5000, 't')); plat::xattr_remove(at(ov + "/f"), "tmp"); }
            }
        }
        close(pipefd[1]);
        usleep(500 + rand() % 30000);
        kill(c, SIGKILL);
        int status = 0;
        waitpid(c, &status, 0);
        long last = 0, g;
        while (read(pipefd[0], &g, sizeof g) == sizeof g) last = g;
        close(pipefd[0]);
        rounds++;
        plat::xattr_sidecar_open(index.c_str());
        struct stat st;
        const std::string link = ov + (lstat((ov + "/l0").c_str(), &st) == 0 ? "/l0" : "/l1");
        auto whole = [&](const std::string& v) { return !v.empty() && v == val(atol(v.c_str())) && atol(v.c_str()) >= last; };
        const std::string vf = value_of(ov + "/f", "v"), vl = value_of(link, "v");
        if (WIFEXITED(status)) { bad++; puts("child failed"); }
        if (value_of(ov + "/fixed", "canary") != "alive") { bad++; puts("canary gone"); }
        if (last && !whole(vf)) { bad++; printf("file value wrong after %d kills\n", rounds); }
        // the symlink's value may be lost only if the kill fell between its rename and the sidecar's record
        if (vl != "<none>" && !(vl == val(atol(vl.c_str())))) { bad++; printf("half value after %d kills\n", rounds); }
        if (vl == "<none>") {
            const std::string other = ov + (link == ov + "/l0" ? "/l1" : "/l0");
            if (symlink("x", other.c_str())) exit(2);
            if (last && !whole(value_of(other, "v"))) { bad++; printf("symlink value lost after %d kills\n", rounds); }
            unlink(other.c_str());
        }
        if (last) gen = last + 2;
    }
    printf("kill loop: %d kills, %ld generations, %d bad\n", rounds, gen, bad);
    CK(bad == 0);
}

static void threads(const std::string& dir, int seconds) {
    const std::string ov = dir + "/threads", index = ov + "/.ios-user-xattr";
    run("rm -rf '" + ov + "'; mkdir -p '" + ov + "'");
    plat::xattr_sidecar_open(index.c_str());
    make(ov + "/shared");
    std::atomic<long> ops{0}, bad{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> t;
    for (int i = 0; i < 4; i++)
        t.emplace_back([&, i] {
            const std::string l = ov + "/l" + std::to_string(i), m = ov + "/m" + std::to_string(i), f = ov + "/shared";
            const std::string name = "n" + std::to_string(i);
            if (symlink("x", l.c_str())) bad++;
            for (int g = 0; !stop; g++) {
                const std::string v = pattern((size_t)(g * 331 % 6000), (char)('a' + i));
                bad += set(at(l, true), "v", v) != 0;
                bad += set(at(f), name.c_str(), v) != 0;   // one file, four names: host and sidecar at once
                bad += value_of(l, "v") != v;
                bad += value_of(f, name.c_str()) != v;
                bad += list(at(f)).find(name) == std::string::npos;
                bad += rename(l.c_str(), m.c_str()) != 0;
                plat::xattr_sidecar_renamed(l.c_str(), m.c_str());
                bad += value_of(m, "v") != v;
                bad += rename(m.c_str(), l.c_str()) != 0;
                plat::xattr_sidecar_renamed(m.c_str(), l.c_str());
                bad += plat::xattr_remove(at(f), name.c_str()) != 0;
                ops += 8;
            }
        });
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    stop = true;
    for (auto& x : t) x.join();
    printf("threads: %ld operations, %ld bad\n", ops.load(), bad.load());
    CK(bad == 0);
}

static void many(const std::string& dir, int n) {
    const std::string ov = dir + "/many", index = ov + "/.ios-user-xattr";
    run("rm -rf '" + ov + "'; mkdir -p '" + ov + "/d'");
    plat::xattr_sidecar_open(index.c_str());
    auto now = [] { return std::chrono::steady_clock::now(); };
    auto ms = [&](std::chrono::steady_clock::time_point a) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(now() - a).count(); };
    for (int i = 0; i < n; i++)
        if (symlink("x", (ov + "/d/" + std::to_string(i)).c_str())) exit(2);
    const uint32_t a[3] = {501, 501, 0755};
    auto t = now();
    for (int i = 0; i < n; i++) plat::xattr_set(at(ov + "/d/" + std::to_string(i), true), "com.purplish.attr", a, sizeof a);
    const long set_ms = ms(t);
    t = now();
    int hit = 0;
    for (int i = 0; i < n; i++) {
        uint32_t v[3];
        hit += plat::xattr_get(at(ov + "/d/" + std::to_string(i), true), "com.purplish.attr", v, sizeof v) == sizeof v;
    }
    const long get_ms = ms(t);
    t = now();
    for (int i = 0; i < 1000; i++) { plat::xattr_sidecar_renamed((ov + "/none").c_str(), (ov + "/none2").c_str()); plat::xattr_sidecar_removed((ov + "/none").c_str()); }
    const long miss_ms = ms(t);
    t = now();
    plat::xattr_sidecar_open(index.c_str());
    const long load_ms = ms(t);
    t = now();
    if (rename((ov + "/d").c_str(), (ov + "/e").c_str())) exit(2);
    plat::xattr_sidecar_renamed((ov + "/d").c_str(), (ov + "/e").c_str());
    const long dir_ms = ms(t);
    CK(hit == n);
    CK(value_of(ov + "/e/0", "com.purplish.attr").size() == 12);
    printf("many: %d entries: set %ld ms, get %ld ms, 2000 misses %ld ms, load %ld ms, dir rename %ld ms, index %ld KB\n",
           n, set_ms, get_ms, miss_ms, load_ms, dir_ms, (long)(size_of(index) / 1024));
}
#endif

int main(int argc, char** argv) {
    if (argc < 2) { puts("usage: xattr_test DIR [kill-seconds] [thread-seconds] [entries]"); return 2; }
    const std::string dir = std::string(argv[1]) + "/xattr";
    run("rm -rf '" + dir + "'; mkdir -p '" + dir + "/c'");
    plat::xattr_sidecar_open((dir + "/c/.ios-user-xattr").c_str());
    conformance(dir + "/c");
#ifndef __APPLE__
    fflush(stdout);
    restarts(dir);
    if (argc > 2 && atoi(argv[2])) kills(dir, atoi(argv[2]));
    if (argc > 3 && atoi(argv[3])) threads(dir, atoi(argv[3]));
    if (argc > 4 && atoi(argv[4])) many(dir, atoi(argv[4]));
    fprintf(stderr, "%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
#else
    return 0;
#endif
}

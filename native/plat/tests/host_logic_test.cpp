// apprt/shared/host_*: packages, overlays, erase, switching devices, interrupted work, downloads. Everything happens
// in a new folder under $TMPDIR with made-up packages; the builder is a stand-in, so no IPSW is needed. The HTTP
// server for the downloads is in here (127.0.0.1).
//   host_logic_test [--keep]
#include <arpa/inet.h>
#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include "../../../apprt/shared/host_boot.h"
#include "../../../apprt/shared/host_jobs.h"
#include "../../../apprt/shared/jb_boot.h"
#include "../xattr.h"

using namespace purplish;
namespace fs = purplish::fsutil;

static int g_pass = 0, g_fail = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        if (c) g_pass++;                                          \
        else {                                                    \
            g_fail++;                                             \
            printf("FAIL line %d: %s\n", __LINE__, #c);           \
        }                                                         \
    } while (0)

static std::string g_base;   // the real path of this run's folder; every state folder is inside it
static std::string g_log;

static void put(const std::string& path, const std::string& data) {
    std::string err;
    fs::make_dirs(path.substr(0, path.rfind('/')), &err);
    if (!fs::write_file(path, data, &err)) {
        printf("cannot write %s: %s\n", path.c_str(), err.c_str());
        exit(1);
    }
}
static std::string get(const std::string& path) {
    std::string s;
    return fs::read_file(path, &s) ? s : "<missing>";
}

static std::string get_all(const std::string& path) {
    std::string s;
    return fs::read_file(path, &s, 256u << 20) ? s : "<missing>";
}

static Device dev(const char* id) {
    Device d;
    if (!find_device(id, &d)) {
        printf("no device %s\n", id);
        exit(1);
    }
    return d;
}

static Host host(const std::string& name) {
    const std::string dir = g_base + "/" + name;
    if (dir.compare(0, g_base.size() + 1, g_base + "/") != 0 || name.find("..") != std::string::npos) exit(1);
    Host h;
    h.state_dir = dir + "/state";
    h.ipsw_dirs = {dir + "/ipsw"};
    h.resource_dirs = {dir + "/resources"};
    h.log = [](const std::string& l) { g_log += l + "\n"; };
    h.free_space = [](const std::string&) { return (uint64_t)1 << 50; };
    return h;
}

// Stops at the nth time `point` is reached, as a kill there would.
static void stop_at(Host& h, const std::string& point, int nth = 1) {
    static int seen;
    seen = 0;
    h.stop_at = [point, nth](const char* p) { return point == p && ++seen == nth; };
}

static void put_ipsw(const Host& h, const Device& d) { put(h.ipsw_dirs[0] + "/" + d.filename, "not really an IPSW"); }

// What ipsw::build_package leaves, with a mark to tell builds apart.
static BuildFn fake(const std::string& mark = "one", const std::string& build_override = "", bool succeed = true) {
    return [=](const Host&, const Device& d, const std::string&, const std::string& pkg, const ProgressFn& progress,
               std::string* err) {
        const std::string build = build_override.empty() ? d.build : build_override;
        put(pkg + "/rootfs/sbin/launchd", mark);
        put(pkg + "/rootfs/System/Library/CoreServices/SystemVersion.plist",
            "<plist><dict><key>ProductBuildVersion</key>\n\t<string>" + build +
                "</string><key>ProductVersion</key><string>" + d.version + "</string></dict></plist>");
        put(pkg + "/DeviceTree.bin", "tree");
        put(pkg + "/overlay-base/private/var/mobile/base.txt", "from " + mark);
        put(pkg + "/overlay-base/System/Library/Frameworks/OpenGLES.framework/OpenGLES", "gl old");
        put(pkg + "/.purplish-package", "version\t4\nipsw\tfake.ipsw\nboard\t" + d.board + "\n");
        Progress p;
        p.stage = "unzip";
        p.fraction = 0.5;
        const bool go_on = progress(p);
        if (!go_on) *err = "cancelled";
        else if (!succeed) *err = "disk on fire";
        return go_on && succeed;
    };
}

static InstallResult install_fake(const Host& h, const Device& d, const std::string& mark = "one", bool rebuild = false) {
    InstallOptions o;
    o.build = fake(mark);
    o.rebuild = rebuild;
    return install(h, d, o);
}

static BootPlan boot(const Host& h, const Device& d, const BootOptions& o = {}) {
    DeviceLock lock(h, d);
    return prepare_boot(h, d, lock, o);
}

static std::string arg(const BootPlan& p, const char* name) {
    for (size_t i = 0; i + 1 < p.argv.size(); i++)
        if (p.argv[i] == name) return p.argv[i + 1];
    return "";
}
static const EnvVar* env_of(const BootPlan& p, const char* name) {
    for (const EnvVar& e : p.env)
        if (e.name == name) return &e;
    return nullptr;
}

static bool nothing_left(const Host& h, const Device& d) {
    const std::string p = h.state_dir + "/" + d.package;
    for (const char* s : {".new", ".new.building", ".old", ".gone", ".work"})
        if (fs::exists(p + s)) return false;
    return true;
}

static void test_devices() {
    const std::vector<Device> all = devices();
    CHECK(all.size() > 10);
    for (size_t i = 0; i < all.size(); i++) {
        for (size_t j = i + 1; j < all.size(); j++) {
            CHECK(all[i].package != all[j].package);
            CHECK(all[i].id != all[j].id);
        }
        Device d;
        CHECK(find_device(all[i].id, &d) && d.package == all[i].package);
        CHECK(find_device_by_ipsw("/a b/" + all[i].filename, &d) && d.filename == all[i].filename);
    }
    CHECK(dev("ios6.1.3").id == "ios6.1.3:n90ap");
    CHECK(dev("ios6.1.3").package == "ios6-ipsw");
    CHECK(dev("ios6.1.3:N41AP").package == "ios6-ipsw-n41ap");
    CHECK(!find_device("ios99", nullptr));
    CHECK(version_major(dev("ios6.1.3")) == 6);
}

static void test_build() {
    Host h = host("build");
    const Device d = dev("ios3.1.3:n45ap");
    CHECK(status(h, d).state == PackageState::Missing);
    // A file that is not there. (Without a source and without a file, install() would download from the device's URL:
    // every other call here has an IPSW file in place.)
    InstallOptions gone;
    gone.source = g_base + "/build/no such file.ipsw";
    gone.build = fake();
    CHECK(install(h, d, gone).code == InstallResult::Failed);
    put_ipsw(h, d);

    // Too little space: nothing is made.
    h.free_space = [](const std::string&) { return (uint64_t)1000000; };
    InstallResult r = install_fake(h, d);
    CHECK(r.code == InstallResult::NoSpace && r.error.find("free space") != std::string::npos);
    CHECK(status(h, d).state == PackageState::Missing && nothing_left(h, d));
    h.free_space = [](const std::string&) { return (uint64_t)1 << 50; };

    // A build that fails, and one that is cancelled, leave nothing that looks like a package.
    InstallOptions o;
    o.build = fake("x", "", false);
    r = install(h, d, o);
    CHECK(r.code == InstallResult::Failed && r.error == "disk on fire");
    CHECK(status(h, d).state == PackageState::Missing && nothing_left(h, d));
    o.build = fake();
    o.progress = [](const Progress&) { return false; };
    CHECK(install(h, d, o).code == InstallResult::Cancelled);
    CHECK(status(h, d).state == PackageState::Missing && nothing_left(h, d));
    o.progress = {};
    o.build = fake("x", "9Z999");
    r = install(h, d, o);
    CHECK(r.code == InstallResult::Failed && r.error.find("9Z999") != std::string::npos);
    CHECK(status(h, d).state == PackageState::Missing && nothing_left(h, d));

    // Killed at each point of a first build.
    for (const char* point : {"marked", "built", "stamped", "moved-new"}) {
        Host k = host(std::string("kill-") + point);
        put_ipsw(k, d);
        stop_at(k, point);
        CHECK(!install_fake(k, d).ok());
        const bool complete = !strcmp(point, "stamped") || !strcmp(point, "moved-new");
        CHECK((status(k, d).state == PackageState::Ready) == !strcmp(point, "moved-new"));
        k.stop_at = {};
        r = install_fake(k, d, "two");
        CHECK(r.code == (complete ? InstallResult::AlreadyReady : InstallResult::Ok));
        CHECK(status(k, d).state == PackageState::Ready && nothing_left(k, d));
        CHECK(get(k.state_dir + "/" + d.package + "/rootfs/sbin/launchd") == (complete ? "one" : "two"));
    }

    CHECK(install_fake(h, d).code == InstallResult::Ok);
    CHECK(status(h, d).state == PackageState::Ready);
    CHECK(install_fake(h, d).code == InstallResult::AlreadyReady);
    CHECK(stamp_value(h.state_dir + "/" + d.package, "build") == d.build);
}

static void test_rebuild() {
    const Device d = dev("ios3.1.3:n45ap");
    const char* points[] = {"built", "stamped", "moved-old", "moved-new", "moved-user-state", "carried"};
    for (const char* point : points) {
        for (int nth = 1; nth <= 2; nth++) {
            if (nth == 2 && strcmp(point, "moved-user-state") != 0) continue;
            Host h = host(std::string("rebuild-") + point + std::to_string(nth));
            put_ipsw(h, d);
            CHECK(install_fake(h, d).ok());
            const Layout l = layout(h, d);
            put(l.overlay + "/private/var/mobile/photo.jpg", "mine");
            put(l.safemode_flag, "");
            stop_at(h, point, nth);
            CHECK(!install_fake(h, d, "two", true).ok());
            h.stop_at = {};
            // The next start puts things right, whatever the step.
            {
                DeviceLock lock(h, d);
                std::string err;
                CHECK(recover(h, d, lock, &err));
            }
            const bool new_one = strcmp(point, "built") != 0;
            CHECK(status(h, d).state == PackageState::Ready && nothing_left(h, d));
            CHECK(get(l.rootfs + "/sbin/launchd") == (new_one ? "two" : "one"));
            CHECK(get(l.overlay + "/private/var/mobile/photo.jpg") == "mine");
            CHECK(fs::exists(l.safemode_flag));
        }
    }

    // Room for one package only: the old one and the phone's data stay.
    Host h = host("rebuild-space");
    put_ipsw(h, d);
    CHECK(install_fake(h, d).ok());
    const Layout l = layout(h, d);
    put(l.overlay + "/keep", "mine");
    h.free_space = [](const std::string&) { return (uint64_t)1000; };
    CHECK(install_fake(h, d, "two", true).code == InstallResult::NoSpace);
    CHECK(get(l.rootfs + "/sbin/launchd") == "one" && get(l.overlay + "/keep") == "mine");
    h.free_space = {};
    CHECK(fs::free_bytes(h.state_dir + "/not/there/yet") > 0);
    h.free_space = [](const std::string&) { return (uint64_t)1 << 50; };

    // A failed rebuild keeps the old package.
    InstallOptions o;
    o.rebuild = true;
    o.build = fake("x", "", false);
    CHECK(!install(h, d, o).ok());
    CHECK(status(h, d).state == PackageState::Ready && get(l.overlay + "/keep") == "mine" && nothing_left(h, d));

    // User data of another build is never carried, never deleted.
    put(l.rootfs + "/System/Library/CoreServices/SystemVersion.plist",
        "<key>ProductBuildVersion</key><string>7A000</string>");
    const InstallResult r = install_fake(h, d, "two");
    CHECK(r.code == InstallResult::Failed && r.error.find("7A000") != std::string::npos);
    CHECK(get(l.overlay + "/keep") == "mine");

    // Folders with our reserved names that we did not make are left alone.
    Host n = host("not-ours");
    put_ipsw(n, d);
    put(n.state_dir + "/" + d.package + ".old/precious", "x");
    CHECK(install_fake(n, d).code == InstallResult::Failed);
    std::string err;
    CHECK(erase_device(n, d, &err) == Erase::Nothing);
    CHECK(get(n.state_dir + "/" + d.package + ".old/precious") == "x");
    // Nor is a folder in the package's place that has no stamp.
    Host m = host("unstamped");
    put_ipsw(m, d);
    put(m.state_dir + "/" + d.package + "/rootfs/sbin/launchd", "someone's");
    CHECK(install_fake(m, d).code == InstallResult::Failed);
    CHECK(get(m.state_dir + "/" + d.package + "/rootfs/sbin/launchd") == "someone's");
    CHECK(status(m, d).state == PackageState::Incomplete);
    CHECK(!boot(m, d).ok);
}

static void test_boot() {
    Host h = host("boot");
    const Device d = dev("ios3.1.3:n45ap");
    put_ipsw(h, d);
    CHECK(!boot(h, d).ok);
    CHECK(install_fake(h, d).ok());
    const Layout l = layout(h, d);

    // Things in overlay-base that the copy has to keep.
    const std::string outside = g_base + "/boot/outside";
    put(outside + "/victim.pid", "1");
    put(outside + "/OpenGLES.framework/OpenGLES", "elsewhere");
    CHECK(symlink(outside.c_str(), (l.overlay_base + "/private/var/away").c_str()) == 0);
    put(l.overlay_base + "/private/var/run/daemon.pid", "42");
    put(l.overlay_base + "/private/var/mobile/note.pid", "not in run");
    put(l.overlay_base + "/private/var/mobile/ro", "read only");
    chmod((l.overlay_base + "/private/var/mobile/ro").c_str(), 0400);
    const std::string base_txt = l.overlay_base + "/private/var/mobile/base.txt";
    const plat::XattrTarget t{base_txt.c_str(), -1, false};
    const bool xattrs = plat::xattr_set(t, "org.purplish.test", "v\0w", 3) == 0;
    if (!xattrs) printf("note: no extended attributes here; their copy is not checked\n");
    {
        char cwd[4096];
        CHECK(getcwd(cwd, sizeof cwd) != nullptr);
        CHECK(chdir((l.overlay_base + "/private/var").c_str()) == 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        strcpy(a.sun_path, "sock");
        const int s = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(bind(s, (sockaddr*)&a, sizeof a) == 0);
        close(s);
        CHECK(chdir(cwd) == 0);
    }

    // A copy cut off half way is not the phone's overlay.
    stop_at(h, "overlay-copied");
    CHECK(!boot(h, d).ok && !fs::exists(l.overlay));
    h.stop_at = {};

    BootPlan p = boot(h, d);
    CHECK(p.ok && p.new_install);
    CHECK(p.argv.size() > 2 && p.argv.front() == "ios-user" && p.argv.back() == "/sbin/launchd");
    CHECK(arg(p, "--root") == l.rootfs && arg(p, "--overlay") == l.overlay && arg(p, "--devicetree") == l.devicetree);
    CHECK(arg(p, "--profile") == "ios3.1.3:n45ap" && arg(p, "--on-reboot") == "warm");
    CHECK(arg(p, "--net") == "on" && arg(p, "--gl") == "on");
    CHECK(get(l.overlay + "/private/var/mobile/base.txt") == "from one");
    CHECK(get(l.overlay + "/private/var/mobile/ro") == "read only");
    struct stat st;
    CHECK(stat((l.overlay + "/private/var/mobile/ro").c_str(), &st) == 0 && (st.st_mode & 0777) == 0400);
    CHECK(lstat((l.overlay + "/private/var/away").c_str(), &st) == 0 && S_ISLNK(st.st_mode));
    if (xattrs) {
        const std::string copy = l.overlay + "/private/var/mobile/base.txt";
        char v[8];
        CHECK(plat::xattr_get({copy.c_str(), -1, false}, "org.purplish.test", v, sizeof v) == 3 && !memcmp(v, "v\0w", 3));
    }
    CHECK(!fs::exists(l.overlay + "/private/var/sock"));
    CHECK(!fs::exists(l.overlay + "/private/var/run/daemon.pid"));
    CHECK(fs::exists(l.overlay + "/private/var/mobile/note.pid"));
    CHECK(fs::exists(outside + "/victim.pid"));
    const EnvVar* e = env_of(p, "IOSUSER_JIT_PCACHE");
    CHECK(e && !e->set);
    CHECK(env_of(p, "PURPLISH_APPTAPP_DIR"));
    CHECK(!boot(h, d).new_install);

    // A newer GL override reaches the overlay; a guest's link in its place is not followed.
    put(h.resource_dirs[0] + "/OpenGLES.guest", "gl new!");
    const std::string gl = "/System/Library/Frameworks/OpenGLES.framework/OpenGLES";
    CHECK(boot(h, d).ok);
    CHECK(get(l.overlay + gl) == "gl new!" && get(l.overlay_base + gl) == "gl new!");
    std::string err;
    CHECK(fs::remove_tree(l.overlay + "/System/Library/Frameworks", &err));
    CHECK(symlink(outside.c_str(), (l.overlay + "/System/Library/Frameworks").c_str()) == 0);
    CHECK(boot(h, d).ok);
    CHECK(get(outside + "/OpenGLES.framework/OpenGLES") == "elsewhere");
    CHECK(fs::remove_tree(l.overlay + "/System/Library/Frameworks", &err) && fs::exists(outside + "/victim.pid"));
    CHECK(boot(h, d).ok && get(l.overlay + gl) == "gl new!");   // restored, as after half an erase

    // Settings: the device's own over the global ones, the caller's environment over both.
    CHECK(set_setting(h, nullptr, "PURPLISH_GL", "off", &err) && set_setting(h, nullptr, "PURPLISH_PERF", "1", &err));
    CHECK(arg(boot(h, d), "--gl") == "off");
    CHECK(set_setting(h, &d, "PURPLISH_GL", "on", &err) && set_setting(h, &d, "PURPLISH_PCACHE", "1", &err));
    p = boot(h, d);
    CHECK(arg(p, "--gl") == "on" && env_of(p, "PURPLISH_PERF"));
    e = env_of(p, "IOSUSER_JIT_PCACHE");
    CHECK(e && e->set && e->value == l.pcache);
    BootOptions o;
    o.env = {{"PURPLISH_GL", "off"}, {"IOSUSER_JIT_PCACHE", "/mine"}};
    o.png_dir = g_base + "/boot/png shots";
    o.png_every = 2;
    o.extra_args = {"--verbose"};
    p = boot(h, d, o);
    CHECK(arg(p, "--gl") == "off" && env_of(p, "IOSUSER_JIT_PCACHE")->value == "/mine");
    CHECK(arg(p, "--png-dir") == o.png_dir && p.argv[p.argv.size() - 2] == "--verbose");
    CHECK(set_setting(h, &d, "PURPLISH_GL", "", &err) && arg(boot(h, d), "--gl") == "off");
    CHECK(!set_setting(h, &d, "A=B", "x", &err) && !set_setting(h, &d, "A", "x\ny", &err));

    // Safe mode and jailbreak use the apps' flag files.
    CHECK(request_safe_mode(h, d, &err) && fs::exists(l.safemode_flag) && status(h, d).safe_mode_queued);
    CHECK(boot(h, d).ok && !fs::exists(l.safemode_flag));
    CHECK(!request_jailbreak(h, dev("ios1.1:n45ap"), "", {}, &err) && err.find("1.1") != std::string::npos);
    put(l.jailbreak_flag, "");
    CHECK(status(h, d).jailbreak == JailbreakState::Queued);
    CHECK(cancel_jailbreak(h, d, &err) && status(h, d).jailbreak == JailbreakState::None);

    // A ready-made package is used and never written into.
    Host x = host("external");
    const std::string pkg = l.package;
    const std::string before = get(pkg + "/.purplish-package");
    put(x.resource_dirs[0] + "/OpenGLES", "gl of x");
    BootOptions ext;
    ext.external = pkg;
    p = boot(x, d, ext);
    CHECK(p.ok && arg(p, "--root") == l.rootfs && arg(p, "--overlay").rfind(x.state_dir + "/external/", 0) == 0);
    CHECK(get(l.overlay_base + gl) == "gl new!" && get(pkg + "/.purplish-package") == before);
    CHECK(get(arg(p, "--overlay") + gl) == "gl of x");
}

static void test_erase_and_switch() {
    Host h = host("switch");
    const Device a = dev("ios3.1.3:n45ap"), b = dev("ios6.1.3:n90ap"), c = dev("ios6.1.3:n41ap");
    for (const Device& d : {a, b, c}) put_ipsw(h, d);
    std::string err;
    CHECK(selected_device(h).id == b.id);
    CHECK(select_device(h, a, &err) && selected_device(h).id == a.id);
    CHECK(install_fake(h, a, "A").ok() && boot(h, a).ok);
    put(layout(h, a).overlay + "/private/var/mobile/a.txt", "A's");
    CHECK(set_setting(h, &a, "MINE", "a", &err));

    CHECK(select_device(h, b, &err) && install_fake(h, b, "B").ok() && boot(h, b).ok);
    put(layout(h, b).overlay + "/private/var/mobile/b.txt", "B's");
    CHECK(select_device(h, a, &err) && boot(h, a).ok);
    CHECK(get(layout(h, a).overlay + "/private/var/mobile/a.txt") == "A's");
    CHECK(!fs::find_value(settings(h, &b), "MINE") && *fs::find_value(settings(h, &a), "MINE") == "a");
    CHECK(install_fake(h, c, "C").ok() && boot(h, c).ok);

    // Erase iPhone: data goes, the package stays, the next start is a new install.
    CHECK(erase_user_data(h, a, &err) == Erase::Done);
    CHECK(!fs::exists(layout(h, a).overlay) && status(h, a).state == PackageState::Ready);
    CHECK(get(layout(h, b).overlay + "/private/var/mobile/b.txt") == "B's");
    CHECK(erase_user_data(h, a, &err) == Erase::Nothing);
    BootPlan p = boot(h, a);
    CHECK(p.ok && p.new_install && !fs::exists(layout(h, a).overlay + "/private/var/mobile/a.txt"));

    // While it runs: erase waits for the next start, the device cannot be removed or rebuilt.
    put(layout(h, a).overlay + "/private/var/mobile/a.txt", "again");
    {
        DeviceLock running(h, a);
        CHECK(running.held());
        CHECK(status(h, a).busy && !status(h, b).busy);
        CHECK(erase_user_data(h, a, &err) == Erase::Queued && status(h, a).erase_queued);
        CHECK(erase_device(h, a, &err) == Erase::Refused && err.find("in use") != std::string::npos);
        CHECK(install_fake(h, a, "A2", true).code == InstallResult::Busy);
        CHECK(fs::exists(layout(h, a).overlay + "/private/var/mobile/a.txt"));
    }
    p = boot(h, a);
    CHECK(p.ok && p.new_install && !status(h, a).erase_queued);
    CHECK(!fs::exists(layout(h, a).overlay + "/private/var/mobile/a.txt"));

    // Killed in the middle of erasing the data.
    put(layout(h, a).overlay + "/private/var/mobile/a.txt", "third");
    stop_at(h, "erase-renamed");
    CHECK(erase_user_data(h, a, &err) != Erase::Done);
    h.stop_at = {};
    p = boot(h, a);
    CHECK(p.ok && p.new_install && !fs::exists(layout(h, a).overlay + ".gone"));
    CHECK(!fs::exists(layout(h, a).overlay + "/private/var/mobile/a.txt"));

    // Erase Device: only that one. A link inside points at another device; a read-only folder is in the way.
    const std::string bpkg = h.state_dir + "/" + b.package;
    CHECK(symlink(bpkg.c_str(), (layout(h, a).overlay + "/to-b").c_str()) == 0);
    CHECK(symlink(bpkg.c_str(), (layout(h, a).package + "/rootfs/to-b").c_str()) == 0);
    put(layout(h, a).overlay + "/locked/f", "x");
    chmod((layout(h, a).overlay + "/locked").c_str(), 0500);
    CHECK(erase_device(h, a, &err) == Erase::Done);
    CHECK(status(h, a).state == PackageState::Missing && nothing_left(h, a));
    CHECK(status(h, b).state == PackageState::Ready && get(bpkg + "/rootfs/sbin/launchd") == "B");
    CHECK(get(layout(h, b).overlay + "/private/var/mobile/b.txt") == "B's");
    CHECK(status(h, c).state == PackageState::Ready);
    CHECK(*fs::find_value(settings(h, &a), "MINE") == "a");
    CHECK(erase_device(h, a, &err) == Erase::Nothing);

    // Killed in the middle of removing a device.
    stop_at(h, "erase-renamed");
    CHECK(erase_device(h, c, &err) == Erase::Refused);
    CHECK(status(h, c).state == PackageState::Missing);
    h.stop_at = {};
    CHECK(install_fake(h, c, "C again").ok() && nothing_left(h, c));
    CHECK(get(layout(h, c).rootfs + "/sbin/launchd") == "C again");

    // Refused: a link as the package, a folder without a stamp, another board's package.
    const std::string apkg = h.state_dir + "/" + a.package;
    CHECK(symlink(bpkg.c_str(), apkg.c_str()) == 0);
    CHECK(erase_device(h, a, &err) == Erase::Refused && erase_user_data(h, a, &err) == Erase::Refused);
    CHECK(status(h, a).state == PackageState::Incomplete && !boot(h, a).ok);
    CHECK(!install_fake(h, a).ok());
    CHECK(fs::exists(bpkg + "/rootfs/sbin/launchd") && fs::exists(layout(h, b).overlay));
    CHECK(unlink(apkg.c_str()) == 0);
    put(apkg + "/holiday.txt", "not a package");
    CHECK(erase_device(h, a, &err) == Erase::Refused && erase_user_data(h, a, &err) == Erase::Refused);
    put(apkg + "/.purplish-package", "version\t4\nboard\tn41ap\n");
    CHECK(erase_device(h, a, &err) == Erase::Refused && get(apkg + "/holiday.txt") == "not a package");

    // A half downloaded IPSW goes with its device, and only with it.
    put(h.state_dir + "/downloads/" + b.filename + ".part", "12345");
    put(h.state_dir + "/downloads/" + c.filename + ".part", "1");
    CHECK(status(h, b).partial_download == 5);
    CHECK(erase_device(h, b, &err) == Erase::Done);
    CHECK(!fs::exists(h.state_dir + "/downloads/" + b.filename + ".part"));
    CHECK(fs::exists(h.state_dir + "/downloads/" + c.filename + ".part") && status(h, c).state == PackageState::Ready);
}

// Stand-ins for the bootstrap and Installer archives: a ustar tar.gz and a zip with stored entries.
struct Item {
    std::string name, data;
    int mode = 0644;
};
static bool has(const BootPlan& p, const char* a) {
    for (const std::string& s : p.argv)
        if (s == a) return true;
    return false;
}

// `purplish plan` and what `boot` does before it: the installer, never building, the lock, a package's own device.
static void test_plan() {
    Host h = host("plan");
    const Device d = dev("ios3.1.3:n45ap");
    const Layout l = layout(h, d);
    const char* const flag = "--installer-if-possible";
    put_ipsw(h, d);   // install() downloads Apple's where there is none

    // Never building: a missing package is an error that says what to run, and nothing is made of it.
    BootOptions never;
    never.no_build = true;
    CHECK(needs_build(h, d, BootOptions{}, false) && !needs_build(h, d, never, false) && !needs_build(h, d, never, true));
    BootPlan p = boot(h, d, never);
    CHECK(!p.ok && p.error.find("there is no package") != std::string::npos &&
          p.error.find("purplish build " + d.id) != std::string::npos);
    CHECK(!fs::exists(l.package) && !fs::exists(l.overlay));
    put(l.package + "/rootfs/sbin/launchd", "half a package");
    p = boot(h, d, never);
    CHECK(!p.ok && p.error.find("is not a package") != std::string::npos && !fs::exists(l.overlay));
    std::string err;
    CHECK(fs::remove_tree(l.package, &err));

    CHECK(install_fake(h, d).ok());
    CHECK(!needs_build(h, d, BootOptions{}, false) && needs_build(h, d, BootOptions{}, true));
    // A rebuild cut off between its two renames: the lock holder's recover() finishes it, nothing is built.
    stop_at(h, "moved-old");
    CHECK(!install_fake(h, d, "two", true).ok() && !fs::exists(l.package));
    h.stop_at = {};
    p = boot(h, d, never);
    CHECK(p.ok && get(l.rootfs + "/sbin/launchd") == "two");

    // The installer: asked for where the guest helpers are, and before the caller's arguments.
    const std::string guest = g_base + "/plan/guest";
    BootOptions o;
    o.env = {{"PURPLISH_GUEST_DIR", guest}};
    o.extra_args = {"--installer"};
    g_log.clear();
    p = boot(h, d, o);
    CHECK(p.ok && !has(p, flag) && g_log.find("no guest helpers") != std::string::npos);
    put(guest + "/appinstalld.guest", "x");
    put(guest + "/syslogd-wrap.guest", "x");
    p = boot(h, d, o);
    CHECK(p.ok && has(p, flag) && p.argv[p.argv.size() - 3] == flag);
    o.env = {{"PURPLISH_GUEST_PREBUILT", g_base + "/plan"}};
    CHECK(has(boot(h, d, o), flag));
    o.installer = false;
    CHECK(!has(boot(h, d, o), flag));
    CHECK(p.device == d.id && p.overlay == l.overlay && p.lock == h.state_dir + "/" + d.package + ".lock");

    // The lock: while somebody holds it a plan fails and touches nothing.
    {
        DeviceLock first(h, d);
        CHECK(first.held() && first.path() == p.lock);
        CHECK(fs::remove_tree(l.overlay, &err));
        const BootPlan busy = boot(h, d);
        CHECK(!busy.ok && busy.error.find("in use") != std::string::npos && !fs::exists(l.overlay));
    }
    // Two processes that start at once, each keeping the lock as `plan --hold-lock` does: one plans, one is told.
    for (int round = 0; round < 3; round++) {
        int go[2];
        CHECK(pipe(go) == 0);
        pid_t child[2];
        for (pid_t& c : child) {
            c = fork();
            if (c != 0) continue;
            close(go[1]);
            char byte;
            if (read(go[0], &byte, 1) != 0) _exit(9);   // both wake when the parent closes the pipe
            DeviceLock mine(h, d);
            const BootPlan q = prepare_boot(h, d, mine, {});
            if (!q.ok) _exit(q.error.find("in use") != std::string::npos ? 3 : 4);
            usleep(700000);
            _exit(0);
        }
        close(go[0]);
        close(go[1]);
        int code[2] = {-1, -1};
        for (int i = 0; i < 2; i++) {
            int status = 0;
            if (child[i] > 0 && waitpid(child[i], &status, 0) == child[i] && WIFEXITED(status)) code[i] = WEXITSTATUS(status);
        }
        CHECK((code[0] == 0 && code[1] == 3) || (code[0] == 3 && code[1] == 0));
    }

    // A package says which device it is for: the board in its stamp, the build in its rootfs.
    Device of;
    std::string why;
    CHECK(device_of_package(l.package, &of, &why) && of.id == d.id);
    put(l.package + "/.purplish-package", "version\t4\nipsw\tipod.ipsw\n");
    CHECK(!device_of_package(l.package, &of, &why) && why.find("names no board") != std::string::npos);
    put(l.package + "/.purplish-package", "version\t4\nboard\tN45AP\n");
    CHECK(device_of_package(l.package, &of, &why) && of.id == d.id);
    put(l.rootfs + "/System/Library/CoreServices/SystemVersion.plist", "<key>ProductBuildVersion</key><string>9Z999</string>");
    CHECK(!device_of_package(l.package, &of, &why) && why.find("9Z999") != std::string::npos);
    CHECK(!device_of_package(g_base + "/plan/none", &of, &why) && why.find("no such folder") != std::string::npos);
    bool unique = true;   // board and build name one row, or the above would be a guess
    const std::vector<Device> all = devices();
    for (size_t i = 0; i < all.size(); i++)
        for (size_t j = i + 1; j < all.size(); j++)
            if (all[i].board == all[j].board && all[i].build == all[j].build) unique = false;
    CHECK(unique);

    // The JSON `plan` prints.
    BootPlan j;
    j.ok = true;
    j.device = "ios6.1.4:n41ap";
    j.argv = {"ios-user", "--overlay", "/a \"b\"\\c\nd\x01 é"};
    j.env = {{"A", "1", true}, {"B", "", false}};
    j.overlay = "/o";
    j.lock = "/l";
    CHECK(plan_json(j, {"one"}) ==
          "{\"ok\":true,\"error\":\"\",\"device\":\"ios6.1.4:n41ap\",\"argv\":[\"ios-user\",\"--overlay\","
          "\"/a \\\"b\\\"\\\\c\\nd\\u0001 é\"],\"env\":{\"A\":\"1\",\"B\":null},\"overlay\":\"/o\",\"lock\":\"/l\","
          "\"new_install\":false,\"jailbreak_error\":\"\",\"log\":[\"one\"]}");
}

static void write_targz(const std::string& path, const std::vector<Item>& items) {
    gzFile g = gzopen(path.c_str(), "wb");
    if (!g) exit(1);
    for (const Item& it : items) {
        char h[512] = {};
        const bool dir = it.name.back() == '/';
        snprintf(h, 100, "%s", it.name.c_str());
        snprintf(h + 100, 8, "%07o", it.mode);
        snprintf(h + 108, 8, "%07o", 0);
        snprintf(h + 116, 8, "%07o", 0);
        snprintf(h + 124, 12, "%011o", (unsigned)it.data.size());
        snprintf(h + 136, 12, "%011o", 0);
        h[156] = dir ? '5' : '0';
        memcpy(h + 257, "ustar", 6);
        memcpy(h + 263, "00", 2);
        memset(h + 148, ' ', 8);
        unsigned sum = 0;
        for (int i = 0; i < 512; i++) sum += (unsigned char)h[i];
        snprintf(h + 148, 8, "%06o", sum);
        gzwrite(g, h, 512);
        std::string body = it.data;
        body.resize((body.size() + 511) / 512 * 512);
        if (!body.empty()) gzwrite(g, body.data(), (unsigned)body.size());
    }
    const char end[1024] = {};
    gzwrite(g, end, sizeof end);
    gzclose(g);
}
static void write_zip(const std::string& path, const std::vector<Item>& items) {
    std::string out, dir;
    auto le = [](std::string& s, uint32_t v, int n) {
        for (int i = 0; i < n; i++) s.push_back((char)(v >> (8 * i)));
    };
    for (const Item& it : items) {
        const uint32_t at = (uint32_t)out.size(), size = (uint32_t)it.data.size();
        const uint32_t crc = (uint32_t)crc32(0, (const Bytef*)it.data.data(), size);
        auto common = [&](std::string& s) {
            le(s, 20, 2), le(s, 0, 2), le(s, 0, 2), le(s, 0, 4), le(s, crc, 4), le(s, size, 4), le(s, size, 4);
            le(s, (uint32_t)it.name.size(), 2), le(s, 0, 2);
        };
        le(out, 0x04034b50, 4), common(out), out += it.name + it.data;
        le(dir, 0x02014b50, 4), le(dir, 20, 2), common(dir);
        le(dir, 0, 2), le(dir, 0, 2), le(dir, 0, 2), le(dir, 0, 4), le(dir, at, 4), dir += it.name;
    }
    const uint32_t at = (uint32_t)out.size();
    out += dir;
    le(out, 0x06054b50, 4), le(out, 0, 4), le(out, (uint32_t)items.size(), 2), le(out, (uint32_t)items.size(), 2);
    le(out, (uint32_t)dir.size(), 4), le(out, at, 4), le(out, 0, 2);
    put(path, out);
}

static void test_jailbreak() {
    Host h = host("jailbreak");
    std::string err;
    CHECK(fs::make_dirs(h.state_dir + "/apptapp", &err));
    const std::string tarball = h.state_dir + "/cydia-bootstrap.tar.gz";
    write_targz(tarball, {{"Applications/", "", 0755},
                          {"Applications/Cydia.app/", "", 0755},
                          {"Applications/Cydia.app/Info.plist", "stand-in"},
                          {"usr/", "", 0755},
                          {"usr/bin/", "", 0755},
                          {"usr/bin/standin", "#!", 04755}});
    write_zip(h.state_dir + "/apptapp/Installer-2.63.zip",
              {{"Installer.app/", ""}, {"Installer.app/Info.plist", "stand-in"}});

    for (const char* id : {"ios6.1.3:n90ap", "ios9.3.5:n41ap", "ios1.0:m68ap"}) {
        const Device d = dev(id);
        put_ipsw(h, d);
        CHECK(install_fake(h, d).ok());
        const Layout l = layout(h, d);
        put(l.rootfs + "/usr/sbin/syslogd", "real syslogd");
        put(h.resource_dirs[0] + "/syslogd-wrap", "wrapper");
        put(h.resource_dirs[0] + "/uicache", "our uicache");
        CHECK(boot(h, d).ok && status(h, d).jailbreak == JailbreakState::None);
        put(l.jailbreak_flag, "");
        const BootPlan p = boot(h, d);
        const bool one = version_major(d) == 1, nine = version_major(d) == 9;
        CHECK(p.ok && p.jailbreak_error.empty() && !fs::exists(l.jailbreak_flag));
        CHECK(status(h, d).jailbreak == JailbreakState::Installed);
        CHECK(fs::exists(l.overlay + (one ? "/Applications/Installer.app/Info.plist" : "/Applications/Cydia.app/Info.plist")));
        CHECK((get(l.overlay + "/usr/sbin/syslogd") == "wrapper") == nine);
        CHECK(!nine || (get(l.overlay + "/usr/sbin/syslogd.real") == "real syslogd" && get(l.overlay + "/usr/bin/uicache") == "our uicache"));
        CHECK(boot(h, d).ok && status(h, d).jailbreak == JailbreakState::Installed);
        // Off again only by erasing the data.
        CHECK(erase_user_data(h, d, &err) == Erase::Done && status(h, d).jailbreak == JailbreakState::None);
    }

    // The step by itself, with no host state: a missing or broken archive is an error and the flag is the caller's.
    jb::Files f;
    f.rootfs = layout(h, dev("ios6.1.3:n90ap")).rootfs;
    f.overlay = g_base + "/jailbreak/bare overlay";
    f.bootstrap = tarball;
    f.install = true;
    CHECK(fs::make_dirs(f.overlay, &err));
    jb::Outcome r = jb::apply(f);
    CHECK(r.ok && r.files > 0 && !r.boot_job && get(f.overlay + "/Applications/Cydia.app/Info.plist") == "stand-in");
    f.bootstrap = g_base + "/jailbreak/none.tar.gz";
    r = jb::apply(f);
    CHECK(!r.ok && !r.error.empty());
    f.install = false;
    CHECK(jb::apply(f).ok);

    // A file that is not the bootstrap is not accepted as a download, and nothing is queued. (Never without a source:
    // that is the real URL.)
    const Device d = dev("ios6.1.3:n90ap");
    Host x = host("jailbreak-request");
    put_ipsw(x, d);
    CHECK(install_fake(x, d).ok());
    CHECK(!request_jailbreak(x, d, tarball, {}, &err) && !err.empty() && !fs::exists(layout(x, d).jailbreak_flag));
}

// --- a small HTTP server with Range, one request a connection -------------------------------------------------------

struct Server {
    std::string body, etag = "\"1\"";
    std::atomic<long> cut_after{-1};   // close after this many bytes of the body, once
    std::atomic<bool> ranges{true};
    std::atomic<bool> busy_once{false};   // answer one request past the start with 503
    std::atomic<bool> retag_after_probe{false};   // another file (another tag) once the probe is answered
    std::atomic<int> requests{0};
    std::atomic<long> resumed_from{-1};   // the first byte of the last request that did not start at 0
    std::atomic<long> stall_after{-1};    // send this much of the body, once, then nothing until the client goes
    std::atomic<bool> missing{false};     // 404 for everything
    int fd = -1, port = 0;
    std::thread thread;

    void start() {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof a;
        if (bind(fd, (sockaddr*)&a, sizeof a) || listen(fd, 8) || getsockname(fd, (sockaddr*)&a, &n)) exit(1);
        port = ntohs(a.sin_port);
        thread = std::thread([this] {
            for (;;) {
                const int c = accept(fd, nullptr, nullptr);
                if (c < 0) return;
                serve(c);
                close(c);
            }
        });
    }
    void stop() {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        thread.join();
    }
    static bool send_all(int c, const char* p, size_t n) {
        while (n) {
            const ssize_t w = send(c, p, n, 0);
            if (w <= 0) return false;
            p += w;
            n -= (size_t)w;
        }
        return true;
    }
    void serve(int c) {
        std::string rq;
        char buf[2048];
        while (rq.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = recv(c, buf, sizeof buf, 0);
            if (n <= 0 || rq.size() > 16384) return;
            rq.append(buf, (size_t)n);
        }
        requests++;
        if (missing) {
            const std::string no = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(c, no.data(), no.size());
            return;
        }
        long long from = 0, to = (long long)body.size() - 1;
        const size_t r = rq.find("Range: bytes=");
        const bool ranged = ranges && r != std::string::npos;
        if (ranged) {
            char* end = nullptr;
            from = strtoll(rq.c_str() + r + 13, &end, 10);
            if (*end == '-' && end[1] >= '0' && end[1] <= '9') to = strtoll(end + 1, nullptr, 10);
            if (from > 0 && resumed_from < 0) resumed_from = (long)from;
        }
        if (from > 0 && busy_once.exchange(false)) {
            const std::string no = "HTTP/1.1 503 Busy\r\nContent-Length: 9\r\nConnection: close\r\n\r\ntry later";
            send_all(c, no.data(), no.size());
            return;
        }
        if (to >= (long long)body.size()) to = (long long)body.size() - 1;
        const long long len = to - from + 1;
        std::string head = ranged ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(from) + "-" +
                                        std::to_string(to) + "/" + std::to_string(body.size()) + "\r\n"
                                  : "HTTP/1.1 200 OK\r\n";
        head += "ETag: " + etag + "\r\nContent-Length: " + std::to_string(len) + "\r\nConnection: close\r\n\r\n";
        if (from == 0 && to == 0 && retag_after_probe.exchange(false)) etag = "\"3\"";
        if (!send_all(c, head.data(), head.size())) return;
        long long n = len;
        const long cut = cut_after;
        if (cut >= 0 && n > cut) {
            n = cut;
            cut_after = -1;
        }
        const long stall = stall_after;
        if (stall >= 0 && n > stall) {
            stall_after = -1;
            send_all(c, body.data() + from, (size_t)stall);
            while (recv(c, buf, sizeof buf, 0) > 0) {}
            return;
        }
        send_all(c, body.data() + from, (size_t)n);
    }
    std::string url(const std::string& name) const { return "http://127.0.0.1:" + std::to_string(port) + "/" + name; }
};

static void test_download() {
    Host h = host("download");
    const std::string dir = g_base + "/download/files";
    std::string err;
    CHECK(fs::make_dirs(dir, &err));
    Server s;
    for (size_t i = 0; i < 3500000; i++) s.body.push_back((char)(i * 31 + (i >> 11)));
    s.start();
    const std::string dest = dir + "/file.ipsw", part = dest + ".part";

    CHECK(download(s.url("file.ipsw"), dest, s.body.size(), {}, &err));
    CHECK(err.empty() && !fs::exists(part) && !fs::exists(part + ".info"));
    std::string got;
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());
    CHECK(!download(s.url("file.ipsw"), dest, 1234, {}, &err) && !fs::exists(dest));

    // Cancelled half way, then carried on from where it stopped.
    int calls = 0;
    const ProgressFn half = [&](const Progress& p) {
        calls++;
        return p.done < s.body.size() / 2;
    };
    CHECK(!download(s.url("file.ipsw"), dest, 0, half, &err) && err == "cancelled" && calls > 0);
    const uint64_t have = fs::file_size(part);
    CHECK(have > 0 && have < s.body.size() && !fs::exists(dest));
    s.resumed_from = -1;
    CHECK(download(s.url("file.ipsw"), dest, 0, {}, &err));
    CHECK(s.resumed_from == (long)have);
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());

    // The connection drops: the same call carries on.
    s.cut_after = 700000;
    s.resumed_from = -1;
    CHECK(download(s.url("file.ipsw"), dest, 0, {}, &err));
    CHECK(s.resumed_from > 0 && fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());

    // An HTTP error while carrying on: its body must not end up in the file. Then a ranged reply is cut too.
    CHECK(!download(s.url("file.ipsw"), dest, 0, half, &err));
    s.busy_once = true;
    CHECK(download(s.url("file.ipsw"), dest, 0, {}, &err));
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());
    CHECK(!download(s.url("file.ipsw"), dest, 0, half, &err));
    s.cut_after = 300000;
    CHECK(download(s.url("file.ipsw"), dest, 0, {}, &err));
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());

    // The file on the server changed between two runs: start again, no mixture.
    CHECK(!download(s.url("file.ipsw"), dest, 0, half, &err) && fs::file_size(part) > 0);
    s.etag = "\"2\"";
    for (char& c : s.body) c ^= 0x5a;
#ifdef __APPLE__
    unlink(part.c_str());   // ipsw's reader gives no tag: there only the URL and the size are compared
#endif
    s.resumed_from = -1;
    CHECK(download(s.url("file.ipsw"), dest, 0, {}, &err));
#ifndef __APPLE__
    CHECK(s.resumed_from == -1);
#endif
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());

#ifndef __APPLE__
    // The file changes between the probe and the transfer: one try, not the whole file again and again.
    s.retag_after_probe = true;
    s.requests = 0;
    CHECK(!download(s.url("file.ipsw"), dest, 0, {}, &err) && err.find("changed") != std::string::npos);
    CHECK(s.requests == 2 && !fs::exists(part) && !fs::exists(dest));
    CHECK(download(s.url("file.ipsw"), dest, 0, {}, &err));
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());

    // A server without ranges: the whole file, or nothing.
    s.ranges = false;
    CHECK(download(s.url("file.ipsw"), dest, s.body.size(), {}, &err));
    CHECK(fs::read_file(dest, &got, 8 << 20) && got == s.body);
    unlink(dest.c_str());
    s.ranges = true;
#endif

    // Through install(): downloaded, built, and the download dropped (or kept).
    const Device d = dev("ios3.1.3:n45ap");
    InstallOptions o;
    o.source = s.url(d.filename);
    o.build = fake("web");
    double last = 0;
    bool forward = true;
    o.progress = [&](const Progress& p) {
        forward = forward && p.fraction >= last - 0.001 && p.fraction <= 1.0001;
        last = p.fraction;
        return true;
    };
    InstallResult r = install(h, d, o);
    CHECK(r.ok() && forward && last > 0.5);
    CHECK(status(h, d).state == PackageState::Ready && !fs::exists(h.state_dir + "/downloads/" + d.filename));
    o.rebuild = true;
    o.keep_download = true;
    o.progress = {};
    CHECK(install(h, d, o).ok() && fs::file_size(h.state_dir + "/downloads/" + d.filename) == s.body.size());
    // Killed after the download, before the build: the next run finds the file, builds and drops it.
    {
        Host k = host("download-killed");
        InstallOptions w;
        w.source = s.url(d.filename);
        w.build = fake("web");
        stop_at(k, "marked");
        CHECK(!install(k, d, w).ok());
        k.stop_at = {};
        const std::string cached = k.state_dir + "/downloads/" + d.filename;
        CHECK(find_ipsw(k, d) == cached);
        if (find_ipsw(k, d) == cached) {   // never without it: install() would go to the device's URL
            w.source.clear();
            CHECK(install(k, d, w).ok() && !fs::exists(cached) && nothing_left(k, d));
        }
    }
    s.stop();
    // Nobody there any more: an error, and the package still stands.
    o.source = s.url("gone");
    unlink((h.state_dir + "/downloads/" + d.filename).c_str());
    r = install(h, d, o);
    CHECK(r.code == InstallResult::Failed && !r.error.empty());
    CHECK(status(h, d).state == PackageState::Ready);
}

// ---- jobs (host_jobs): a picked file or a download to a built package ----

// A made-up IPSW: what identify reads of one, and enough bytes to stop a download or a copy half way.
static std::string fake_ipsw(const std::string& path, const Device& d, const std::string& build_no = "", size_t filler = 3000000) {
    const std::string plist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
        "<key>DeviceMap</key><array><dict><key>BoardConfig</key><string>" + d.board + "</string></dict></array>"
        "<key>ProductBuildVersion</key><string>" + (build_no.empty() ? d.build : build_no) + "</string>"
        "<key>ProductType</key><string>" + d.product + "</string>"
        "<key>ProductVersion</key><string>" + d.version + "</string></dict></plist>\n";
    std::string big;
    for (size_t i = 0; i < filler; i++) big.push_back((char)(i * 7 + (i >> 9)));
    write_zip(path, {{"big.dmg", big}, {"Restore.plist", plist}});
    return get_all(path);
}

static std::string field(const std::string& json, const std::string& key) {
    const std::string k = "\"" + key + "\":";
    size_t p = json.find(k);
    if (p == std::string::npos) return "<none>";
    p += k.size();
    if (json[p] == '"') return json.substr(p + 1, json.find('"', p + 1) - p - 1);
    return json.substr(p, json.find_first_of(",}", p) - p);
}

// The list's entry for one device.
static std::string entry(const Host& h, const Device& d, const std::string& status_file = "") {
    const std::string all = catalog_json(h, status_file);
    const size_t p = all.find("{\"id\":\"" + d.id + "\"");
    return p == std::string::npos ? "" : all.substr(p, all.find('}', p) - p + 1);
}

struct Ran {
    std::string end, status;
    Failure why;
};
static Ran run(const Host& h, JobRequest r) {
    Ran out;
    std::string err;
    fs::make_dirs(h.state_dir, &err);
    r.status_file = h.state_dir + "/job.status";
    if (r.control_file.empty()) r.control_file = h.state_dir + "/job.control";
    out.end = run_job(h, r, &out.why);
    out.status = get(r.status_file);
    return out;
}

static JobRequest from_file(const std::string& file, const BuildFn& build = fake()) {
    JobRequest r;
    r.file = file;
    r.build = build;
    return r;
}

static JobRequest from_url(const Device& d, const std::string& url) {
    JobRequest r;
    r.download = true;
    r.device = d.id;
    r.url = url;
    r.build = fake();
    return r;
}

// The read end of a pipe that another thread fills with data.
struct Pipe {
    int fd[2];
    std::thread writer;
    Pipe(const std::string& data, size_t stop_after = std::string::npos) {
        if (pipe(fd)) exit(1);
        writer = std::thread([this, data, stop_after] {
            const size_t n = std::min(data.size(), stop_after);
            for (size_t at = 0; at < n;) {
                const ssize_t w = write(fd[1], data.data() + at, n - at);
                if (w <= 0) break;
                at += (size_t)w;
            }
            close(fd[1]);
        });
    }
    std::string path() const { return "fd://" + std::to_string(fd[0]); }
    ~Pipe() {
        close(fd[0]);
        writer.join();
    }
};

static void test_identify() {
    Host h = host("identify");
    const Device d = dev("ios6.1.6:n81ap");
    const std::string dir = g_base + "/identify/";
    const std::string good = fake_ipsw(dir + "good.ipsw", d, "", 100000);
    Device got;
    CHECK(identify_ipsw(dir + "good.ipsw", "", &got).ok() && got.id == d.id);
    CHECK(identify_ipsw(dir + "good.ipsw", d.id, &got).ok());
    const int fd = open((dir + "good.ipsw").c_str(), O_RDONLY);
    CHECK(identify_ipsw("fd://" + std::to_string(fd), "", &got).ok() && got.id == d.id);
    CHECK(field(identify_json(h, "fd://" + std::to_string(fd)), "device") == d.id);
    close(fd);
    CHECK(identify_ipsw(dir + "good.ipsw", "ios6.1.4:n41ap", &got).code == "unsupported");
    fake_ipsw(dir + "other.ipsw", d, "99Z999", 1000);
    const Failure other = identify_ipsw(dir + "other.ipsw", "", &got);
    CHECK(other.code == "unsupported" && other.message.find("99Z999") != std::string::npos);
    put(dir + "text.ipsw", "this is a letter to a friend, long enough to be looked at");
    CHECK(identify_ipsw(dir + "text.ipsw", "", &got).code == "not-ipsw");
    write_zip(dir + "zip.ipsw", {{"hello.txt", "hello"}});
    CHECK(identify_ipsw(dir + "zip.ipsw", "", &got).code == "not-ipsw");
    CHECK(identify_ipsw(dir + "absent.ipsw", "", &got).code == "failed");
#ifndef __APPLE__   // damaged files: on Linux only
    put(dir + "cut.ipsw", good.substr(0, good.size() / 2));
    CHECK(identify_ipsw(dir + "cut.ipsw", "", &got).code == "damaged");
    std::string flipped = good;
    flipped[flipped.find("ProductVersion") + 3] ^= 1;
    put(dir + "flip.ipsw", flipped);
    CHECK(identify_ipsw(dir + "flip.ipsw", "", &got).code == "damaged");
#endif
    // A pipe cannot be looked into without using it up: nothing of it is read.
    int p[2];
    CHECK(pipe(p) == 0 && write(p[1], "PK\3\4data", 8) == 8);
    CHECK(identify_ipsw("fd://" + std::to_string(p[0]), "", &got).code == "cannot-tell");
    char back[8];
    CHECK(read(p[0], back, 8) == 8 && !memcmp(back, "PK\3\4data", 8));
    close(p[0]), close(p[1]);
}

static void test_file_job() {
    const Device d = dev("ios6.1.6:n81ap");
    Host h = host("filejob");
    const std::string dir = g_base + "/filejob/", ipsw = dir + "picked.ipsw";
    const std::string data = fake_ipsw(ipsw, d);
    const std::string package = h.state_dir + "/" + d.package, copy = h.state_dir + "/downloads/picked.ipsw.tmp";

    Ran r = run(h, from_file(ipsw));
    CHECK(r.end == "done" && status(h, d).state == PackageState::Ready);
    CHECK(field(r.status, "state") == "done" && field(r.status, "device") == d.id && field(r.status, "fraction") == "1.0000");
    CHECK(field(entry(h, d), "state") == "ready" && field(entry(h, d), "buildable") == "true");
    CHECK(run(h, from_file(ipsw)).end == "done");   // already built

    // Through a descriptor, which stays the caller's.
    std::string err;
    CHECK(delete_ios(h, d).ok() && field(entry(h, d), "state") == "none");
    const int fd = open(ipsw.c_str(), O_RDONLY);
    r = run(h, from_file("fd://" + std::to_string(fd), fake("from-fd")));
    CHECK(r.end == "done" && fcntl(fd, F_GETFD) >= 0 && !fs::exists(copy));
    close(fd);
    CHECK(delete_ios(h, d).ok());

    // A pipe is copied first, and the copy goes afterwards.
    {
        Pipe p(data);
        bool copied = false;
        JobRequest q = from_file(p.path(), [&](const Host& ho, const Device& de, const std::string& path, const std::string& pkg,
                                              const ProgressFn& pr, std::string* e) {
            copied = path == copy && get_all(path) == data;
            return fake()(ho, de, path, pkg, pr, e);
        });
        q.file_size = (int64_t)data.size();
        r = run(h, q);
        CHECK(r.end == "done" && copied && !fs::exists(copy));
    }
    CHECK(delete_ios(h, d).ok());
    {   // shorter than the picker said
        Pipe p(data, data.size() / 2);
        JobRequest q = from_file(p.path());
        q.file_size = (int64_t)data.size();
        r = run(h, q);
        CHECK(r.end == "failed" && r.why.code == "damaged" && !fs::exists(copy) && !fs::exists(package));
    }
    {   // no room for the copy
        Pipe p(data);
        Host small = h;
        small.free_space = [](const std::string&) { return (uint64_t)1000; };
        JobRequest q = from_file(p.path());
        q.file_size = (int64_t)data.size();
        r = run(small, q);
        CHECK(r.end == "failed" && r.why.code == "no-space" && !fs::exists(copy));
    }
    {   // the disk fills while the copy is made
        const std::string big = data + std::string(40u << 20, 'x');
        Pipe p(big);
        Host filling = h;
        int asked = 0;
        filling.free_space = [&asked](const std::string&) { return asked++ ? (uint64_t)1000 : (uint64_t)1 << 50; };
        r = run(filling, from_file(p.path()));
        CHECK(r.end == "failed" && r.why.code == "no-space" && !fs::exists(copy));
    }
    {   // cancelled while a silent provider is waited for
        int p[2];
        CHECK(pipe(p) == 0 && write(p[1], "PK", 2) == 2);
        JobRequest q = from_file("fd://" + std::to_string(p[0]));
        q.control_file = dir + "control";
        unlink(q.control_file.c_str());
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            put(q.control_file, "stop cancel\n");
        });
        r = run(h, q);
        later.join();
        CHECK(r.end == "cancelled" && field(r.status, "state") == "cancelled" && !fs::exists(copy));
        close(p[0]), close(p[1]);
    }

    // Stopped during the build: nothing half built is left.
    for (const char* word : {"cancel", "pause"}) {
        const std::string control = dir + "control-" + word;
        JobRequest q = from_file(ipsw, [&](const Host&, const Device&, const std::string&, const std::string& pkg, const ProgressFn& pr,
                                          std::string* e) {
            std::string x;
            fs::make_dirs(pkg + "/rootfs", &x);
            put(control, std::string("stop ") + word + "\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            Progress p;
            p.stage = "unzip";
            p.done = 1, p.total = 2, p.fraction = 0.5;
            if (!pr(p)) *e = "cancelled";
            return false;
        });
        q.control_file = control;
        unlink(control.c_str());
        r = run(h, q);
        CHECK(r.end == (strcmp(word, "pause") ? "cancelled" : "paused") && field(r.status, "state") == r.end);
        CHECK(!fs::exists(package) && !fs::exists(package + ".new") && !fs::exists(package + ".new.building"));
    }

    // What the builder says, as a sentence and a code.
    r = run(h, from_file(ipsw, fake("x", "", false)));
    CHECK(r.end == "failed" && r.why.code == "failed" && !r.why.message.empty() && !r.why.detail.empty());
    const std::pair<const char*, const char*> said[] = {{"write error (disk full?)", "no-space"},
                                                        {"checksum mismatch extracting 058.dmg", "damaged"},
                                                        {"inflate failed", "damaged"}};
    for (const auto& s : said) {
        const std::string text = s.first;
        r = run(h, from_file(ipsw, [text](const Host&, const Device&, const std::string&, const std::string&, const ProgressFn&,
                                          std::string* e) {
            *e = text;
            return false;
        }));
        CHECK(r.end == "failed" && r.why.code == s.second && r.why.detail == text);
    }
    r = run(h, from_file(dir + "nothing.ipsw"));
    CHECK(r.end == "failed" && r.why.code == "failed");
    put(dir + "text.ipsw", "not one, but long enough to have a look at it");
    r = run(h, from_file(dir + "text.ipsw"));
    CHECK(r.end == "failed" && r.why.code == "not-ipsw" && field(r.status, "code") == "not-ipsw");
    {
        JobRequest q = from_file(ipsw);
        q.device = "ios6.1.4:n41ap";
        r = run(h, q);
        CHECK(r.end == "failed" && r.why.code == "unsupported");
    }

    // Killed in the middle of a build: tidy() takes what is left away, or finishes it.
    h.stop_at = [](const char* p) { return !strcmp(p, "built"); };
    run(h, from_file(ipsw));
    h.stop_at = {};
    CHECK(fs::exists(package + ".work"));
    put(copy, "half a file");
    tidy(h);
    CHECK(!fs::exists(package + ".work") && !fs::exists(package + ".new") && !fs::exists(copy));

    // In use: nothing of it may be built, erased or deleted.
    CHECK(run(h, from_file(ipsw)).end == "done");
    put(package + "/overlay/private/var/mobile/photo", std::string(100000, 'p'));
    CHECK(field(entry(h, d), "userData") == "true" && atoll(field(entry(h, d), "userBytes").c_str()) >= 100000);
    CHECK(atoll(field(entry(h, d), "packageBytes").c_str()) > atoll(field(entry(h, d), "userBytes").c_str()));
    {
        DeviceLock running(h, d);
        CHECK(running.held());
        CHECK(field(entry(h, d), "state") == "running");
        CHECK(erase_data(h, d).code == "running" && delete_ios(h, d).code == "running");
        CHECK(fs::exists(package + "/overlay/private/var/mobile/photo") && !fs::exists(package + "/.erase"));
    }
    CHECK(erase_data(h, d).ok() && !fs::exists(package + "/overlay") && fs::exists(package + "/rootfs"));
    CHECK(field(entry(h, d), "userData") == "false");
    CHECK(erase_data(h, d).ok());   // nothing there
    CHECK(delete_ios(h, d).ok() && !fs::exists(package));
}

static void test_download_job() {
    const Device d = dev("ios6.1.6:n81ap");
    Host h = host("downloadjob");
    const std::string dir = g_base + "/downloadjob/";
    Server s;
    s.body = fake_ipsw(dir + "served.ipsw", d);
    const std::string dest = h.state_dir + "/downloads/" + d.filename, part = dest + ".part";
    s.start();
    const std::string url = s.url(d.filename);
    std::string err;
    CHECK(fs::make_dirs(h.state_dir, &err));
    // Nothing but this server may be asked: the device's own address is Apple's.
    put(h.state_dir + "/purplish.env", "PURPLISH_URL_PREFIX=http://127.0.0.1:" + std::to_string(s.port) + "/\nPURPLISH_RETRY_MS=5\n");
    CHECK(!url_allowed(h, d.url, &err) && url_allowed(h, url, &err));
    Ran r = run(h, from_url(d, ""));
    CHECK(r.end == "failed" && r.why.detail.find("PURPLISH_URL_PREFIX") != std::string::npos && s.requests == 0);
    InstallOptions own;
    own.build = fake();
    CHECK(install(h, d, own).code == InstallResult::Failed && s.requests == 0);

    Host small = h;
    small.free_space = [](const std::string&) { return (uint64_t)1000000; };
    r = run(small, from_url(d, url));
    CHECK(r.end == "failed" && r.why.code == "no-space" && s.requests == 0 && !fs::exists(dest));

    s.cut_after = 1000000;
    r = run(h, from_url(d, url));
    CHECK(r.end == "done" && status(h, d).state == PackageState::Ready && !fs::exists(dest) && s.resumed_from > 0);
    CHECK(field(r.status, "kind") == "download");
    CHECK(delete_ios(h, d).ok());

    // Kept, listed, built again from what is there, and deleted.
    JobRequest keep = from_url(d, url);
    keep.keep = true;
    CHECK(run(h, keep).end == "done" && fs::file_size(dest) == s.body.size());
    CHECK(atoll(field(entry(h, d), "savedIpswBytes").c_str()) == (long long)s.body.size());
    CHECK(delete_ios(h, d).ok() && fs::exists(dest) && field(entry(h, d), "state") == "downloaded");
    int before = s.requests;
    CHECK(run(h, keep).end == "done" && s.requests == before);
    CHECK(delete_ios(h, d).ok() && delete_ipsw(h, d).ok() && !fs::exists(dest) && field(entry(h, d), "state") == "none");

    s.missing = true;
    r = run(h, from_url(d, url));
#ifdef __APPLE__   // Apple's reader does not say what the server said
    CHECK(r.end == "failed");
#else
    CHECK(r.end == "failed" && r.why.code == "server" && r.why.detail.find("404") != std::string::npos);
#endif
    s.missing = false;

    // Not on mobile data, and not without a network; both can be called off.
    for (const char* net : {"metered", "none"}) {
        const std::string control = dir + "control-" + net;
        JobRequest q = from_url(d, url);
        q.control_file = control;
        put(control, std::string("net ") + net + "\n");
        before = s.requests;
        std::string seen, listed;
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            seen = get(h.state_dir + "/job.status");
            listed = entry(h, d, h.state_dir + "/job.status");
            put(control, std::string("net ") + net + "\nstop cancel\n");
        });
        r = run(h, q);
        later.join();
        CHECK(r.end == "cancelled" && s.requests == before);
        CHECK(field(seen, "state") == (strcmp(net, "none") ? "waiting-wifi" : "waiting-network"));
        CHECK(field(listed, "state") == "downloading");
    }
    {   // mobile data allowed by the setting
        JobRequest q = from_url(d, url);
        q.wifi_only = false;
        q.control_file = dir + "control-allowed";
        put(q.control_file, "net metered\n");
        CHECK(run(h, q).end == "done" && delete_ios(h, d).ok());
    }
    {   // the network comes back
        const std::string control = dir + "control-back";
        JobRequest q = from_url(d, url);
        q.control_file = control;
        put(control, "net none\n");
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            put(control, "net ok\ngen 1\n");
        });
        r = run(h, q);
        later.join();
        CHECK(r.end == "done" && delete_ios(h, d).ok());
    }

    // Stopped half way: the part stays, is listed, and the next run carries it on.
    s.cut_after = 1500000;
    {
        const std::string control = dir + "control-half";
        unlink(control.c_str());
        JobRequest q = from_url(d, url);
        q.control_file = control;
#ifndef __APPLE__   // Apple's reader cannot be stopped inside a read
        s.cut_after = -1;
        s.stall_after = 1500000;
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            put(control, "stop cancel\n");
        });
        r = run(h, q);
        later.join();
        CHECK(r.end == "cancelled" && !fs::exists(dest) && fs::file_size(part) == 1500000);
        CHECK(field(entry(h, d), "state") == "partial" && field(entry(h, d), "partialBytes") == "1500000");
        s.resumed_from = -1;
        CHECK(run(h, from_url(d, url)).end == "done" && s.resumed_from == 1500000 && delete_ios(h, d).ok());

        // Another network: the connection that says nothing is dropped and made again.
        s.stall_after = 1500000;
        put(control, "net ok\ngen 1\n");
        std::thread change([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            put(control, "net ok\ngen 2\n");
        });
        const auto t0 = std::chrono::steady_clock::now();
        r = run(h, q);
        change.join();
        CHECK(r.end == "done" && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20));
        CHECK(delete_ios(h, d).ok());
#endif
    }

    // Another device's file from the address: said, and not kept.
    s.body = fake_ipsw(dir + "wrong.ipsw", dev("ios6.1.4:n41ap"));
    s.etag = "\"2\"";
    r = run(h, from_url(d, url));
    CHECK(r.end == "failed" && r.why.code == "unsupported" && !fs::exists(dest) && !fs::exists(part));

    s.body = fake_ipsw(dir + "served.ipsw", d);
    s.stop();
    r = run(h, from_url(d, url));   // nobody there
    CHECK(r.end == "failed" && r.why.code == "network" && !r.why.detail.empty());
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    const char* tmp = getenv("TMPDIR");
    std::string made = std::string(tmp && *tmp ? tmp : "/tmp") + "/host_logic.XXXXXX";
    if (!mkdtemp(made.data())) return perror("mkdtemp"), 1;
    char* real = realpath(made.c_str(), nullptr);
    if (!real) return perror("realpath"), 1;
    // Spaces and non-ASCII names all the way down.
    g_base = std::string(real) + "/état – my devices ü 端末";
    free(real);
    std::string err;
    if (!fs::make_dirs(g_base, &err)) return printf("%s\n", err.c_str()), 1;

    test_devices();
    test_build();
    test_rebuild();
    test_boot();
    test_plan();
    test_erase_and_switch();
    test_jailbreak();
    test_download();
    test_identify();
    test_file_job();
    test_download_job();

    printf("host_logic_test: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail || (argc > 1 && !strcmp(argv[1], "--keep"))) printf("folder: %s\n%s", g_base.c_str(), g_log.c_str());
    else if (!fs::remove_tree(g_base.substr(0, g_base.rfind('/')), &err)) printf("%s\n", err.c_str());
    return g_fail ? 1 : 0;
}

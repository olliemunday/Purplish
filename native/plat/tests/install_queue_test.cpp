// The Android app's install queue (plat/android/app_install.cpp): what is refused and why, several apps at once, a run
// that ends before iOS answers, an erased iOS, and the server on loopback only. A thread stands in for appinstalld.
// Each "run" is a process of its own, as :core is on Android.
#ifdef __APPLE__
#include <cstdio>
int main() { puts("install_queue_test: skipped, Linux only"); return 0; }
#else
#include "plat/android/app.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_checks = 0, g_fails = 0;
std::string g_dir;

#define CHECK(x, what) check((x), (what), __LINE__)
void check(bool ok, const std::string& what, int line) {
    g_checks++;
    if (!ok) { g_fails++; fprintf(stderr, "FAIL line %d: %s\n", line, what.c_str()); }
}

void make_dirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); i++)
        if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}
void put(const std::string& path, const std::string& body) {
    make_dirs(path.substr(0, path.find_last_of('/')));
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { perror(path.c_str()); exit(1); }
    fwrite(body.data(), 1, body.size(), f);
    fclose(f);
}
std::string get(const std::string& path) {
    std::string out;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) out.append(b, n);
        fclose(f);
    }
    return out;
}
bool exists(const std::string& p) { struct stat st; return lstat(p.c_str(), &st) == 0; }

std::string le32(uint32_t v) { return {(char)v, (char)(v >> 8), (char)(v >> 16), (char)(v >> 24)}; }
std::string le16(uint16_t v) { return {(char)v, (char)(v >> 8)}; }
std::string be32(uint32_t v) { return {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v}; }

// A stored zip.
std::string zip(const std::vector<std::pair<std::string, std::string>>& files) {
    std::string body, central;
    for (const auto& [name, data] : files) {
        const uint32_t at = (uint32_t)body.size(), size = (uint32_t)data.size();
        const uint32_t crc = (uint32_t)crc32(0, (const Bytef*)data.data(), (uInt)data.size());
        body += le32(0x04034b50) + le16(20) + le16(0) + le16(0) + le32(0) + le32(crc) + le32(size) + le32(size) +
                le16((uint16_t)name.size()) + le16(0) + name + data;
        central += le32(0x02014b50) + le16(20) + le16(20) + le16(0) + le16(0) + le32(0) + le32(crc) + le32(size) +
                   le32(size) + le16((uint16_t)name.size()) + le16(0) + le16(0) + le16(0) + le16(0) + le32(0) + le32(at) + name;
    }
    return body + central + le32(0x06054b50) + le16(0) + le16(0) + le16((uint16_t)files.size()) +
           le16((uint16_t)files.size()) + le32((uint32_t)central.size()) + le32((uint32_t)body.size()) + le16(0);
}

// A thin Mach-O with an LC_ENCRYPTION_INFO(_64).
std::string macho(uint32_t cputype, uint32_t subtype, bool encrypted) {
    const bool is64 = cputype & 0x01000000;
    std::string h = le32(is64 ? 0xfeedfacf : 0xfeedface) + le32(cputype) + le32(subtype) + le32(2) + le32(1) +
                    le32(is64 ? 24 : 20) + le32(0);
    if (is64) h += le32(0);
    h += le32(is64 ? 0x2c : 0x21) + le32(is64 ? 24 : 20) + le32(0x4000) + le32(0x1000) + le32(encrypted ? 1 : 0);
    if (is64) h += le32(0);
    return h;
}
std::string fat(const std::vector<std::string>& slices) {
    std::string head = be32(0xcafebabe) + be32((uint32_t)slices.size()), body;
    const uint32_t start = 4096;
    for (const std::string& s : slices) {
        uint32_t type, sub;
        memcpy(&type, s.data() + 4, 4);
        memcpy(&sub, s.data() + 8, 4);
        head += be32(type) + be32(sub) + be32(start + (uint32_t)body.size()) + be32((uint32_t)s.size()) + be32(12);
        body += s;
        body.resize((body.size() + 4095) & ~size_t(4095), 0);
    }
    head.resize(start, 0);
    return head + body;
}
const uint32_t kArm = 12, kArm64 = 0x0100000c;

// Writes an IPA of the app `id` and returns its path.
std::string ipa(const std::string& file, const std::string& id, const std::string& program, const std::string& min_os = "",
                bool titled = true) {
    std::string plist = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
                        "<key>CFBundleIdentifier</key><string>" + id + "</string><key>CFBundleExecutable</key><string>Run</string>";
    if (titled) plist += "<key>CFBundleDisplayName</key><string>" + id + "</string>";
    if (!min_os.empty()) plist += "<key>MinimumOSVersion</key><string>" + min_os + "</string>";
    plist += "</dict></plist>";
    const std::string path = g_dir + "/in/" + file;
    put(path, zip({{"Payload/A.app/Info.plist", plist}, {"Payload/A.app/Run", program}}));
    return path;
}

std::string rootfs(const std::string& name, const std::string& version, bool v7s) {
    const std::string p = g_dir + "/" + name + "/rootfs";
    put(p + "/usr/sbin/syslogd", macho(kArm, 9, false));
    put(p + "/System/Library/CoreServices/SystemVersion.plist",
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>ProductVersion</key><string>" + version +
            "</string></dict></plist>");
    if (v7s) put(p + "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7s", "x");
    return g_dir + "/" + name;
}

const char* const kMedia = "/private/var/mobile/Media/Purplish";

// appinstalld: says it is up, takes what comes into the inbox, answers, and appends the name to `log`.
void stand_in(const std::string& overlay, const std::string& log) {
    std::thread([overlay, log] {
        const std::string media = overlay + kMedia;
        usleep(300000);   // iOS boots
        put(media + "/appinstalld.pid", "1\n");
        for (;; usleep(50000)) {
            DIR* d = opendir((media + "/inbox").c_str());
            if (!d) continue;
            std::string name;
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n[0] != '.' && n.size() > 4 && n.substr(n.size() - 4) == ".ipa") { name = n; break; }
            }
            closedir(d);
            if (name.empty()) continue;
            const bool bad = name.rfind("fails", 0) == 0;
            if (name.rfind("slow", 0) == 0 && !exists(log + ".go")) continue;
            unlink((media + "/inbox/" + name).c_str());
            put(media + "/status.tmp", std::string(bad ? "failed" : "done") + "\t100\t" + name + "\t" +
                                           (bad ? "installd said no" : "Installed") + "\n");
            rename((media + "/status.tmp").c_str(), (media + "/status").c_str());
            put(log, get(log) + name + "\n");
        }
    }).detach();
}

int jobs(const std::string& work) {
    int n = 0;
    std::function<void(const std::string&)> walk = [&](const std::string& p) {
        DIR* d = opendir(p.c_str());
        if (!d) return;
        while (dirent* e = readdir(d)) {
            const std::string s = e->d_name;
            if (s == "." || s == "..") continue;
            if (e->d_type == DT_DIR) walk(p + "/" + s);
            else n++;
        }
        closedir(d);
    };
    walk(work + "/ipa-queue");
    return n;
}
bool wait_for(const std::function<bool()>& what, int seconds) {
    for (int i = 0; i < seconds * 20; i++, usleep(50000))
        if (what()) return true;
    return false;
}

// One run of :core. Its checks are counted by its exit code.
void run(const std::function<void()>& body) {
    fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        g_fails = 0;
        body();
        fflush(nullptr);
        _exit(g_fails ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a run failed");
}

std::string status() {
    char buf[4096];
    const size_t len = purplish_app_install_status(buf, sizeof buf);
    CHECK(len == strlen(buf), "the length returned is the object's");
    for (const char* p = buf; *p; p++) CHECK((unsigned char)*p >= 0x20 && (unsigned char)*p < 0x7f, "plain ASCII");
    return buf;
}
void expect_status(const std::string& want) {
    const std::string got = status();
    CHECK(got == want, "status: " + got + " expected " + want);
}
std::string json(int waiting, const std::string& now, int done, int failed, const std::string& last, const std::string& error) {
    return "{\"waiting\":" + std::to_string(waiting) + ",\"now\":\"" + now + "\",\"done\":" + std::to_string(done) +
           ",\"failed\":" + std::to_string(failed) + ",\"last\":\"" + last + "\",\"error\":\"" + error + "\"}";
}

// "" when queued, else the reason.
std::string install(const std::string& path) {
    char why[512] = "";
    const bool ok = purplish_app_install_ipa(path.c_str(), why, sizeof why);
    CHECK(!exists(path), "the file is taken away: " + path);
    CHECK(ok == !why[0], "a refusal has a reason and only a refusal: " + std::string(why));
    return why;
}
void expect_refused(const std::string& path, const char* part) {
    const std::string why = install(path);
    CHECK(why.find(part) != std::string::npos, "expected \"" + std::string(part) + "\", got \"" + why + "\"");
}

// Listening TCP sockets of this process's network namespace that are not on 127.0.0.1, among the ports in `mine`.
bool only_loopback(const std::string& bag_prefs_port) {
    char hex[8];
    snprintf(hex, sizeof hex, ":%04X", atoi(bag_prefs_port.c_str()));
    bool seen = false;
    for (const char* f : {"/proc/net/tcp", "/proc/net/tcp6"}) {
        const std::string t = get(f);
        for (size_t a = t.find('\n'); a != std::string::npos && a + 1 < t.size(); a = t.find('\n', a + 1)) {
            char local[64], remote[64];
            unsigned state = 0;
            if (sscanf(t.c_str() + a + 1, " %*d: %63s %63s %x", local, remote, &state) != 3 || state != 0x0a) continue;
            const std::string l = local;
            if (l.size() < 5 || l.compare(l.size() - 5, 5, hex) != 0) continue;
            seen = true;
            if (l.compare(0, 8, "0100007F") != 0) return false;
        }
    }
    return seen;
}

}  // namespace

int main() {
    char tmp[] = "/tmp/install_queue_test.XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    g_dir = tmp;
    const std::string guest = g_dir + "/guest", work = g_dir + "/work", ov = g_dir + "/ov", log = g_dir + "/installed";
    put(guest + "/appinstalld.guest", "a");
    put(guest + "/syslogd-wrap.guest", "b");
    setenv("PURPLISH_GUEST_DIR", guest.c_str(), 1);
    const std::string ios6 = rootfs("p6", "6.1.4", false), ios6s = rootfs("p6s", "6.1.4", true),
                      ios1 = rootfs("p1", "1.1.4", false);
    const std::string good = macho(kArm, 9, false);

    run([&] {   // before a boot, and an iOS that takes no apps while it runs
        expect_refused(ipa("a.ipa", "a", good), "Start iOS first");
        purplish_app_before_boot((ov + "1").c_str(), ios1.c_str(), work.c_str());
        expect_refused(ipa("a.ipa", "a", good), "iOS 2 to 10 only. This is iOS 1.1.4");
        CHECK(!exists(ov + "1/usr/local/bin/appinstalld"), "nothing seeded for iPhone OS 1");
    });
    run([&] {   // a 64-bit iOS 9: arm64 apps, and what installd and itunesstored need there
        const std::string ios9 = rootfs("p9", "9.3.5", false), o = ov + "9", lib = o + "/usr/lib/purplish/";
        put(ios9 + "/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64", "x");
        put(ios9 + "/rootfs/usr/libexec/installd", std::string("a__RESTRICT\0__restrict\0z", 24));
        put(guest + "/misshim.guest", "m");
        put(guest + "/storeshim.guest", "s");
        purplish_app_before_boot(o.c_str(), ios9.c_str(), work.c_str());
        CHECK(exists(lib + "misshim.dylib") && exists(lib + "storeshim.dylib"), "iOS 9: both shims seeded");
        std::ifstream f(o + "/usr/libexec/installd", std::ios::binary);
        CHECK(std::string(std::istreambuf_iterator<char>(f), {}) == std::string("a__RESTRICX\0__restricx\0z", 24), "iOS 9: installd");
        CHECK(install(ipa("a64.ipa", "a64", macho(kArm64, 0, false))).empty(), "iOS 9: a 64-bit app");
        CHECK(install(ipa("half.ipa", "half", fat({macho(kArm, 9, false), macho(kArm64, 0, true)}))).empty(), "iOS 9: only the 32-bit slice is decrypted");
        const std::string rules = getenv("IOSUSER_EXEC_ENV") ? getenv("IOSUSER_EXEC_ENV") : "";
        CHECK(rules.find("/usr/libexec/installd:") != std::string::npos && rules.find("itunesstored:") != std::string::npos, "iOS 9: rules");
        unlink((guest + "/misshim.guest").c_str());
        unlink((guest + "/storeshim.guest").c_str());
        std::filesystem::remove_all(work);   // the next run counts what is queued
    });
    run([&] {   // every refusal
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(exists(ov + "/usr/local/bin/appinstalld"), "the installer is in the overlay");
        const std::string prefs = get(ov + "/private/var/mobile/Library/Preferences/com.apple.itunesstored.plist");
        const std::string server = get(ov + kMedia + "/server");
        CHECK(server.rfind("http://127.0.0.1:", 0) == 0, "server file: " + server);
        CHECK(prefs.find("/bag.xml") != std::string::npos, "the overlay points at the server");
        CHECK(server.size() > 17 && only_loopback(server.substr(17)), "the server listens on loopback only");
        put(g_dir + "/in/text.ipa", "not a zip at all");
        expect_refused(g_dir + "/in/text.ipa", "not an iOS app");
        put(g_dir + "/in/empty.ipa", "");
        expect_refused(g_dir + "/in/empty.ipa", "not an iOS app");
        put(g_dir + "/in/other.ipa", zip({{"readme.txt", "hello"}}));
        expect_refused(g_dir + "/in/other.ipa", "not an iOS app");
        const std::string whole = get(ipa("cut.ipa", "cut", good));
        put(g_dir + "/in/cut.ipa", whole.substr(0, whole.size() / 2));
        expect_refused(g_dir + "/in/cut.ipa", "not an iOS app");
        expect_refused(g_dir + "/in/gone.ipa", "cannot be read");
        expect_refused(ipa("new.ipa", "new", good, "7.0"), "needs iOS 7.0 or later");
        expect_refused(ipa("enc.ipa", "enc", macho(kArm, 9, true)), "is encrypted");
        expect_refused(ipa("encfat.ipa", "encfat", fat({macho(kArm, 6, false), macho(kArm, 9, true)})), "is encrypted");
        expect_refused(ipa("a64.ipa", "a64", macho(kArm64, 0, false)), "64-bit devices only");
        expect_refused(ipa("v7s.ipa", "v7s", macho(kArm, 11, false)), "newer processor");
        expect_refused(ipa("x86.ipa", "x86", macho(7, 3, false)), "no code for an iPhone processor");
        CHECK(jobs(work) == 0, "nothing was queued or left behind");
        // A Mach-O that lies about its sizes: not refused, iOS decides.
        std::string odd = good;
        odd.replace(20, 4, le32(0xffffffff));
        CHECK(install(ipa("odd.ipa", "odd", odd)).empty(), "odd program");
        CHECK(install(ipa("script.ipa", "script", "#!/bin/sh\n")).empty(), "a program that is no Mach-O");
    });
    run([&] {   // a run that ended while a program was being looked at
        const std::string cmd = "d=$(ls -d '" + work + "'/ipa-queue/*/) && echo x >\"$d.tmp/program.left\"";
        CHECK(system(cmd.c_str()) == 0, "plant a leftover");
        const int before = jobs(work);
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(jobs(work) == before - 1, "the leftover is removed");
    });
    run([&] {   // the other processor
        purplish_app_before_boot((ov + "s").c_str(), ios6s.c_str(), work.c_str());
        CHECK(install(ipa("v7s.ipa", "v7s", macho(kArm, 11, false))).empty(), "armv7s on armv7s");
    });
    run([&] {   // several at once, one of them refused by iOS; odd.ipa and script.ipa are left from above
        unlink(log.c_str());
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(install(ipa("one.ipa", "one", good)).empty(), "one");
        CHECK(install(ipa("fails.ipa", "fails", good)).empty(), "fails");
        CHECK(install(ipa(".My App (2).IPA", "two", fat({macho(kArm, 9, false), macho(kArm64, 0, true)}))).empty(), "two");
        stand_in(ov, log);
        CHECK(wait_for([&] { return jobs(work) == 1; }, 40), "all five are done; only v7s's queue has a file");
        CHECK(get(log) == "odd.ipa\nscript.ipa\none.ipa\nfails.ipa\nMy_App__2_.ipa\n", "in order: " + get(log));
    });
    run([&] {   // the run ends before iOS starts: the app is kept
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(install(ipa("kept.ipa", "kept", good)).empty(), "kept");
    });
    run([&] {
        unlink(log.c_str());
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        stand_in(ov, log);
        CHECK(wait_for([&] { return get(log) == "kept.ipa\n"; }, 20), "kept over a restart: " + get(log));
        CHECK(wait_for([&] { return jobs(work) == 1; }, 20), "and then taken away");
    });
    run([&] {
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(install(ipa("loop.ipa", "loop", good)).empty(), "loop");
    });
    for (int i = 0; i < 3; i++)
        run([&] {   // handed over, and the run ends without an answer
            purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
            put(ov + kMedia + "/appinstalld.pid", "1\n");
            CHECK(wait_for([&] { return exists(ov + kMedia + "/inbox/loop.ipa"); }, 20), "handed over again");
        });
    run([&] {
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        put(ov + kMedia + "/appinstalld.pid", "1\n");
        CHECK(wait_for([&] { return jobs(work) == 1; }, 20), "given up after three runs");
        CHECK(!exists(ov + kMedia + "/inbox/loop.ipa"), "not handed over a fourth time");
    });
    run([&] {
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(install(ipa("old.ipa", "old", good)).empty(), "old");
    });
    run([&] {   // erased: the overlay is made again
        CHECK(jobs(work) == 2, "queued before the erase");
        const std::string cmd = "rm -rf '" + ov + "'";
        CHECK(system(cmd.c_str()) == 0, "erase");
        purplish_app_before_boot(ov.c_str(), ios6.c_str(), work.c_str());
        CHECK(jobs(work) == 1, "what was queued for the erased iOS is dropped");
    });

    run([&] {   // the status
        const std::string st = g_dir + "/st", w = g_dir + "/stwork", l = g_dir + "/stlog";
        expect_status(json(0, "", 0, 0, "", ""));
        purplish_app_before_boot(st.c_str(), ios6.c_str(), w.c_str());
        // Quote, backslash, tab, Latin, emoji, a byte that is not UTF-8, a cut-off character.
        CHECK(install(ipa("slow.ipa", "A &quot;b&quot; \\ &#9; \xc3\xa9 \xf0\x9f\x98\x80", good)).empty(), "slow");
        CHECK(install(ipa("fails.ipa", "Second", good)).empty(), "second");
        expect_status(json(2, "", 0, 0, "", ""));
        stand_in(st, l);
        const std::string first = "A \\\"b\\\" \\\\ \\u0009 \\u00e9 \\ud83d\\ude00";
        CHECK(wait_for([&] { return status() == json(1, first, 0, 0, "", ""); }, 20), "installing: " + status());
        put(l + ".go", "1");
        CHECK(wait_for([&] { return status() == json(0, "", 1, 1, "Second", "installd said no"); }, 30), "after: " + status());
        CHECK(install(ipa("third.ipa", "Third", good)).empty(), "third");
        CHECK(wait_for([&] { return status() == json(0, "", 2, 1, "Third", ""); }, 30), "a success clears the error: " + status());
        // No display name: the file's name is shown, and its bytes need not be UTF-8.
        CHECK(install(ipa("x\xff\xc3.ipa", "nameless", good, "", false)).empty(), "bad bytes");
        CHECK(wait_for([&] { return status() == json(0, "", 3, 1, "x\\ufffd\\ufffd.ipa", ""); }, 30), "bad bytes: " + status());

        const size_t len = purplish_app_install_status(nullptr, 0);
        std::vector<char> b(len + 1, 'x');
        CHECK(purplish_app_install_status(b.data(), len) == len && b[0] == 0, "one byte short: nothing");
        CHECK(purplish_app_install_status(b.data(), len + 1) == len && strlen(b.data()) == len, "just fits");
        // A reason cut to fit keeps whole characters.
        char why[12];
        const std::string enc = ipa("e.ipa", "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", macho(kArm, 9, true));
        CHECK(!purplish_app_install_ipa(enc.c_str(), why, sizeof why) && strlen(why) == 10, "cut reason: " + std::to_string(strlen(why)));
    });

    const std::string cmd = "rm -rf '" + g_dir + "'";
    if (!g_fails && system(cmd.c_str()) != 0) fprintf(stderr, "left %s\n", g_dir.c_str());
    fprintf(stderr, "install_queue_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
#endif

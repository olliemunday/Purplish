// Test of the host file manager (kern/guestfs.h) on a made-up rootfs + overlay, no iOS needed:
//   native/tools/guestfs/run.sh
// Every change is checked again through a fresh Vfs on the same dirs (what the guest kernel sees at its next start)
// and, for the live case, through the Vfs registered with guestfs_set_live.
#include "kern/guest_files.h"
#include "kern/guestfs.h"
#include "kern/gattr.h"
#include "kern/vfs.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "kern/kernel.h"
// profile.cpp names every iOS's syscall table; the test never boots one, so they are stubs here.
namespace kern {
#define STUB(n) const SyscallTable& n() { static SyscallTable t; return t; }
STUB(ios1_table) STUB(ios2_table) STUB(ios3_table) STUB(ios30_table) STUB(ios4_table) STUB(ios43_table)
STUB(ios5_table) STUB(ios6_table) STUB(ios7_table) STUB(ios8_table) STUB(ios9_table) STUB(ios10_table)
}  // namespace kern

namespace fs = std::filesystem;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static std::string R, O, H;   // rootfs, overlay, host scratch

static void put(const std::string& p, const std::string& text) {
    fs::create_directories(fs::path(p).parent_path());
    std::ofstream(p) << text;
}
static std::string get(const std::string& p) {
    std::ifstream f(p);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
// Names in a guest dir, as the file manager lists them.
static std::set<std::string> names(const char* dir, int* err = nullptr) {
    char* out = nullptr;
    size_t len = 0;
    int e = purplish_fs_list(R.c_str(), O.c_str(), dir, &out, &len);
    if (err) *err = e;
    std::set<std::string> s;
    for (size_t i = 0; i < len;) {
        std::string rec(out + i);
        i += rec.size() + 1;
        s.insert(rec.substr(rec.rfind('\t') + 1));
    }
    purplish_fs_free(out);
    return s;
}
// What a fresh guest kernel reads at a guest path ("" = missing).
static bool exists_fresh(const std::string& g) {
    kern::Vfs v;
    v.root = R;
    v.overlay = O;
    struct stat st;
    return lstat(v.resolve(g, "/", false).c_str(), &st) == 0;
}
static std::string read_fresh(const std::string& g) {
    kern::Vfs v;
    v.root = R;
    v.overlay = O;
    return get(v.resolve(g));
}

static void setup() {
    fs::remove_all(H);
    fs::create_directories(R);
    fs::create_directories(O);
    fs::create_directories(R + "/private/var/mobile/Media");
    fs::create_symlink("private/var", R + "/var");
    put(R + "/private/var/mobile/Media/sys.txt", "system");
    put(R + "/System/Library/a.plist", "A");
    put(R + "/System/Library/b.plist", "B");
    put(R + "/Applications/Foo.app/Info.plist", "foo");
    fs::create_directories(O + "/private/var/mobile/Media");
    put(O + "/private/var/mobile/Media/user.txt", "user");
    put(H + "/in/one.txt", "one");
    put(H + "/in/sub/two.txt", "two");
}

int main() {
    std::string base = fs::temp_directory_path().string() + "/guestfs-test-" + std::to_string(getpid());
    R = base + "/rootfs";
    O = base + "/overlay";
    H = base + "/host";
    for (int live = 0; live < 2; live++) {
        fs::remove_all(base);
        setup();
        kern::Vfs lv;
        lv.root = R;
        lv.overlay = O;
        guestfs_set_live(live ? &lv : nullptr);

        // Listing: union through /var -> /private/var, both layers, system flag on the rootfs one.
        auto m = names("/var/mobile/Media");
        CHECK(m.count("sys.txt") && m.count("user.txt") && m.size() == 2);
        CHECK(names("/").count(".ios-user-wh") == 0);
        int err = 0;
        names("/nope", &err);
        CHECK(err == ENOENT);

        // New folder under /var/mobile: owned by mobile.
        CHECK(purplish_fs_mkdir(R.c_str(), O.c_str(), "/var/mobile/Media/New") == 0);
        CHECK(purplish_fs_mkdir(R.c_str(), O.c_str(), "/var/mobile/Media/New") == EEXIST);
        kern::GAttr a;
        CHECK(kern::attr_read(O + "/private/var/mobile/Media/New", -1, a) && a.uid == 501 && a.gid == 501);
        CHECK(exists_fresh("/private/var/mobile/Media/New"));

        // Import a host folder tree, then a file.
        CHECK(purplish_fs_import(R.c_str(), O.c_str(), (H + "/in").c_str(), "/var/mobile/Media/New/in") == 0);
        CHECK(read_fresh("/var/mobile/Media/New/in/sub/two.txt") == "two");
        CHECK(purplish_fs_import(R.c_str(), O.c_str(), (H + "/in/one.txt").c_str(), "/var/mobile/Media/New/in") == EEXIST);
        CHECK(purplish_fs_import(R.c_str(), O.c_str(), (H + "/in/one.txt").c_str(), "/nodir/x") == ENOENT);

        // Delete a rootfs file: whiteout; an overlay file: gone; a rootfs dir: hidden with everything in it.
        CHECK(purplish_fs_remove(R.c_str(), O.c_str(), "/var/mobile/Media/sys.txt") == 0);
        CHECK(!exists_fresh("/var/mobile/Media/sys.txt"));
        CHECK(fs::exists(R + "/private/var/mobile/Media/sys.txt"));   // rootfs untouched
        CHECK(purplish_fs_remove(R.c_str(), O.c_str(), "/var/mobile/Media/user.txt") == 0);
        CHECK(!fs::exists(O + "/private/var/mobile/Media/user.txt"));
        CHECK(names("/var/mobile/Media") == std::set<std::string>{"New"});
        CHECK(purplish_fs_remove(R.c_str(), O.c_str(), "/Applications/Foo.app") == 0);
        CHECK(!exists_fresh("/Applications/Foo.app/Info.plist") && names("/Applications").empty());
        CHECK(purplish_fs_remove(R.c_str(), O.c_str(), "/") == EPERM);
        if (live) CHECK(!lv.lower_exists("/Applications/Foo.app"));   // the running kernel sees it at once

        // Re-create a deleted rootfs dir: it comes back empty (opaque), not with its old contents.
        CHECK(purplish_fs_mkdir(R.c_str(), O.c_str(), "/Applications/Foo.app") == 0);
        CHECK(names("/Applications/Foo.app").empty() && !exists_fresh("/Applications/Foo.app/Info.plist"));

        // Move an overlay file; move a rootfs file (copy up + whiteout); move a dir that merges both layers.
        CHECK(purplish_fs_move(R.c_str(), O.c_str(), "/var/mobile/Media/New/in/one.txt", "/var/mobile/Media/one.txt") == 0);
        CHECK(read_fresh("/var/mobile/Media/one.txt") == "one" && !exists_fresh("/var/mobile/Media/New/in/one.txt"));
        CHECK(purplish_fs_move(R.c_str(), O.c_str(), "/System/Library/a.plist", "/var/mobile/a.plist") == 0);
        CHECK(read_fresh("/var/mobile/a.plist") == "A" && !exists_fresh("/System/Library/a.plist"));
        CHECK(read_fresh("/System/Library/b.plist") == "B");
        put(O + "/System/Library/c.plist", "C");   // System/Library now merges rootfs b.plist and overlay c.plist
        CHECK(purplish_fs_move(R.c_str(), O.c_str(), "/System/Library", "/var/mobile/Lib") == 0);
        CHECK(read_fresh("/var/mobile/Lib/b.plist") == "B" && read_fresh("/var/mobile/Lib/c.plist") == "C");
        CHECK(!exists_fresh("/System/Library") && names("/System").empty());
        CHECK(purplish_fs_move(R.c_str(), O.c_str(), "/var/mobile/Lib", "/var/mobile/Lib/x") == EINVAL);
        CHECK(purplish_fs_move(R.c_str(), O.c_str(), "/var/mobile/Lib", "/var/mobile/a.plist") == EEXIST);

        // Export a merged tree back to the host.
        CHECK(purplish_fs_export(R.c_str(), O.c_str(), "/var/mobile/Lib", (H + "/out").c_str()) == 0);
        CHECK(get(H + "/out/b.plist") == "B" && get(H + "/out/c.plist") == "C");
        CHECK(purplish_fs_export(R.c_str(), O.c_str(), "/var/mobile/Lib", (H + "/out").c_str()) == EEXIST);

        // Read a small file through /var; too big or a folder: refused.
        {
            char* out = nullptr;
            size_t len = 0;
            CHECK(purplish_fs_read(R.c_str(), O.c_str(), "/var/mobile/a.plist", 100, &out, &len) == 0 && len == 1 && out[0] == 'A');
            purplish_fs_free(out);
            CHECK(purplish_fs_read(R.c_str(), O.c_str(), "/var/mobile/a.plist", 0, &out, &len) == EFBIG);
            CHECK(purplish_fs_read(R.c_str(), O.c_str(), "/var/mobile", 100, &out, &len) == EISDIR);
        }

        // For a UI in another process (kern/guest_files.h): names whole in both directions, apps by name.
        {
            auto ask = [&](std::vector<const char*> words, bool live_only = false) {
                const std::string out = H + "/answer";
                CHECK(purplish_files(R.c_str(), O.c_str(), (int)words.size(), words.data(), out.c_str(), live_only) == 0);
                return get(out);
            };
            const std::string done = "{\"error\":\"\",\"detail\":\"\"}\n";
            CHECK(ask({"mkdir", "/var/mobile/a%22b%25%F0%9F%8E%B5"}) == done);
            CHECK(exists_fresh("/var/mobile/a\"b%\xF0\x9F\x8E\xB5"));
            CHECK(ask({"list", "/var/mobile"}).find("\"a%22b%25%F0%9F%8E%B5\",\"\"]") != std::string::npos);
            CHECK(ask({"mkdir", "/var/mobile/a%22b%25%F0%9F%8E%B5"}).find("{\"error\":\"exists\"") == 0);
            CHECK(ask({"mkdir"}).find("{\"error\":\"failed\"") == 0);
            const std::string id = "01234567-89AB-CDEF-0123-456789ABCDEF", plist = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>";
            const std::string info = plist + "<key>CFBundleIdentifier</key><string>x.y</string><key>CFBundleName</key><string>My App</string></dict></plist>";
            put(O + "/private/var/mobile/Applications/" + id + "/A.app/Info.plist", info);
            put(O + "/private/var/mobile/Containers/Bundle/Application/" + id + "/A.app/Info.plist", info);
            put(O + "/private/var/mobile/Containers/Data/Application/" + id + "/.com.apple.mobile_container_manager.metadata.plist",
                plist + "<key>MCMMetadataIdentifier</key><string>x.y</string></dict></plist>");
            for (const char* dir : {"/var/mobile/Applications", "/var/mobile/Containers/Bundle/Application", "/var/mobile/Containers/Data/Application"})
                CHECK(ask({"list", dir}).find(id + "\",\"My%20App\"]") != std::string::npos);
            CHECK((ask({"list", "/"}, true).find("{\"error\":\"starting\"") == 0) == !live);
        }

        // No overlay yet (iOS never started): refused.
        CHECK(purplish_fs_mkdir(R.c_str(), (base + "/none").c_str(), "/x") == ENXIO);
        guestfs_set_live(nullptr);
    }
    fs::remove_all(base);
    printf(fails ? "guestfs_test: %d FAILED\n" : "guestfs_test: all passed\n", fails);
    return fails ? 1 : 0;
}

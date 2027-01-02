// Host-side state written into the overlay at startup (each item only when absent, so a reused
// overlay keeps what the guest changed): fake disk nodes, the guest time zone.
#include "kern/seed.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

// The trust store and the keychain need SQLite, which the Android NDK has no headers for until it is bundled.
#if defined(IOS_USER_ROOTCA) && __has_include(<sqlite3.h>)
#define SEED_SQLITE 1
#include <sqlite3.h>
#endif

#include "hid/gps.h"
#include "kern/vfs.h"
#include "plat/crypto.h"
#include "plat/hostinfo.h"
#include "plat/plist_file.h"
#include "profile/profile.h"

namespace kern {

namespace plist = plat::plist;
using plist::Format;
using plist::Value;
using Type = Value::Type;
[[maybe_unused]] constexpr double kEpoch2001 = 978307200;   // 2001-01-01, where plist dates start, in Unix time (keychain rows)

static bool is_true(const Value* v) { return v && v->type == Type::Bool && v->b; }
static bool is_false(const Value* v) { return v && v->type == Type::Bool && !v->b; }
static bool str_is(const Value* v, const char* s) { return v && v->type == Type::String && v->s == s; }
static int int_of(const Value* v, int other) {
    return !v ? other : v->type == Type::Integer ? (int)v->i : v->type == Type::Real ? (int)v->r : other;
}
// GSCapabilities: a u32 length, then a binary plist.
static bool save_shm(const std::string& path, const Value& v) {
    std::string body;
    if (!plist::write(v, Format::Binary, &body)) return false;
    const uint32_t len = (uint32_t)body.size();
    body.insert(0, (const char*)&len, 4);
    return plat::replace_file(path, body.data(), body.size());
}
// A binary plist at overlay + rel, with the directories above it.
static void save_copy(const std::string& overlay, const std::string& rel, const Value& v) {
    for (size_t k = rel.find('/', 1); k != std::string::npos; k = rel.find('/', k + 1)) mkdir((overlay + rel.substr(0, k)).c_str(), 0755);
    plist::save(overlay + rel, v, Format::Binary);
}

static void be16(unsigned char* p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static void be32(unsigned char* p, unsigned v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

// An HFSX volume header (signature HX, version 5) as on a cleanly unmounted volume:
// kHFSVolumeUnmountedBit (bit 8) set, not journaled, no inconsistency bit. `fsck_hfs -q` reads
// it from the raw device and reports the volume clean.
static void write_disk(const std::string& path, unsigned long long bytes) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size == 8192) return;
    unsigned char img[8192] = {};
    unsigned char* h = img + 1024;
    be16(h + 0, 0x4858);                       // 'HX'
    be16(h + 2, 5);
    be32(h + 4, 0x80000100);                   // unmounted cleanly (the 8C148 rootfs has the same)
    memcpy(h + 8, "10.0", 4);                  // lastMountedVersion
    unsigned hfs_now = (unsigned)(time(nullptr) + 2082844800u);   // seconds since 1904
    be32(h + 16, hfs_now); be32(h + 20, hfs_now); be32(h + 28, hfs_now);
    be32(h + 40, 8192);                        // blockSize
    be32(h + 44, (unsigned)(bytes / 8192));    // totalBlocks
    be32(h + 48, (unsigned)(bytes / 8192 / 2));// freeBlocks
    be32(h + 56, 0x10000); be32(h + 60, 0x10000);  // rsrc/data clump sizes
    be32(h + 64, 16);                          // nextCatalogID
    plat::replace_file(path, img, sizeof img);
}

static void seed_disks(const std::string& overlay) {
    mkdir((overlay + "/dev").c_str(), 0755);
    write_disk(overlay + "/dev/disk0s1", root_disk_bytes());
    write_disk(overlay + "/dev/disk0s2", kDataDiskBytes);
    write_disk(overlay + "/dev/rdisk0s1", root_disk_bytes());
    write_disk(overlay + "/dev/rdisk0s2", kDataDiskBytes);
}

// The guest time zone follows the host's: iOS 4 keeps it as the symlink
// /var/db/timezone/localtime -> /usr/share/zoneinfo/<name> (the rootfs ships US/Pacific);
// CFTimeZone and libc read the zone name from that link. The overlay link (kern/vfs.cpp lets an
// overlay symlink win over the rootfs one) is written when absent, so a zone the guest picks
// in Settings stays on a reused overlay. If the host zone is not in the 2010 zoneinfo, the
// host's current UTC offset as Etc/GMT-N is used.
static void seed_timezone(const std::string& root, const std::string& overlay) {
    // iPhone OS 1.x: /var/db/localtime (its libSystem and CoreFoundation read that; the rootfs has it as US/Pacific).
    const bool v1 = profile::os().version[0] == '1' && profile::os().version[1] == '.';
    std::string link = overlay + (v1 ? "/private/var/db/localtime" : "/private/var/db/timezone/localtime");
    struct stat st;
    if (lstat(link.c_str(), &st) == 0) return;
    std::string name;
#ifdef __APPLE__
    char buf[1024];
    ssize_t n = readlink("/etc/localtime", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        std::string t = buf;
        size_t z = t.find("zoneinfo/");
        if (z != std::string::npos) name = t.substr(z + 9);
    }
#else
    name = plat::time_zone();
#endif
    if (name.empty() || stat((root + "/usr/share/zoneinfo/" + name).c_str(), &st) != 0) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
#ifdef _WIN32
        long h = (long)((timegm(&lt) - now) / 3600);
#else
        long h = lt.tm_gmtoff / 3600;
#endif
        name = h == 0 ? "Etc/GMT" : std::string("Etc/GMT") + (h > 0 ? "-" : "+") + std::to_string(h > 0 ? h : -h);
        if (stat((root + "/usr/share/zoneinfo/" + name).c_str(), &st) != 0) return;
    }
    if (name == "US/Pacific") return;
    mkdir((overlay + "/private").c_str(), 0755);
    mkdir((overlay + "/private/var").c_str(), 0755);
    mkdir((overlay + "/private/var/db").c_str(), 0755);
    mkdir((overlay + "/private/var/db/timezone").c_str(), 0777);
    std::string target = "/usr/share/zoneinfo/" + name;
    if (symlink(target.c_str(), link.c_str()) == 0) fprintf(stderr, "ios-user: guest time zone %s (from the host)\n", name.c_str());
}

// iPod (MobileMusicPlayer) asks itdbprepserver to post-process the iTunes database on every
// launch. While that runs, ITSyncHelper sees the post-process lock held, treats it as a sync
// phase, shows "Syncing / Canceling Sync…" and the app exit(0)s. The post-process never
// finishes for good here (likely MusicLibrary's FairPlay-backed checks: there is no
// com_apple_driver_FairPlayIOKit, and both processes log "cfdcb statusError = -42001/-42180"),
// so it repeats every launch. Nothing can sync to this device, so the job is disabled with an
// overlay copy of its LaunchDaemon plist (Disabled = true): the lookup fails and the app opens
// its library ("No Content"). Written when absent; IOSUSER_ITDBPREP=1 leaves the job enabled.
static void seed_itdbprep(const std::string& root, const std::string& overlay) {
    if (getenv("IOSUSER_ITDBPREP")) return;
    struct stat rst;   // only for builds that ship the job (iOS 4)
    if (stat((root + "/System/Library/LaunchDaemons/com.apple.itdbprep.server.plist").c_str(), &rst) != 0) return;
    std::string dir = overlay + "/System/Library/LaunchDaemons", path = dir + "/com.apple.itdbprep.server.plist";
    struct stat st;
    if (stat(path.c_str(), &st) == 0) return;
    mkdir((overlay + "/System").c_str(), 0755);
    mkdir((overlay + "/System/Library").c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    static const char kPlist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "\t<key>Disabled</key>\n\t<true/>\n"
        "\t<key>Label</key>\n\t<string>com.apple.itdbprep.server</string>\n"
        "\t<key>MachServices</key>\n\t<dict>\n\t\t<key>com.apple.itdbprep.server</key>\n\t\t<true/>\n\t</dict>\n"
        "\t<key>ProgramArguments</key>\n\t<array>\n\t\t<string>/usr/libexec/itdbprepserver</string>\n\t</array>\n"
        "\t<key>ThrottleInterval</key>\n\t<integer>0</integer>\n"
        "\t<key>UserName</key>\n\t<string>mobile</string>\n"
        "</dict>\n</plist>\n";
    plat::replace_file(path, kPlist, sizeof kPlist - 1);
}

// iOS 9 fairplayd.H2 needs the FairPlay kernel driver (com_apple_driver_FairPlayIOKit) and its real answers: with none it
// exits(0) at every start, before it reads a message. launchd keeps the job's ports and relaunches it, so a request queued
// there is never answered, and lockdownd sends one at start-up (MIG 1203 to com.apple.fairplayd.versioned, no timeout):
// lockdownd then never answers SpringBoard, and the screen stays black. The job is turned off in launchd's overrides
// (iOS 9 launchd has its jobs built in and reads no LaunchDaemons plists; it does read disabled.plist): the lookup
// fails, the call fails at once, and lockdownd goes on without FairPlay, as it must here anyway.
// IOSUSER_FAIRPLAYD=1 leaves the job on.
static void seed_fairplayd(const std::string& root, const std::string& overlay) {
    if (getenv("IOSUSER_FAIRPLAYD") || !profile::ios9plus()) return;
    struct stat st;
    if (stat((root + "/usr/sbin/fairplayd.H2").c_str(), &st) != 0) return;
    std::string dir = overlay + "/private/var/db/com.apple.xpc.launchd", path = dir + "/disabled.plist";
    static const char kKey[] = "<key>com.apple.fairplayd.H2</key>";
    std::string cur;
    const int e = plat::read_whole(path, &cur);
    if (e && e != ENOENT) return;
    if (cur.find(kKey) != std::string::npos) return;
    size_t at = cur.rfind("</dict>");
    if (at == std::string::npos) {
        if (!cur.empty()) return;   // not an XML plist we can edit: leave it
        cur = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
              "<plist version=\"1.0\">\n<dict>\n</dict>\n</plist>\n";
        at = cur.rfind("</dict>");
    }
    cur.insert(at, std::string("\t") + kKey + "\n\t<true/>\n");
    for (const char* d : {"/private", "/private/var", "/private/var/db"}) mkdir((overlay + d).c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    plat::replace_file(path, cur.data(), cur.size());
}

// iOS 6 SpringBoard takes the device capabilities from SpringBoard.app/<hw.model>.plist
// (N90AP.plist) and writes them to the GSCapabilities shm file on every boot. N90AP says
// telephony = true, so with no baseband the status bar sits at "Searching…". An overlay copy
// with telephony = false makes SBTelephonyManager's cellularRadioCapabilityIsActive NO: the
// carrier slot shows the model name ("iPhone"), like a Wi-Fi-only device, next to the Wi-Fi bars.
// any-telephony stays true, so Phone and Messages stay on the Home screen.
// The same copy drops display-mirroring: N94AP (iPhone 4S) says true, and iOS 5 SpringBoard's
// -[SBTVOutController addClone:stevenoteAllowed:] then hands CAWindowServer's "TVOut" display to
// -[CAWindowServerDisplay addClone:options:] unchecked. No TV-out framebuffer is emulated, so that display is nil
// and SpringBoard faults reading address 4 at launch (fastmem hid it: page 0 shares a host page with the image).
// SBPlatformController's infoForCapability: only tests for nil, so false would not do: the key goes.
// iOS 5 only (iOS 6 moved the window server to backboardd; N41AP says true there and boots). Written when absent or
// when it still has display-mirroring; IOSUSER_TELEPHONY=1 keeps telephony stock.
// iOS 4.0 keeps telephony stock: it has no any-telephony key, so telephony = false hides Phone (SBAppTags telephony), and
// with no baseband its status bar shows the model name anyway. It gets cellular-data = true instead: its UIKit
// (+[UIImage getDefaultDesktopImage:...]) picks DefaultWallpaper-iPhone or -iPod by GSSystemGetCellularDataCapability,
// which SpringBoard otherwise only sets from a live baseband. Without it the iPod image is asked for, which iPhone
// firmware lacks (no @2x), and the default wallpaper is black.
// The "capabilities" dictionary of a SpringBoard <hw.model>.plist, or null.
static Value* plist_caps(Value& pl) {
    Value* caps = pl.get("capabilities");
    return caps && caps->type == Type::Dict ? caps : nullptr;
}
// iOS 4.0 UIKit asks for cellular-data (default wallpaper) about 4 s before SpringBoard rewrites the GSCapabilities shm
// file (u32 LE length + binary plist), so that boot reads what the last boot left in the overlay: on the first boot
// after seed_no_telephony changed N90AP.plist it would still say no cellular data (black wallpaper). Set it there too,
// creating the file if absent (SpringBoard replaces it with the full set).
static void seed_ios40_gscap(const std::string& overlay) {
    if (getenv("IOSUSER_TELEPHONY") || strcmp(profile::os().version, "4.0") != 0) return;
    std::string dir = overlay + "/private/var/shm", path = dir + "/GSCapabilities", buf;
    const int e = plat::read_whole(path, &buf);
    if (e && e != ENOENT) return;
    Value caps;
    uint32_t len = 0;
    if (buf.size() >= 4) memcpy(&len, buf.data(), 4);
    if (!len || 4 + (size_t)len > buf.size() || !plist::parse(buf.data() + 4, len, &caps) || caps.type != Type::Dict) caps = Value::dict();
    if (is_true(caps.get("cellular-data")) && !is_false(caps.get("telephony"))) return;
    caps.set("cellular-data", true);
    caps.set("telephony", true);
    for (const char* d : {"/private", "/private/var", "/private/var/shm"}) mkdir((overlay + d).c_str(), 0755);
    save_shm(path, caps);
}
// GSCapabilities screen-dimensions (iOS 5/6): SpringBoard rewrites the shm file from the display at start, but
// UIKit processes launched before that (and SpringBoard itself) read the copy mkoverlay or the last boot left. When
// the panel size differs from it (PURPLISH_SCREEN, profile.cpp), set main-screen-width/height to the panel pixels.
// A file that already matches is left byte-identical.
void seed_screen_dims(const std::string& overlay) {
    std::string path = overlay + "/private/var/shm/GSCapabilities", buf;
    if (plat::read_whole(path, &buf)) return;
    uint32_t len = 0;
    if (buf.size() >= 4) memcpy(&len, buf.data(), 4);
    if (!len || 4 + (size_t)len > buf.size()) return;
    Value pl;
    if (!plist::parse(buf.data() + 4, len, &pl)) return;
    Value* dims = pl.get("screen-dimensions");
    if (!dims || dims->type != Type::Dict) return;
    int w = (int)profile::dev().screen_w, h = (int)profile::dev().screen_h;
    if (int_of(dims->get("main-screen-width"), 0) == w && int_of(dims->get("main-screen-height"), 0) == h) return;
    dims->set("main-screen-width", w);
    dims->set("main-screen-height", h);
    // Written in place, not through a temporary file: this is a POSIX shm object (kern/bsd_file.cpp) and a live
    // screen switch runs while guests have it mapped; a new file would leave them on the old one.
    std::string body;
    if (!plist::write(pl, Format::Binary, &body)) return;
    if (FILE* o = fopen(path.c_str(), "wb")) {
        const uint32_t ol = (uint32_t)body.size();
        fwrite(&ol, 4, 1, o);
        fwrite(body.data(), 1, ol, o);
        fclose(o);
        fprintf(stderr, "ios-user: GSCapabilities screen-dimensions -> %dx%d\n", w, h);
    }
}

static void seed_no_telephony(const std::string& root, const std::string& overlay) {
    const bool telephony = getenv("IOSUSER_TELEPHONY") != nullptr;
    const bool no_mirroring = atoi(profile::os().version) == 5;
    const bool ios40 = strcmp(profile::os().version, "4.0") == 0;
    const bool cellular_data = !telephony && ios40, no_telephony = !telephony && !ios40;
    if (atoi(profile::os().version) < 4 || (telephony && !no_mirroring)) return;
    std::string rel = std::string("/System/Library/CoreServices/SpringBoard.app/") + profile::dev().hw_model + ".plist";
    std::string dir = overlay + "/System/Library/CoreServices/SpringBoard.app", path = overlay + rel;
    Value cur;
    if (plist::load(path, &cur)) {   // overlay copy: keep it unless it still asks for mirroring
        const Value* c = plist_caps(cur);
        bool ok = !c || ((!no_mirroring || !c->get("display-mirroring")) &&
                         (!cellular_data || (c->get("cellular-data") && !is_false(c->get("telephony")))));
        if (ok) return;
    }
    Value pl;
    if (!plist::load(root + rel, &pl)) return;
    if (Value* caps = plist_caps(pl)) {
        if (no_telephony) caps->set("telephony", false);
        if (no_mirroring) caps->erase("display-mirroring");
        if (cellular_data) caps->set("cellular-data", true);
        for (const char* d : {"/System", "/System/Library", "/System/Library/CoreServices"}) mkdir((overlay + d).c_str(), 0755);
        mkdir(dir.c_str(), 0755);
        plist::save(path, pl, Format::Binary);
    }
}

// iPhone OS 2.x has no Wi-Fi-only mode to switch on: SpringBoard's -[SBPlatformController hasCapability:] is only
// "key present", and without the telephony key the Phone and Text icons go (MobilePhone's SBAppTags = telephony).
// With telephony and no baseband, CommCenter reports not registered, so the status bar's carrier slot is an
// SBStatusBarNoServiceView with +displayStringForRegistrationStatus: (Searching… / No Service, SpringBoard.strings
// keys SEARCHING and NO_SERVICE). An overlay copy of each SpringBoard.strings with both set to "iPhone" makes that
// slot read like a Wi-Fi-only device (as iOS 6 does here). An empty string would not do: SpringBoard then drops the
// no-service view and shows the empty-carrier and no-signal ("-----") views instead.
// Written when absent; IOSUSER_TELEPHONY=1 leaves the stock strings.
// iOS 8 and 9 too (no SpringBoard N51AP / N41AP.plist in 12A365 / 13G36): their SpringBoard takes the telephony capability from MobileGestalt (no per-model SpringBoard plist for
// seed_no_telephony, and a cached MobileGestalt answer does not override it), so the status bar said "Searching…";
// same keys, same fix. CommCenter itself idles (n41ap 13G36: ~4M guest instructions in 44 s after boot).
static void seed_ios2_carrier_label(const std::string& root, const std::string& overlay) {
    const bool ios123 = profile::os().version[0] >= '1' && profile::os().version[0] <= '3';   // 1.x-3.x: same SBStatusBarNoServiceView strings
    if (getenv("IOSUSER_TELEPHONY") || !(ios123 || profile::ios7plus())) return;
    const std::string app = "/System/Library/CoreServices/SpringBoard.app";
    DIR* d = opendir((root + app).c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".lproj") != 0) continue;
        std::string rel = app + "/" + e->d_name + "/SpringBoard.strings", path = overlay + rel;
        struct stat st;
        if (stat(path.c_str(), &st) == 0) continue;
        Value s;
        if (!plist::load(root + rel, &s) || s.type != Type::Dict) continue;
        bool hit = false;
        for (const char* k : {"NO_SERVICE", "SEARCHING"})
            if (s.get(k)) { s.set(k, "iPhone"); hit = true; }
        if (hit) {
            for (const char* p : {"/System", "/System/Library", "/System/Library/CoreServices", "/System/Library/CoreServices/SpringBoard.app"})
                mkdir((overlay + p).c_str(), 0755);
            mkdir((overlay + app + "/" + e->d_name).c_str(), 0755);
            plist::save(path, s, Format::Binary);
        }
    }
    closedir(d);
}

// iPhone OS 1.x SpringBoard shows "Waiting for AT&T activation" until lockdown has SBLockdownEverRegisteredKey
// (NULL domain, a CFBoolean SpringBoard sets on the first network registration). With no baseband that never
// happens, so the data ark (key "-SBLockdownEverRegisteredKey") gets it, as on a phone that once registered.
// Merged into an existing ark; lockdownd keeps keys it does not own when it rewrites the file.
// A fixed device key pair (lockdownd's PKCS#1 PEM files). Without one, lockdownd's first boot makes its own and,
// with no activation record, answers ActivationState "Unactivated": SpringBoard then clears EverRegistered and shows
// "Activate iPhone". With keys present it answers from the ark's cache ("Activated"). The keys only serve iTunes
// pairing, so every install sharing them costs nothing here.
static const char kIos1DevicePrivateKey[] =
    "-----BEGIN RSA PRIVATE KEY-----\n"
    "MIICWwIBAAKBgQC0+8tpM6lasL4vs96YldkFBCOtKbRvo9B+pMtx4A1cUdxUgp22\n"
    "Xpt9DIJ0LsaZrqXpwj3/RR5L9BsI21HSvSaehRWGBqjLB9q84ArCXGaTBF2/HXH0\n"
    "47JDhzEi7BjmGJBr3sSRsfCsipMPWfHOsxBTeU//rkrg51GliOcf1MWPTQIDAQAB\n"
    "AoGAJ1dMojOurp4Y2Xm5+2UnZaW+s5eLN3FekwjziG9xuA27XUt/SPNLzWT4vpSk\n"
    "ayfBvQySOXkm2s/XSJeUM8EWMaVQkKEizNOOIh5GBo4G26uIZ4N+CBuQcd7t1nCU\n"
    "clHUSZ59ZUs2m+gwq1CNSZeJsh1I2ZPji3oLldX46VnTnYECQQDo/8toCCrZIgYa\n"
    "jeyAC4SFYNpy/Vg8SVjNUOjvONPTE3nD2zztrZWUTeaubLWyLVWbYJO2mgNk2IiT\n"
    "y74s6wvxAkEAxtl+pCwlJ19fibeL3Arztrq1g7hwD01cc4LCFbGe72/fnje4Tyvs\n"
    "nEQpVLbV/yNwLJcjSKSxazNtgbn15QGFHQJAAtDUjHVMz0Lx//AnI4UAHPyGp00Y\n"
    "e+IHCLQpnHp7VNmvZwaHPfgTDq/CUelOaNDTcAVCw7oowFc9j0uvCKvugQJAZeGF\n"
    "m0Pq/VNGNd9OzzzlRZg/6+8RqyVt2tkB6++HiRH+tqfBzP6qSh46Nuc+mWxkytPd\n"
    "BhkrtcsxrifDLsQqmQJAKe/3fom6jw/Lar1RwG/b2lDptB3sZEhPZnT9fSE13R5p\n"
    "dELD2GRuyvDVVcm4Uym+sRzNIl5MlXZLy1/q1oDRZA==\n"
    "-----END RSA PRIVATE KEY-----\n";
static const char kIos1DevicePublicKey[] =
    "-----BEGIN RSA PUBLIC KEY-----\n"
    "MIGJAoGBALT7y2kzqVqwvi+z3piV2QUEI60ptG+j0H6ky3HgDVxR3FSCnbZem30M\n"
    "gnQuxpmupenCPf9FHkv0GwjbUdK9Jp6FFYYGqMsH2rzgCsJcZpMEXb8dcfTjskOH\n"
    "MSLsGOYYkGvexJGx8KyKkw9Z8c6zEFN5T/+uSuDnUaWI5x/UxY9NAgMBAAE=\n"
    "-----END RSA PUBLIC KEY-----\n";

static void seed_ios1_lockdown(const std::string& overlay) {
    // iPhone OS 2.x / iOS 3.x SpringBoard (SBLockdownManager) reads the same key and, with no EverRegistered, shows
    // "Waiting for activation" over Home until the phone registers on a network, which never happens here.
    const char v = profile::os().version[0];
    if ((v != '1' && v != '2' && v != '3') || profile::os().version[1] != '.') return;
    std::string dir = overlay + "/private/var/root/Library/Lockdown", path = dir + "/data_ark.plist";
    for (const char* d : {"/private", "/private/var", "/private/var/root", "/private/var/root/Library", "/private/var/root/Library/Lockdown"}) mkdir((overlay + d).c_str(), 0755);
    if (v == '1' || v == '2') for (auto [name, pem] : {std::pair<const char*, const char*>{"/device_private_key.pem", kIos1DevicePrivateKey}, {"/device_public_key.pem", kIos1DevicePublicKey}}) {
        std::string kp = dir + name;
        struct stat st;
        if (stat(kp.c_str(), &st) == 0) continue;   // a key lockdownd made on an earlier boot stays
        plat::replace_file(kp, pem, strlen(pem));
    }
    Value ark;
    bool keep = false;
    if (!plist::load(path, &ark, &keep) || ark.type != Type::Dict) {
        if (keep) return;
        ark = Value::dict();
    }
    const bool brick = v == '2' || !strcmp(profile::os().build, "3A101a");
    const char* kAct = "com.apple.mobile.lockdown_cache-ActivationState";
    if (is_true(ark.get("-SBLockdownEverRegisteredKey"))) {
        const Value* act = ark.get(kAct);
        // 2.x lockdownd's first boot writes -BrickState true, and SpringBoard then shows "Connect to iTunes". So does 1.1's
        // on the iPod touch (no baseband: its state function leaves the key to iTunes, which clears it at first sync).
        bool brick_ok = !brick || is_false(ark.get("-BrickState"));
        if (str_is(act, "Activated") && brick_ok) return;
    }   // false (a first boot's SpringBoard writes it) is put right too
    ark.set("-SBLockdownEverRegisteredKey", true);
    ark.set(kAct, "Activated");
    if (brick) ark.set("-BrickState", false);
    for (const char* d : {"/private", "/private/var", "/private/var/root", "/private/var/root/Library"}) mkdir((overlay + d).c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    plist::save(path, ark, Format::Xml);
}

#ifdef IOS_USER_GUEST_VD
#include "purplishvd.inc"
#include "purplishcam.inc"
#endif

// iPhone OS 1.x-3.x: the guest video decoder plugin (media/guest/purplishvd.c) at the paths VideoToolbox loads
// decoders from, over Apple's hardware-specific ones. Rewritten whenever it differs, so a new build replaces it.
static void seed_video_decoders(const std::string& overlay) {
#ifdef IOS_USER_GUEST_VD
    if (!profile::vt_plugins()) return;
    std::string dir = overlay;
    for (const char* d : {"/System", "/System/Library", "/System/Library/VideoDecoders"}) {
        dir = overlay + d;
        mkdir(dir.c_str(), 0755);
    }
    for (const char* name : {"H264H1.videodecoder", "MP4VH1.videodecoder"}) {
        std::string path = dir + "/" + name;
        bool same = false;
        if (FILE* f = fopen(path.c_str(), "rb")) {
            std::string cur(kPurplishVdSize + 1, '\0');
            same = fread(&cur[0], 1, cur.size(), f) == kPurplishVdSize && !memcmp(cur.data(), kPurplishVd, kPurplishVdSize);
            fclose(f);
        }
        if (same) continue;
        plat::replace_file(path, kPurplishVd, kPurplishVdSize, 0755);
    }
#else
    (void)overlay;
#endif
}

// The iPhone 5's gyro video stabilization (a GPU warp in mediaserverd) fails here, and back-camera video mode then
// restarts the session for ever: an overlay copy of AVCaptureSession.plist says the camera has none.
static void seed_no_stabilization(const std::string& root, const std::string& overlay) {
    std::string board = profile::dev().hw_model;
    if (board.size() > 2) board.resize(board.size() - 2);   // N41AP -> N41
    const std::string rel = "/System/Library/Frameworks/MediaToolbox.framework/" + board + "/AVCaptureSession.plist";
    struct stat st;
    if (!stat((overlay + rel).c_str(), &st)) return;
    Value pl;
    if (!plist::load(root + rel, &pl)) return;
    bool changed = false;
    auto array = [](Value* d, const char* key) -> Value* {
        Value* v = d ? d->get(key) : nullptr;
        return v && v->type == Type::Array ? v : nullptr;
    };
    if (Value* devs = array(&pl, "AVCaptureDevices"))
        for (Value& d : devs->a) {
            if (d.type != Type::Dict || !d.get("stabilizationSupported")) continue;
            d.set("stabilizationSupported", false);
            if (Value* formats = array(&d, "formats"))
                for (Value& f : formats->a) f.erase("SupportedStabilizationMethod");
            changed = true;
        }
    if (changed) save_copy(overlay, rel, pl);
}

// iPhone 6s front camera: the plist marks its Photo format QuadraHighResStillImageSupported (5 MP stills from a Bayer
// capture + an ISP bayer processing session, which the stand-in H6ISP plugin has not got: Celestial then configures the
// StillImageQuadra output 0x0 and mediaserverd dereferences the missing session). An overlay copy of
// AVCaptureSession.plist without the flag makes the front camera take its stills from the preview-size stream.
static void seed_no_quadra(const std::string& root, const std::string& overlay) {
    std::string board = profile::dev().hw_model;
    if (board.size() > 2) board.resize(board.size() - 2);   // N71AP -> N71
    const std::string rel = "/System/Library/Frameworks/MediaToolbox.framework/" + board + "/AVCaptureSession.plist";
    struct stat st;
    if (!stat((overlay + rel).c_str(), &st)) return;
    Value pl;
    if (!plist::load(root + rel, &pl)) return;
    bool changed = false;
    Value* devs = pl.get("AVCaptureDevices");
    if (devs && devs->type == Type::Array)
        for (Value& d : devs->a) {
            Value* ms = d.get("MultiStream");
            Value* fs = ms ? ms->get("AVCaptureDeviceFormats") : nullptr;
            if (!fs || fs->type != Type::Dict) continue;
            for (auto& [name, f] : fs->d)
                if (f.erase("QuadraHighResStillImageSupported")) changed = true;
        }
    if (changed) save_copy(overlay, rel, pl);
}

// iOS 6 camera: the guest capture plugin (media/guest/purplishcam.c) where Celestial loads the AppleH1CamIn one.
static void seed_camera_plugin(const std::string& root, const std::string& overlay) {
#ifdef IOS_USER_GUEST_VD
    if (profile::camera_plugin9()) {   // iPhone 6s, iOS 9: arm64 H6ISP stand-in, found through DYLD_VERSIONED_LIBRARY_PATH (proc.cpp)
        seed_no_quadra(root, overlay);
        // iOS 10: a Live Photo records a movie with the hardware video encoder, which is not there (mediaserverd faults in
        // BWVideoCompressorNode on the shutter). Camera starts with Live Photo off; 10.2 forces it on once unless marked.
        if (profile::ios10plus()) {
            const std::string prefs = overlay + "/private/var/mobile/Library/Preferences/com.apple.camera.plist";
            if (access(prefs.c_str(), F_OK) != 0)
                if (FILE* f = fopen(prefs.c_str(), "wb")) {
                    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
                          "<key>CAMUserPreferenceDesiredIrisMode</key><integer>0</integer>"
                          "<key>CAMUserPreferenceForcedLivePhotoOnTenTwo</key><true/></dict></plist>\n", f);
                    fclose(f);
                }
        }
        std::string dir = overlay;
        for (const char* d : {"/System", "/System/Library", "/System/Library/PurplishCam"}) { dir = overlay + d; mkdir(dir.c_str(), 0755); }
        std::string path = dir + "/H6ISP.mediacapture";
        if (FILE* f = fopen(path.c_str(), "rb")) {
            std::string cur(kPurplishCam9Size + 1, '\0');
            bool same = fread(&cur[0], 1, cur.size(), f) == kPurplishCam9Size && !memcmp(cur.data(), kPurplishCam9, kPurplishCam9Size);
            fclose(f);
            if (same) return;
        }
        plat::replace_file(path, kPurplishCam9, kPurplishCam9Size, 0755);
        return;
    }
    if (!profile::camera_plugin()) return;
    seed_no_stabilization(root, overlay);
    std::string dir = overlay;
    for (const char* d : {"/System", "/System/Library", "/System/Library/MediaCapture"}) {
        dir = overlay + d;
        mkdir(dir.c_str(), 0755);
    }
    std::string path = dir + "/H1ISP.mediacapture";
    if (FILE* f = fopen(path.c_str(), "rb")) {
        std::string cur(kPurplishCamSize + 1, '\0');
        bool same = fread(&cur[0], 1, cur.size(), f) == kPurplishCamSize && !memcmp(cur.data(), kPurplishCam, kPurplishCamSize);
        fclose(f);
        if (same) return;
    }
    plat::replace_file(path, kPurplishCam, kPurplishCamSize, 0755);
#else
    (void)root, (void)overlay;
#endif
}

// iOS 6: locationd's NMEA provider reads the host location from gps::kDevice (hid/gps.h). Its preferences are in
// mobile's com.apple.locationd domain (locationd writes LastSystemVersion there): NmeaDeviceName is set every boot,
// LocationServicesEnabled (the Settings > Privacy switch, normally turned on in Setup, which NOSETUP skips) only
// when absent, so a user's "off" stays; CompassIgnoreCalibration every boot. IOSUSER_NO_GPS=1 leaves the domain alone.
static void seed_location(const std::string& overlay) {
    if (getenv("IOSUSER_NO_GPS") || profile::os().version[0] != '6') return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.locationd.plist";
    Value d;
    bool keep = false;
    if (!plist::load(path, &d, &keep) || d.type != Type::Dict) {
        if (keep) return;
        d = Value::dict();
    }
    bool changed = !str_is(d.get("NmeaDeviceName"), gps::kDevice) || !d.get("LocationServicesEnabled") ||
                   !is_true(d.get("CompassIgnoreCalibration"));
    if (changed) {
        d.set("NmeaDeviceName", gps::kDevice);
        // The compass service (hid/, CMHIDCompass) gets the host's field already calibrated by its CoreMotion, so
        // locationd's own calibrator (which wants a figure-eight first and shows "Compass Interference" until then)
        // is skipped.
        d.set("CompassIgnoreCalibration", true);
        if (!d.get("LocationServicesEnabled")) d.set("LocationServicesEnabled", true);
        for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
        mkdir(dir.c_str(), 0755);
        plist::save(path, d, Format::Binary);
    }
}

// iOS 6 GeoServices picks each service URL from a built-in pair by MobileGestalt InternalBuild (ReleaseType in
// SystemVersion.plist): internal builds use Apple's test hosts (https://gsp17-3-ssl.apple.com, NXDOMAIN now). The
// iPhone/Mac apps mark the overlay internal for unsigned App Store bags (apprt/shared/ipa_server.cpp), so geod asked
// for japan-s3-resources there and never reached the Maps stand-in (net/maps.h). The com.apple.GEO user default of the
// same key wins over both ([GEOConfiguration defaultForKey:defaultValue:]); it is set to the production URL, which is
// what a non-internal build uses anyway. Written every boot; PURPLISH_MAPS=0 / IOSUSER_MAPS=0 leaves it alone.
static void seed_geo_urls(const std::string& overlay) {
    if (profile::os().version[0] != '6') return;
    for (const char* e : {"PURPLISH_MAPS", "IOSUSER_MAPS"})
        if (const char* v = getenv(e); v && !strcmp(v, "0")) return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.GEO.plist";
    Value d;
    bool keep = false;
    if (!plist::load(path, &d, &keep) || d.type != Type::Dict) {
        if (keep) return;
        d = Value::dict();
    }
    bool changed = false;
    auto set = [&](const char* k, const char* v) {
        if (!str_is(d.get(k), v)) { d.set(k, v); changed = true; }
    };
    set("GEOVoltaireResourceManifestURL", "http://gspa21.ls.apple.com/config/prod-resources-%@%@-20");
    set("GEOVoltaireSearchAttributionManifestURL", "http://gspa21.ls.apple.com/config/search-attribution-1");
    set("GEOLocalizedCategoriesURL", "http://gspa21.ls.apple.com/config/com.apple.GEO.BusinessLocalizedCategories-1.plist");
    // Search, completions and geocoding are protobuf POSTs (PBRequester) to https://gsp-ssl.ls.apple.com, which the
    // guest cannot trust any more; the stand-in answers them over plain HTTP (net/maps.h).
    set("GEOVoltaireSearchURL", "http://gspa21.ls.apple.com/search.arpc");
    set("GEOVoltaireCompletionsURL", "http://gspa21.ls.apple.com/auto_complete.arpc");
    set("GEOForwardGeocoderURL", "http://gspa21.ls.apple.com/fwdgeo.arpc");
    set("GEOReverseGeocoderURL", "http://gspa21.ls.apple.com/revgeo.arpc");
    set("GEONetworkDefaultsURL", "https://configuration.apple.com/configurations/pep/config/geo/networkDefaults-5.plist");
    if (changed) {
        for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
        mkdir(dir.c_str(), 0755);
        plist::save(path, d, Format::Binary);
    }
}

// iOS 5 / 6 Siri: point assistantd at the ACE stand-in (net/siri.h). Mobile's com.apple.assistant domain
// (AssistantServices ADPreferences) holds "Server Override" (iOS 6: the ACE base URL instead of
// https://guzzoni.apple.com; assistantd only accepts hosts under apple.com, so the name stays and its DNS answer
// is rewritten) and "Authentication Disabled" (skip the session certificate / validation handshake the real
// server ran). Per account ("Accounts" -> id -> dict) the same flag, and on iOS 5, which has no Server Override,
// the account's "Hostname". Written every boot; PURPLISH_SIRI=0 / IOSUSER_SIRI=0 leaves the domain alone.
static void seed_assistant(const std::string& overlay) {
    const char v = profile::os().version[0];
    if ((v != '5' && v != '6') || profile::os().version[1] != '.') return;
    for (const char* e : {"PURPLISH_SIRI", "IOSUSER_SIRI"})
        if (const char* x = getenv(e); x && !strcmp(x, "0")) return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.assistant.plist";
    Value d;
    bool keep = false;
    if (!plist::load(path, &d, &keep) || d.type != Type::Dict) {
        if (keep) return;
        d = Value::dict();
    }
    static const char* const kUrl = "http://guzzoni.apple.com:4443";
    bool changed = false;
    auto set = [&](Value& m, const char* k, const Value& val) {
        const Value* cur = m.get(k);
        if (!cur || !(*cur == val)) { m.set(k, val); changed = true; }
    };
    set(d, "Authentication Disabled", true);
    if (v == '6') set(d, "Server Override", kUrl);
    Value* accts = d.get("Accounts");
    if (v == '5' && (!accts || accts->type != Type::Dict || accts->d.empty())) {
        // iOS 5 keeps the account in memory (Hostname defaulting to https://guzzoni.apple.com, TLS) until a session
        // succeeds: start it with one that has our Hostname. assistantd creates the assistant (CreateAssistant).
        static const char* const kId = "5C1D0000-5A5E-4D1D-9A11-000000000001";
        Value a = Value::dict(), m = Value::dict();
        a.set("Hostname", kUrl);
        a.set("Authentication Disabled", true);
        m.set(kId, a);
        d.set("Accounts", m);
        d.set("Active Account", kId);
        changed = true;
    } else if (accts && accts->type == Type::Dict) {
        for (auto& [id, a] : accts->d)
            if (a.type == Type::Dict) {
                set(a, "Authentication Disabled", true);
                if (v == '5') set(a, "Hostname", kUrl);
            }
    }
    if (changed) {
        for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
        mkdir(dir.c_str(), 0755);
        plist::save(path, d, Format::Binary);
    }
}

#ifdef SEED_SQLITE
#include "truststore.inc"
#endif

// iOS 6: the roots securityd trusts are built into its binary (183 of them, from early 2013): most have expired or
// been distrusted since, and the roots today's servers chain to (ISRG Root X1, DigiCert Global Root G2, ...) are
// missing. securityd also trusts the certificates in its trust settings store, /var/Keychains/TrustStore.sqlite3
// (where configuration profiles put their roots); a row with an empty settings array is an anchor for every policy.
// Apple's current root list (tools/truststore) is merged into that store every boot: rows already there (by sha1)
// are kept, so the user's own roots stay. The built-in roots stay trusted too (they cannot be removed from here).
// PURPLISH_ROOTCA=0 / IOSUSER_ROOTCA=0 skips the merge (rows added before stay).
static void seed_truststore(const std::string& overlay) {
#ifdef SEED_SQLITE
    if (profile::os().version[0] != '6') return;
    for (const char* e : {"PURPLISH_ROOTCA", "IOSUSER_ROOTCA"})
        if (const char* v = getenv(e); v && !strcmp(v, "0")) return;
    for (const char* d : {"/private", "/private/var"}) mkdir((overlay + d).c_str(), 0755);
    const std::string dir = overlay + "/private/var/Keychains", path = dir + "/TrustStore.sqlite3";
    mkdir(dir.c_str(), 0755);
    struct stat st;
    const bool existed = stat(path.c_str(), &st) == 0;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        fprintf(stderr, "[seed] TrustStore: open failed: %s\n", db ? sqlite3_errmsg(db) : "?");
        sqlite3_close(db);
        return;
    }
    if (!existed) chmod(path.c_str(), 0600);
    // securityd's own schema (SecTrustStoreServer), so it accepts a store it did not create.
    sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS tsettings(sha1 BLOB NOT NULL DEFAULT '',subj BLOB NOT NULL DEFAULT '',"
                     "tset BLOB,data BLOB,PRIMARY KEY(sha1));CREATE INDEX IF NOT EXISTS isubj ON tsettings(subj);",
                 nullptr, nullptr, nullptr);
    static const char kTset[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<array/>\n</plist>\n";
    sqlite3_stmt* ins = nullptr;
    int added = 0;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO tsettings(sha1,subj,tset,data) VALUES(?,?,?,?)", -1, &ins, nullptr) == SQLITE_OK) {
        sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
        for (const RootCa& r : kRootCAs) {
            sqlite3_bind_blob(ins, 1, r.sha1, 20, SQLITE_STATIC);
            sqlite3_bind_blob(ins, 2, r.subj, (int)r.subj_len, SQLITE_STATIC);
            sqlite3_bind_blob(ins, 3, kTset, (int)sizeof(kTset) - 1, SQLITE_STATIC);
            sqlite3_bind_blob(ins, 4, r.der, (int)r.der_len, SQLITE_STATIC);
            if (sqlite3_step(ins) == SQLITE_DONE) added += sqlite3_changes(db);
            sqlite3_reset(ins);
        }
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        sqlite3_finalize(ins);
    }
    if (added) fprintf(stderr, "[seed] TrustStore: %d root certificates added\n", added);
    sqlite3_close(db);
#else
    (void)overlay;
#endif
}

#ifdef SEED_SQLITE
#include "kern/activation_identity.inc"
// One keychain row in securityd's iOS 6 format (keychain-2(-debug).db, tversion 5). Blob columns hold the SHA-1
// of the attribute value; the full attribute dictionary is a binary plist in `data`, sealed as ks_encrypt_data
// does: u32 version 2, u32 class (6 = "ak"), u32 wrapped-key length, the wrapped key (our AppleKeyStore's wrap,
// kern/iokit/registry.cpp: 8 bytes 0xA6 + the 32-byte key), then AES-256-GCM (no IV) ciphertext and 16-byte tag.
struct KcCol { const char* name; Value v; };
static bool kc_insert(sqlite3* db, const char* table, const std::vector<KcCol>& cols) {
    Value d = Value::dict();
    for (const KcCol& c : cols) d.set(c.name, c.v);
    std::string pl;
    if (!plist::write(d, Format::Binary, &pl)) return false;
    uint8_t key[32];
    arc4random_buf(key, sizeof key);
    const size_t n = pl.size();
    std::vector<uint8_t> blob(12 + 40 + n + 16);
    const uint32_t hdr[3] = {2, 6, 40};
    memcpy(blob.data(), hdr, 12);
    memset(blob.data() + 12, 0xA6, 8);
    memcpy(blob.data() + 20, key, 32);
    uint8_t tag[16];
    if (!plat::crypto::aes_gcm_encrypt(key, 32, nullptr, 0, nullptr, 0, pl.data(), blob.data() + 52, n, tag)) return false;
    memcpy(blob.data() + 52 + n, tag, sizeof tag);

    std::string names, qs;
    for (const KcCol& c : cols) {
        if (!strcmp(c.name, "v_Data")) continue;
        names += c.name, names += ',', qs += "?,";
    }
    std::string sql = std::string("INSERT INTO ") + table + "(" + names + "data) VALUES(" + qs + "?)";
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return false;
    int i = 1;
    for (const KcCol& c : cols) {
        if (!strcmp(c.name, "v_Data")) continue;
        if (c.v.type == Type::Integer) {
            sqlite3_bind_int64(s, i++, c.v.i);
        } else if (c.v.type == Type::Bool) {
            sqlite3_bind_int(s, i++, c.v.b ? 1 : 0);
        } else if (c.v.type == Type::Date) {
            sqlite3_bind_double(s, i++, c.v.r);
        } else if (!strcmp(c.name, "agrp") || !strcmp(c.name, "pdmn")) {   // the two TEXT columns, stored as is
            sqlite3_bind_text(s, i++, c.v.s.c_str(), -1, SQLITE_TRANSIENT);
        } else {   // blob attribute (data or a string as UTF-8): its SHA-1
            uint8_t h[plat::crypto::kSha1Len];
            plat::crypto::sha1(c.v.s.data(), c.v.s.size(), h);
            sqlite3_bind_blob(s, i++, h, sizeof h, SQLITE_TRANSIENT);
        }
    }
    sqlite3_bind_blob(s, i, blob.data(), (int)blob.size(), SQLITE_TRANSIENT);
    bool ok = sqlite3_step(s) == SQLITE_DONE;
    sqlite3_finalize(s);
    return ok;
}
#endif

// iOS 6: an activation identity in the keychain. lockdownd only gets one from an Apple-signed activation record
// (handle_activate -> store_identity); hacktivated (dev board N90DEV, see sysctl.cpp) it finds none, so
// _load_activation_keypair makes a bare key pair and DeviceCertificate stays unset. apsd's lockdown_copy_identity
// (DeviceCertificate + ActivationPrivateKey from lockdownd) then returns NULL, apsd has no identity, and SpringBoard
// shows "Connect to iTunes to Use Push Notifications" (SBRemoteNotificationNeedIdentityAlert) when an app registers
// for push. lockdownd reads the identity at start up with SecItemCopyMatching (class identity, access group
// lockdown-identities, label com.apple.lockdown.identity.activation): a cert row and a private key row joined by
// public key hash (cert pkhh = key klbl). Seeded here with a fixed self-signed identity (activation_identity.inc)
// when absent. The keychain is securityd's to create: on a brand-new overlay this runs from the next boot on.
// Push itself still does not work (Apple's courier rejects the certificate); only the alert goes.
// IOSUSER_NO_ACTIVATION_IDENTITY=1 skips it (an identity added before stays).
static void seed_activation_identity(const std::string& overlay) {
#ifdef SEED_SQLITE
    if (profile::os().version[0] != '6') return;
    if (const char* v = getenv("IOSUSER_NO_ACTIVATION_IDENTITY"); v && !strcmp(v, "1")) return;
    const std::string path = overlay + "/private/var/Keychains/keychain-2-debug.db";
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) { sqlite3_close(db); return; }
    static const char kLabel[] = "com.apple.lockdown.identity.activation", kGroup[] = "lockdown-identities";
    uint8_t lh[plat::crypto::kSha1Len];
    plat::crypto::sha1(kLabel, strlen(kLabel), lh);
    // Present (ours or a real one) when a cert with the label exists in the group.
    sqlite3_stmt* q = nullptr;
    bool have = true;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM cert WHERE labl=? AND agrp=?", -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(q, 1, lh, sizeof lh, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, kGroup, -1, SQLITE_STATIC);
        have = sqlite3_step(q) == SQLITE_ROW;
        sqlite3_finalize(q);
    }
    if (have) { sqlite3_close(db); return; }

    const uint8_t* c = kActIdentityCert;
    // Offsets into the certificate (openssl asn1parse): serial content 15..35, issuer Name content 52..82, subject
    // Name content 116..146, subject key id = SHA-1 of the RSAPublicKey (the public key hash) at 323..343.
    auto data = [](const uint8_t* p, size_t n) { return Value::data(p, n); };
    const Value cert = data(c, kActIdentityCert_len), keyd = data(kActIdentityKey, kActIdentityKey_len);
    const Value slnr = data(c + 15, 20), issr = data(c + 52, 30), subj = data(c + 116, 30), pkh = data(c + 323, 20);
    const Value empty = data(nullptr, 0), labl = kLabel, agrp = kGroup;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const Value now = Value::date((double)ts.tv_sec - kEpoch2001 + ts.tv_nsec * 1e-9), zero = Value::date(0);
    auto n = [](int v) { return Value(v); };
    const Value T = true, F = false;
    std::vector<KcCol> crow = {
        {"cdat", now}, {"mdat", now}, {"ctyp", n(3)}, {"cenc", n(3)}, {"labl", labl}, {"subj", subj}, {"issr", issr},
        {"slnr", slnr}, {"skid", pkh}, {"pkhh", pkh}, {"agrp", agrp}, {"pdmn", "ak"}, {"v_Data", cert}};
    std::vector<KcCol> krow = {
        {"cdat", now}, {"mdat", now}, {"kcls", n(1)}, {"labl", labl}, {"perm", T}, {"priv", T}, {"modi", T},
        {"klbl", pkh}, {"atag", empty}, {"crtr", n(0)}, {"type", n(42)}, {"bsiz", n(1024)}, {"esiz", n(1024)},
        {"sdat", zero}, {"edat", zero}, {"sens", F}, {"asen", F}, {"extr", T}, {"next", F}, {"encr", F}, {"decr", T},
        {"drve", T}, {"sign", T}, {"vrfy", F}, {"snrc", F}, {"vyrc", F}, {"wrap", F}, {"unwp", T},
        {"agrp", agrp}, {"pdmn", "ak"}, {"v_Data", keyd}};
    sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
    bool ok = kc_insert(db, "cert", crow) && kc_insert(db, "keys", krow);
    sqlite3_exec(db, ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
    fprintf(stderr, "[seed] keychain: activation identity %s\n", ok ? "added" : "NOT added");
    sqlite3_close(db);
#else
    (void)overlay;
#endif
}

// iOS 3.1.3: the same identity, for boot time. Its lockdownd (7E18) looks for the activation key pair only in the
// keychain (load_identity: SecItemCopyMatching, same class, label and group as on iOS 6) and saves one only from an
// Apple-signed activation record. Hacktivated it finds none, so _load_activation_keypair makes an RSA-1024 pair on
// every boot and never keeps it: 1.4 to 4.8 G guest instructions, most of the boot. An activated device has the identity.
// keychain-2-debug.db is tversion 3 here: attributes are stored as they are (strings as TEXT, data as BLOB; securityd
// compares them that way) and only the value is sealed, as IV(16) + value + SHA-1(value) + PKCS#7 padding. securityd
// encrypts that with the device's UID key 0x835 through IOAESAccelerator; with no such service (kern/iokit, before
// iOS 9) it stores it in the clear and calls the file "-debug". On a brand-new overlay this runs from the next boot on.
#ifdef SEED_SQLITE
static bool kc3_insert(sqlite3* db, const char* table, const std::vector<KcCol>& cols, const unsigned char* val, size_t len) {
    std::string blob(16, '\0');
    arc4random_buf(blob.data(), 16);
    blob.append((const char*)val, len);
    uint8_t h[plat::crypto::kSha1Len];
    plat::crypto::sha1(val, len, h);
    blob.append((const char*)h, sizeof h);
    const size_t pad = 16 - blob.size() % 16;
    blob.append(pad, (char)pad);

    std::string names, qs;
    for (const KcCol& c : cols) names += c.name, names += ',', qs += "?,";
    std::string sql = std::string("INSERT INTO ") + table + "(" + names + "data) VALUES(" + qs + "?)";
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return false;
    int i = 1;
    for (const KcCol& c : cols) {
        if (c.v.type == Type::Integer) sqlite3_bind_int64(s, i++, c.v.i);
        else if (c.v.type == Type::String) sqlite3_bind_text(s, i++, c.v.s.data(), (int)c.v.s.size(), SQLITE_TRANSIENT);
        else sqlite3_bind_blob(s, i++, c.v.s.data(), (int)c.v.s.size(), SQLITE_TRANSIENT);
    }
    sqlite3_bind_blob(s, i, blob.data(), (int)blob.size(), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(s) == SQLITE_DONE;
    sqlite3_finalize(s);
    return ok;
}
#endif

static void seed_activation_identity_ios3(const std::string& overlay) {
#ifdef SEED_SQLITE
    if (strcmp(profile::os().build, "7E18")) return;
    if (const char* v = getenv("IOSUSER_NO_ACTIVATION_IDENTITY"); v && !strcmp(v, "1")) return;
    const std::string path = overlay + "/private/var/Keychains/keychain-2-debug.db";
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) { sqlite3_close(db); return; }
    auto has_row = [&](const char* sql) {   // true on any error too: then nothing is written
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &q, nullptr) != SQLITE_OK) return true;
        const int rc = sqlite3_step(q);
        sqlite3_finalize(q);
        return rc != SQLITE_DONE;
    };
    // An identity already there (ours or a real one) stays.
    if (has_row("SELECT 1 FROM tversion WHERE version<>3") ||
        has_row("SELECT 1 FROM cert WHERE labl='com.apple.lockdown.identity.activation' AND agrp='lockdown-identities'")) {
        sqlite3_close(db);
        return;
    }
    const uint8_t* c = kActIdentityCert;   // offsets: seed_activation_identity
    auto data = [](const uint8_t* p, size_t n) { return Value::data(p, n); };
    auto n = [](int v) { return Value(v); };
    const Value pkh = data(c + 323, 20), labl = "com.apple.lockdown.identity.activation", agrp = "lockdown-identities";
    const std::vector<KcCol> crow = {
        {"ctyp", n(3)}, {"cenc", n(3)}, {"labl", labl}, {"subj", data(c + 116, 30)}, {"issr", data(c + 52, 30)},
        {"slnr", data(c + 15, 20)}, {"skid", pkh}, {"pkhh", pkh}, {"agrp", agrp}};
    const std::vector<KcCol> krow = {
        {"kcls", n(1)}, {"labl", labl}, {"perm", n(1)}, {"priv", n(1)}, {"modi", n(1)}, {"klbl", pkh}, {"type", n(42)},
        {"bsiz", n(1024)}, {"esiz", n(1024)}, {"sens", n(0)}, {"asen", n(0)}, {"extr", n(1)}, {"next", n(0)},
        {"encr", n(0)}, {"decr", n(1)}, {"drve", n(1)}, {"sign", n(1)}, {"vrfy", n(0)}, {"snrc", n(0)}, {"vyrc", n(0)},
        {"wrap", n(0)}, {"unwp", n(1)}, {"agrp", agrp}};
    sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
    const bool ok = kc3_insert(db, "cert", crow, c, kActIdentityCert_len) &&
                    kc3_insert(db, "keys", krow, kActIdentityKey, kActIdentityKey_len);
    sqlite3_exec(db, ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
    fprintf(stderr, "[seed] keychain: activation identity %s\n", ok ? "added" : "NOT added");
    sqlite3_close(db);
#else
    (void)overlay;
#endif
}

// iOS 9: activation without Apple's server, by Apple's own path for development devices. mobileactivationd asks
// MobileGestalt "ShouldHactivate" and, when true, short-circuits the activation state to Activated ("Hactivation is
// enabled"). The answer comes from MobileGestalt's per-board table (false for every shipping board), but a cached
// answer wins: the guest-written cache plist's CacheExtra dictionary, keyed by the obfuscated question name
// (base64 of MD5("MGCopyAnswer" + name), first 22 characters). The cache is MobileGestalt's to build and validate
// (version, UUID, data checksum), so the answer is added once it exists: the priming boot writes it, every later boot
// starts activated. IOSUSER_NO_HACTIVATE=1 skips it (an answer added before stays).
// The cache file: iOS 10 moved it into MobileGestalt's system group container (the priming boot makes it).
static std::string mg_cache_path(const std::string& overlay) {
    if (profile::ios10plus())
        return overlay + "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/"
                         "com.apple.MobileGestalt.plist";
    return overlay + "/private/var/mobile/Library/Caches/com.apple.MobileGestalt.plist";
}
// The format CoreFoundation would report for these bytes, so that a rewrite keeps it. false for old-style text,
// which it reads but cannot write: such a file is left alone.
static bool load_cache(const std::string& path, Value* out, Format* f) {
    std::string b;
    if (plat::read_whole(path, &b) || !plist::parse(b.data(), b.size(), out)) return false;
    if (b.rfind("bplist", 0) == 0) return *f = Format::Binary, true;
    const size_t at = b.find_first_not_of(" \t\r\n", b.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0);
    const bool utf16 = b.rfind("\xFF\xFE", 0) == 0 || b.rfind("\xFE\xFF", 0) == 0;
    return *f = Format::Xml, utf16 || (at != std::string::npos && b[at] == '<');
}
static void seed_ios9_hactivate(const std::string& overlay) {
    if (!profile::ios9plus()) return;
    if (const char* v = getenv("IOSUSER_NO_HACTIVATE"); v && !strcmp(v, "1")) return;
    const std::string path = mg_cache_path(overlay);
    Value pl;
    Format fmt;
    if (!load_cache(path, &pl, &fmt)) return;
    const char* kKey = "a6vjPkzcRjrsXmniFsm0dg";   // ShouldHactivate
    Value* extra = pl.get("CacheExtra");
    if (extra && extra->type == Type::Dict && !is_true(extra->get(kKey))) {
        extra->set(kKey, true);
        if (plist::save(path, pl, fmt)) fprintf(stderr, "[seed] MobileGestalt: ShouldHactivate cached\n");
    }
}

// iOS 7+ boot logo colour: ProgressUI asks MobileGestalt DeviceColorMapPolicy (1 = black logo on white, the
// white/silver/gold phones), which MobileGestalt reads from the DeviceTree's product/device-color-policy
// (iokit/registry.cpp, IOSUSER_DEVICE_COLOR_POLICY from the app's colour pick). The answer is cached in the overlay's
// MobileGestalt cache on the first boot, so a later colour change kept the old screen (a CacheExtra answer does not
// win for this key). The policy the cache was built with is kept in CacheExtra (obfuscated key, as
// seed_ios9_hactivate); when it differs, CacheData goes and MobileGestalt rebuilds it from the DeviceTree.
static void seed_device_color(const std::string& overlay) {
    if (!profile::ios7plus()) return;
    const char* e = getenv("IOSUSER_DEVICE_COLOR_POLICY");
    if (!e || !*e) return;
    const int want = (int)strtol(e, nullptr, 0);
    const std::string path = mg_cache_path(overlay);
    Value pl;
    Format fmt;
    if (!load_cache(path, &pl, &fmt)) return;   // no cache yet: MobileGestalt reads the DeviceTree
    const char* kKey = "87sSAh2rboMI2TDvFBimkg";   // DeviceColorMapPolicy
    Value* extra = pl.get("CacheExtra");
    if (extra && extra->type == Type::Dict) {
        const int have = int_of(extra->get(kKey), -1);
        if (have != want) {
            extra->set(kKey, want);
            pl.erase("CacheData");
            if (plist::save(path, pl, fmt))
                fprintf(stderr, "[seed] MobileGestalt: DeviceColorMapPolicy %d -> %d (cache data dropped)\n", have, want);
        }
    }
}

// iOS 10: a MobileGestalt cache built while the DeviceTree still handed out iBoot templates as text (before
// iokit/registry.cpp turned them into zero bytes) keeps their answers, among them no Wi-Fi capability (no Wi-Fi row in
// Settings, no Wi-Fi bars). Such a cache shows the template in CacheExtra's RegulatoryModelNumber ("syscfg/RMd#/0x20");
// then CacheData goes and MobileGestalt rebuilds the whole cache from the DeviceTree on the next query.
static void seed_ios10_dt_templates(const std::string& overlay) {
    if (!profile::ios10plus()) return;
    const std::string path = mg_cache_path(overlay);
    Value pl;
    Format fmt;
    if (!load_cache(path, &pl, &fmt)) return;
    Value* extra = pl.get("CacheExtra");
    const Value* rmd = extra ? extra->get("97JDvERpVwO+GHtthIh7hA") : nullptr;
    if (rmd && rmd->type == Type::String && rmd->s.rfind("syscfg/", 0) == 0) {
        pl.erase("CacheData");
        if (plist::save(path, pl, fmt))
            fprintf(stderr, "[seed] MobileGestalt: cache built from DeviceTree templates (cache data dropped)\n");
    }
}

// iOS 8+ lock screen: SpringBoard shows its internal-install legal notice (strings from a SpringBoard-Internal table
// customer builds lack, so the raw INTERNAL_INSTALL_LEGAL_* keys scroll under "slide to unlock") when MobileGestalt
// says apple-internal-install and the lock screen default SBShowLegalTextOnLockScreen is on (13G36 SpringBoard
// 0x41c29e..0x41c436). The iPhone and Mac apps mark the overlay internal (ReleaseType Internal, for unsigned store
// bags: apprt/shared/ipa_server.cpp), so 8.0 and 9.3.5 showed it there; the default goes off here (only when the key
// is absent, so a set value stays).
static void seed_no_legal_text(const std::string& overlay) {
    if (!profile::ios8plus()) return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.springboard.plist";
    Value d;
    bool keep = false;
    if (plist::load(path, &d, &keep)) {
        if (d.type != Type::Dict) return;   // not a dictionary: leave it to cfprefsd
        if (d.get("SBShowLegalTextOnLockScreen")) return;
    } else {
        if (keep) return;
        d = Value::dict();
    }
    d.set("SBShowLegalTextOnLockScreen", false);
    for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    plist::save(path, d, Format::Binary);
}

void seed_overlay(const std::string& root, const std::string& overlay) {
    if (overlay.empty()) return;
    seed_disks(overlay);
    seed_timezone(root, overlay);
    // iPhone OS 1.x: launchctl binds launchd's job sockets itself and never creates parent directories; lockdownd's is
    // /var/run/lockdown/localcomm (the rootfs's /private/var has no run/lockdown). Before binding, its boot cleanup
    // remove()s every entry of /var/run, which keeps a directory that is not empty: on a phone the socket file left
    // by the previous boot keeps lockdown/. Seed that state (an empty stale localcomm, which launchctl unlinks before
    // bind); without it the check-in has no socket, lockdownd exits 1 and SpringBoard waits for it forever.
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') {
        mkdir((overlay + "/private").c_str(), 0755);
        mkdir((overlay + "/private/var").c_str(), 0755);
        mkdir((overlay + "/private/var/run").c_str(), 0775);
        mkdir((overlay + "/private/var/run/lockdown").c_str(), 0755);
        std::string stale = overlay + "/private/var/run/lockdown/localcomm";
        struct stat st;
        if (lstat(stale.c_str(), &st) != 0)
            if (FILE* f = fopen(stale.c_str(), "w")) fclose(f);
        // The media tree a restore leaves under root's home (1.x apps run as root). Without iTunes_Control the
        // iPod app stays blank (no tab bar, no "No Content" page).
        for (const char* d : {"/private/var/root", "/private/var/root/Media", "/private/var/root/Media/iTunes_Control",
                              "/private/var/root/Media/iTunes_Control/iTunes", "/private/var/root/Media/iTunes_Control/Music"})
            mkdir((overlay + d).c_str(), 0755);
    }
    seed_ios1_lockdown(overlay);
    seed_itdbprep(root, overlay);
    seed_fairplayd(root, overlay);
    seed_no_telephony(root, overlay);
    seed_no_legal_text(overlay);
    seed_ios40_gscap(overlay);
    if ((getenv("PURPLISH_SCREEN") || getenv("PURPLISH_SCREEN_ADAPTIVE")) && !strncmp(profile::os().version, "6.", 2)) seed_screen_dims(overlay);
    seed_ios2_carrier_label(root, overlay);
    seed_video_decoders(overlay);
    seed_camera_plugin(root, overlay);
    seed_location(overlay);
    seed_geo_urls(overlay);
    seed_assistant(overlay);
    seed_truststore(overlay);
    seed_activation_identity(overlay);
    seed_activation_identity_ios3(overlay);
    seed_ios9_hactivate(overlay);
    seed_device_color(overlay);
    seed_ios10_dt_templates(overlay);
}

}  // namespace kern

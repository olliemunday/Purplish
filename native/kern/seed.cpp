// Host-side state written into the overlay at startup (each item only when absent, so a reused
// overlay keeps what the guest changed): fake disk nodes, the guest time zone.
#include "kern/seed.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include <CoreFoundation/CoreFoundation.h>

#include "kern/vfs.h"
#include "profile/profile.h"

namespace kern {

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
    if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(img, 1, sizeof img, f); fclose(f); }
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
    std::string link = overlay + "/private/var/db/timezone/localtime";
    struct stat st;
    if (lstat(link.c_str(), &st) == 0) return;
    std::string name;
    char buf[1024];
    ssize_t n = readlink("/etc/localtime", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        std::string t = buf;
        size_t z = t.find("zoneinfo/");
        if (z != std::string::npos) name = t.substr(z + 9);
    }
    if (name.empty() || stat((root + "/usr/share/zoneinfo/" + name).c_str(), &st) != 0) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        long h = lt.tm_gmtoff / 3600;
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
    if (FILE* f = fopen(path.c_str(), "w")) { fwrite(kPlist, 1, sizeof kPlist - 1, f); fclose(f); }
}

// iOS 6 SpringBoard takes the device capabilities from SpringBoard.app/<hw.model>.plist
// (N90AP.plist) and writes them to the GSCapabilities shm file on every boot. N90AP says
// telephony = true, so with no baseband the status bar sits at "Searching…". An overlay copy
// with telephony = false makes SBTelephonyManager's cellularRadioCapabilityIsActive NO: the
// carrier slot shows the model name ("iPhone"), like a Wi-Fi-only device, next to the Wi-Fi bars.
// any-telephony stays true, so Phone and Messages stay on the Home screen.
// Written when absent; IOSUSER_TELEPHONY=1 leaves the stock plist.
static void seed_no_telephony(const std::string& root, const std::string& overlay) {
    if (getenv("IOSUSER_TELEPHONY") || atoi(profile::os().version) < 4) return;
    std::string rel = std::string("/System/Library/CoreServices/SpringBoard.app/") + profile::dev().hw_model + ".plist";
    std::string dir = overlay + "/System/Library/CoreServices/SpringBoard.app", path = overlay + rel;
    struct stat st;
    if (stat(path.c_str(), &st) == 0) return;
    FILE* f = fopen((root + rel).c_str(), "rb");
    if (!f) return;
    std::string buf;
    char tmp[16384];
    for (size_t n; (n = fread(tmp, 1, sizeof tmp, f)) > 0;) buf.append(tmp, n);
    fclose(f);
    CFDataRef in = CFDataCreate(nullptr, (const UInt8*)buf.data(), (CFIndex)buf.size());
    CFPropertyListFormat fmt = kCFPropertyListBinaryFormat_v1_0;
    CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, in, kCFPropertyListMutableContainers, &fmt, nullptr);
    CFRelease(in);
    if (!pl) return;
    CFMutableDictionaryRef caps = CFGetTypeID(pl) == CFDictionaryGetTypeID()
        ? (CFMutableDictionaryRef)CFDictionaryGetValue((CFDictionaryRef)pl, CFSTR("capabilities")) : nullptr;
    if (caps && CFGetTypeID(caps) == CFDictionaryGetTypeID()) {
        CFDictionarySetValue(caps, CFSTR("telephony"), kCFBooleanFalse);
        if (CFDataRef out = CFPropertyListCreateData(nullptr, pl, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            for (const char* d : {"/System", "/System/Library", "/System/Library/CoreServices"}) mkdir((overlay + d).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
            CFRelease(out);
        }
    }
    CFRelease(pl);
}

void seed_overlay(const std::string& root, const std::string& overlay) {
    if (overlay.empty()) return;
    seed_disks(overlay);
    seed_timezone(root, overlay);
    seed_itdbprep(root, overlay);
    seed_no_telephony(root, overlay);
}

}  // namespace kern

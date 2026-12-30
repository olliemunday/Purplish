// Loopback HTTP server that lets iOS's own App Store pipeline install queued IPAs (shared by apprt/mac and apprt/ios).
//
// Guest sockets are host sockets, so the guest reaches this at 127.0.0.1. appinstalld (apprt/ios/guest) reads the
// manifest from here, builds an SSDownload ("software" kind) from it and adds it to an SSDownloadQueue. Then
// itunesstored downloads the IPA, SpringBoard shows the placeholder icon with its progress bar, and itunesstored
// installs the app through installd. The IPA is served from the overlay's Media/Purplish/work/.
//
// Paths (<name> = the IPA's file name in work/, percent-encoded by the guest):
//   GET /m/<name>   itms-services manifest (XML plist) made from the IPA's Info.plist
//   GET /i/<name>   the IPA itself (Range supported; paced so SpringBoard's progress bar visibly moves)
//   GET /c/<name>   the app icon (raw PNG from the IPA), the placeholder's display-image
//   GET /bag.xml    a minimal unsigned URL bag for itunesstored (see ipa_server_seed_prefs)
// Side files the guest reads, in work/: .<name>.info ("<bundle id>\t<bundle version>\t<title>\n", written when the
// manifest is served) and .<name>.fetched (written when the IPA download starts).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Starts the server once (later calls only change the work dir). Returns "http://127.0.0.1:<port>", or "" if it
// could not listen.
std::string ipa_server_start(const std::string& work_dir);
// Back in the foreground: listen again (iOS may have reclaimed the listener while the app was suspended).
void ipa_server_resume();

// Points itunesstored's bag URL override (InitiateSessionURL) at GET /bag.xml and sets UnsignedBags, in the overlay's
// mobile preferences. `base` is this server's "http://127.0.0.1:<port>". Call before iOS boots.
void ipa_server_seed_prefs(const std::string& overlay, const std::string& base);

// Shadows SystemVersion.plist in the overlay with ReleaseType=Internal (copied from `rootfs`), so MobileGestalt reports
// an internal build and itunesstored accepts the unsigned bag from ipa_server_seed_prefs. Device-independent. Call
// before iOS boots.
void ipa_server_seed_internal_build(const std::string& overlay, const std::string& rootfs);
// True when the Mach-O at path has no armv7 slice (iPhone 3G / 2G rootfs): its guest helpers must be the armv6 builds.
bool ipa_macho_armv6_only(const std::string& path);

// MinimumOSVersion check before an IPA is handed to iOS: "" when it fits os_version (or the IPA names none, or cannot be
// read: iOS then decides), else a message for the user ("<App> needs iOS 6.0 or later. This iPhone runs iOS 5.1.1.").
std::string ipa_check_min_os(const std::string& path, const std::string& os_version);

// The guest's processor, for ipa_check_binary.
enum class IpaCpu { armv6, armv7, armv7s, arm64 };   // arm64: the 32-bit ones too
// Whether this guest can run the app's program: "" when it can (or it cannot be told: iOS then decides), else a
// message for the user (an encrypted App Store copy, or no slice for this processor). The program is unpacked into
// scratch_dir for the look, and removed again.
std::string ipa_check_binary(const std::string& path, IpaCpu cpu, const std::string& scratch_dir);

// ProductVersion of the system under `rootfs` ("6.1.4"), "" if it cannot be read.
std::string ipa_guest_os_version(const std::string& rootfs);

// Reads an IPA's Payload/*.app/Info.plist (and its biggest icon PNG when `icon` is given). False if it is no app.
bool ipa_read_info(const std::string& path, std::string* bundle_id, std::string* version, std::string* title,
                   std::vector<uint8_t>* icon);

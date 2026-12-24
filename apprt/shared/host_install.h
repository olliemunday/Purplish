// A device's package from an IPSW: a local file, or a download that carries on where it stopped. The work is
// native/ipsw's build_package(); this adds where the IPSW comes from, the free-space check, progress and cancel, and
// replacing an older package without losing the phone's overlay. Blocking: call it off the UI thread.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "host_store.h"

namespace purplish {

struct Progress {
    std::string stage;   // "download", then ipsw's "devicetree", "unzip", "decrypt+extract", "overlay"
    uint64_t done = 0, total = 0;   // of this stage; bytes except for "overlay"
    double fraction = 0;            // of the whole job, 0 to 1
};
using ProgressFn = std::function<bool(const Progress&)>;   // false cancels

// Builds the package in pkgdir (which does not exist) from the IPSW at path. Tests put their own in.
using BuildFn = std::function<bool(const Host&, const Device&, const std::string& path, const std::string& pkgdir,
                                   const ProgressFn&, std::string* err)>;

struct InstallOptions {
    std::string source;           // IPSW path or http(s) URL; empty: find_ipsw(), else download the device's URL
    bool keep_download = false;   // keep a downloaded IPSW after the build
    bool rebuild = false;         // build again although the package is ready
    ProgressFn progress = {};
    BuildFn build = {};           // empty: ipsw::build_package
};

struct InstallResult {
    enum Code { Ok, AlreadyReady, Cancelled, NoSpace, Busy, Failed } code = Failed;
    std::string error;
    bool ok() const { return code == Ok || code == AlreadyReady; }
};
InstallResult install(const Host& h, const Device& d, const InstallOptions& o);

// Whether a download of url may be made at all. With PURPLISH_URL_PREFIX (environment, else purplish.env) set, only
// URLs that start with it: tests point every download at a local server and nothing else can be asked.
bool url_allowed(const Host& h, const std::string& url, std::string* err);

// What would make install() refuse d's package folder, before anything is downloaded for it. Empty: nothing.
std::string install_blocker(const Host& h, const Device& d, bool rebuild);

// The IPSW for d in ipsw_dirs or in the download folder; empty if there is none.
std::string find_ipsw(const Host& h, const Device& d);
// Free space a build needs besides what is there: the unpacked rootfs and the disk image read from the IPSW.
uint64_t space_needed(uint64_t ipsw_size);

// url to dest, through dest.part: an interrupted download carries on at the next call. expected_size 0: whatever the
// server says. False with err set (or cancelled through progress). transient: whether trying again later can help
// (the connection, a server's passing trouble), as against a refusal or a full disk.
bool download(const std::string& url, const std::string& dest, uint64_t expected_size, const ProgressFn& progress,
              std::string* err, bool* transient = nullptr);

}  // namespace purplish

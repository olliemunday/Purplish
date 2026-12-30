#include "host_install.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <strings.h>
#include <thread>
#include <chrono>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "ipsw.h"
#ifndef __APPLE__
#include "plat/http.h"
#endif

namespace purplish {
namespace {

using namespace fsutil;

// What the build wrote reaches the disk before the stamp says it is complete: a power cut then leaves an
// unfinished <package>.new, not a package with empty files.
void flush_tree(const std::string& dir) {
#ifdef __linux__
    const int fd = open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        syncfs(fd);
        close(fd);
    }
#else
    (void)dir;
    sync();
#endif
}

bool is_url(const std::string& s) { return strncasecmp(s.c_str(), "http://", 7) == 0 || strncasecmp(s.c_str(), "https://", 8) == 0; }

std::string gigabytes(uint64_t n) {
    char b[32];
    snprintf(b, sizeof b, "%.1f GB", n / 1e9);
    return b;
}

// The end of a downloaded .part: flushed, the size checked, renamed over dest.
bool finish_download(const std::string& part, const std::string& dest, uint64_t size, std::string* err) {
    if (file_size(part) != size) {
        if (err) *err = "the download is " + std::to_string(file_size(part)) + " bytes, expected " + std::to_string(size);
        return false;
    }
    if (FILE* f = fopen(part.c_str(), "rb+")) {
        fsync(fileno(f));
        fclose(f);
    }
    if (!rename_path(part, dest, err)) return false;
    unlink((part + ".info").c_str());
    return true;
}

// Bytes already in part that can be kept: only when it is of the same file (url, size, tag).
uint64_t resumable(const std::string& part, const std::string& info, uint64_t size) {
    std::string was;
    if (!read_file(part + ".info", &was) || was != info || !is_file(part)) {
        unlink(part.c_str());
        return 0;
    }
    const uint64_t have = file_size(part);
    if (have > size) {
        unlink(part.c_str());
        return 0;
    }
    return have;
}

std::string info_text(const std::string& url, uint64_t size, const std::string& tag) {
    return "url\t" + url + "\nsize\t" + std::to_string(size) + "\ntag\t" + tag + "\n";
}

bool build_with_ipsw(const Host& h, const Device& d, const std::string& path, const std::string& pkgdir,
                     const ProgressFn& progress, std::string* err) {
    const ipsw::Firmware* fw = ipsw::known_firmware(d.id);
    if (!fw) {
        *err = "no IPSW is known for " + d.id;
        return false;
    }
    ipsw::PackageOptions po;
    po.ipsw = path;
    po.pkgdir = pkgdir;
    po.board = fw->board;
    ipsw::parse_hex(fw->rootfs_key, &po.keys.rootfs);
    ipsw::parse_hex(fw->dt_key, &po.keys.dt_key);
    ipsw::parse_hex(fw->dt_iv, &po.keys.dt_iv);
    po.gles_override = h.resource("OpenGLES");
    if (po.gles_override.empty()) h.say("no guest OpenGLES override here: the guest runs without GL");
    // iOS 5 and 6 need it (the apps' rule): the board's file, else the iPhone 4's.
    if (version_major(d) == 5 || version_major(d) == 6) {
        po.gscap_plist = h.resource("GSCapabilities-" + d.board + ".plist");
        if (po.gscap_plist.empty()) po.gscap_plist = h.resource("GSCapabilities.plist");
        if (po.gscap_plist.empty()) h.say("no GSCapabilities.plist here: " + d.os + " needs it");
    }
    po.progress = [&](const char* stage, uint64_t done, uint64_t total) {
        // The apps' stage weights: reading the IPSW 73%, extracting 23%, the rest 4%.
        const double f = total ? (double)done / total : 1;
        Progress p;
        p.stage = stage;
        p.done = done;
        p.total = total;
        p.fraction = !strcmp(stage, "unzip") ? 0.02 + 0.73 * f
                     : !strcmp(stage, "decrypt+extract") ? 0.75 + 0.23 * f
                     : !strcmp(stage, "overlay") ? 0.98 + 0.02 * f
                                                 : 0.01;
        return !progress || progress(p);
    };
    const ipsw::PackageResult r = ipsw::build_package(po);
    if (!r.ok) *err = r.error;
    return r.ok;
}

}  // namespace

bool url_allowed(const Host& h, const std::string& url, std::string* err) {
    const char* e = getenv("PURPLISH_URL_PREFIX");
    std::string prefix = e ? e : "";
    if (prefix.empty()) {
        const KeyValues all = settings(h, nullptr);
        if (const std::string* v = find_value(all, "PURPLISH_URL_PREFIX")) prefix = *v;
    }
    if (prefix.empty() || url.compare(0, prefix.size(), prefix) == 0) return true;
    if (err) *err = url + " is outside PURPLISH_URL_PREFIX (" + prefix + "): not asked";
    return false;
}

std::string install_blocker(const Host& h, const Device& d, bool rebuild) {
    const std::string package = h.state_dir + "/" + d.package;
    std::string err;
    if (!exists(package)) return "";
    // Only ever replace what this code or the apps made.
    if (!is_own_package(package, d, &err)) return err;
    const std::string was = package_build(package);
    if (was != d.build && exists(package + "/overlay"))
        return package + " holds user data of another build (" + (was.empty() ? "unknown" : was) + "). Erase the device first.";
    return "";
}

uint64_t space_needed(uint64_t ipsw_size) {
    // The peak is the disk image copied out of the IPSW (about as large as the IPSW) plus the unpacked rootfs
    // (1.5 to 1.8 times the IPSW in the firmwares measured: 1.1, 3.1.3, 6.1.6, 7.1.2, 9.3.5, 10.3.3).
    return ipsw_size / 10 * 32 + 200000000;
}

std::string find_ipsw(const Host& h, const Device& d) {
    std::vector<std::string> dirs = h.ipsw_dirs;
    dirs.push_back(h.state_dir + "/downloads");
    for (const std::string& dir : dirs) {
        const std::string p = dir + "/" + d.filename;
        if (access(p.c_str(), R_OK) == 0) return p;
    }
    return "";
}

#ifndef __APPLE__
bool download(const std::string& url, const std::string& dest, uint64_t expected_size, const ProgressFn& progress,
              std::string* err, bool* transient) {
    const std::string part = dest + ".part";
    err->clear();
    bool unused = false;
    bool& again = transient ? *transient : unused;
    again = false;
    auto passing = [](long status) { return status == 0 || status == 408 || status == 429 || status >= 500; };
    plat::http::Client client;
    bool cancelled = false;
    uint64_t size = expected_size, have = 0;
    auto tick = [&] {
        Progress p;
        p.stage = "download";
        p.done = have;
        p.total = size;
        p.fraction = size ? (double)have / size : 0;
        if (progress && !progress(p)) cancelled = true;
        return cancelled;
    };
    // One byte first: the size, the server's tag for the file, and whether it serves ranges.
    plat::http::Request probe;
    probe.url = url;
    probe.range_from = probe.range_to = 0;
    probe.cancel = tick;
    const plat::http::Response r = client.fetch(probe, [](const void*, size_t) { return true; });
    if (cancelled) {
        *err = "cancelled";
        return false;
    }
    const bool ranges = r.status == 206;
    std::string tag;
    if (ranges) {
        const std::string cr = r.header("content-range");
        const size_t slash = cr.rfind('/');
        const uint64_t total = slash == std::string::npos ? 0 : strtoull(cr.c_str() + slash + 1, nullptr, 10);
        if (!total) {
            *err = "the server does not say how large " + url + " is";
            return false;
        }
        if (expected_size && total != expected_size) {
            *err = "the server's file is " + std::to_string(total) + " bytes, expected " + std::to_string(expected_size);
            return false;
        }
        size = total;
        tag = r.header("etag") + "|" + r.header("last-modified");
    } else if (r.error.rfind("range: server ignored", 0) != 0) {
        again = passing(r.status);
        *err = "cannot download " + url + ": " + (r.status ? "HTTP " + std::to_string(r.status) : r.error);
        return false;
    }
    const std::string info = info_text(url, size, tag);
    if (ranges) have = resumable(part, info, size);
    else unlink(part.c_str());
    if (!write_file(part + ".info", info, err)) return false;

    for (int attempt = 0; !(size && have == size);) {
        const uint64_t before = have;
        FILE* f = fopen(part.c_str(), have ? "ab" : "wb");
        if (!f) {
            *err = part + ": " + strerror(errno);
            return false;
        }
        bool disk_full = false;
        plat::http::Request q;
        q.url = url;
        if (have) q.range_from = (int64_t)have;
        q.timeout_s = 60;
        q.cancel = tick;
        const plat::http::Response g = client.fetch(q, [&](const void* data, size_t n) {
            if (size && have + n > size) return false;
            if (fwrite(data, 1, n, f) != n) {
                disk_full = true;
                return false;
            }
            have += n;
            return !tick();
        });
        if (fclose(f) != 0) disk_full = true;
        if (cancelled) {
            *err = "cancelled";
            return false;
        }
        if (disk_full) {
            *err = part + ": " + strerror(errno ? errno : ENOSPC);
            return false;
        }
        // Another file than the one probed (another tag): what the reply added is thrown away. An HTTP error's body
        // never reaches the file, and a reply cut short leaves correct bytes to carry on from.
        const bool changed = ranges && !g.headers.empty() && (g.status == 0 || g.status == 200 || g.status == 206) &&
                             g.header("etag") + "|" + g.header("last-modified") != tag;
        if (changed) {   // trying again here would compare with the old tag each time: the next call probes anew
            *err = "the file on the server changed during the download";
            again = true;
            unlink(part.c_str());
            return false;
        }
        const bool good = g.status == 200 || g.status == 206;
        if (good && g.error.empty() && !size) size = have;   // no ranges, no size: the whole body
        if (good && g.error.empty() && have == size) break;
        if (!ranges) {   // nothing to carry on from
            unlink(part.c_str());
            have = 0;
        }
        if (have > before) attempt = 0;
        if (++attempt >= 4) {
            again = good || passing(g.status);
            *err = "cannot download " + url + ": " + (g.error.empty() ? "HTTP " + std::to_string(g.status) : g.error);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500 * attempt));
        if (tick()) {
            *err = "cancelled";
            return false;
        }
    }
    err->clear();
    return finish_download(part, dest, size, err);
}
#else
// Apple has no plat/http: ipsw's range reader (NSURLSession), 1 MiB at a time. It needs a server with ranges.
bool download(const std::string& url, const std::string& dest, uint64_t expected_size, const ProgressFn& progress,
              std::string* err, bool* transient) {
    const std::string part = dest + ".part";
    if (transient) *transient = false;
    ipsw::DevPtr dev = ipsw::open_http(url, err);
    if (!dev && transient) *transient = true;
    if (!dev) return false;
    const uint64_t size = dev->size();
    if (expected_size && size != expected_size) {
        *err = "the server's file is " + std::to_string(size) + " bytes, expected " + std::to_string(expected_size);
        return false;
    }
    const std::string info = info_text(url, size, "");
    uint64_t have = resumable(part, info, size);
    if (!write_file(part + ".info", info, err)) return false;
    std::vector<uint8_t> buf(1 << 20);
    FILE* f = fopen(part.c_str(), have ? "ab" : "wb");
    if (!f) {
        *err = part + ": " + strerror(errno);
        return false;
    }
    while (have < size) {
        Progress p;
        p.stage = "download";
        p.done = have;
        p.total = size;
        p.fraction = size ? (double)have / size : 0;
        if (progress && !progress(p)) {
            *err = "cancelled";
            break;
        }
        const size_t n = (size_t)std::min<uint64_t>(buf.size(), size - have);
        if (!dev->read(have, buf.data(), n)) {
            if (transient) *transient = true;
            *err = "cannot download " + url;
            break;
        }
        if (fwrite(buf.data(), 1, n, f) != n) {
            *err = part + ": " + strerror(errno);
            break;
        }
        have += n;
    }
    if (fclose(f) != 0 && err->empty()) *err = part + ": " + strerror(errno);
    return have == size && finish_download(part, dest, size, err);
}
#endif

InstallResult install(const Host& h, const Device& d, const InstallOptions& o) {
    InstallResult R;
    auto done = [&](InstallResult::Code c, const std::string& e) {
        R.code = c;
        R.error = e;
        return R;
    };
    std::string err;
    DeviceLock lock(h, d);
    if (!lock.held()) return done(InstallResult::Busy, lock.error());
    if (!recover(h, d, lock, &err)) return done(InstallResult::Failed, err);

    const std::string package = h.state_dir + "/" + d.package;
    const std::string fresh = package + ".new", building = fresh + ".building", work = package + ".work";
    if (const std::string why = install_blocker(h, d, o.rebuild); !why.empty()) return done(InstallResult::Failed, why);
    if (!o.rebuild && exists(package) && package_build(package) == d.build && ipsw::package_ready(package))
        return done(InstallResult::AlreadyReady, "");
    for (const std::string& p : {fresh, building, package + ".old", package + ".gone"})
        if (exists(p)) return done(InstallResult::Failed, p + " is in the way; it is not from a run of this program");

    std::string source = o.source.empty() ? find_ipsw(h, d) : o.source;
    if (source.empty()) source = d.url;
    const bool remote = is_url(source), descriptor = source.compare(0, 5, "fd://") == 0;
    if (remote && !url_allowed(h, source, &err)) return done(InstallResult::Failed, err);
    const std::string downloads = h.state_dir + "/downloads", cached = downloads + "/" + d.filename;
    uint64_t local_size = 0;
    if (descriptor) {
        const off_t end = lseek(atoi(source.c_str() + 5), 0, SEEK_END);
        if (end < 0) return done(InstallResult::Failed, "cannot read " + source + ": " + strerror(errno));
        local_size = (uint64_t)end;
    } else if (!remote) {
        if (access(source.c_str(), R_OK) != 0) return done(InstallResult::Failed, "cannot read " + source);
        local_size = file_size(source);
    }

    // The old package stays until the new one is complete, so the new one has to fit beside it.
    const uint64_t size = remote ? d.ipsw_size : local_size;
    uint64_t need = space_needed(size);
    if (remote) need += size - std::min(size, file_size(cached + ".part"));
    const uint64_t free = h.free_bytes(h.state_dir);
    if (free < need)
        return done(InstallResult::NoSpace, "Not enough free space: " + d.os + " needs about " + gigabytes(need) + ", " +
                                                gigabytes(free) + " is free.");

    bool cancelled = false;
    // With a download first, it fills 75% of the bar and the build the rest.
    double base = 0, share = 1;
    auto progress = [&](const Progress& p) {
        if (cancelled) return false;
        Progress q = p;
        q.fraction = base + share * p.fraction;
        if (o.progress && !o.progress(q)) cancelled = true;
        return !cancelled;
    };

    std::string ipsw_path = source;
    if (remote) {
        if (!make_dirs(downloads, &err)) return done(InstallResult::Failed, err);
        share = 0.75;
        if (!is_file(cached) || file_size(cached) != d.ipsw_size) {
            h.say("downloading " + source);
            if (!download(source, cached, source == d.url ? d.ipsw_size : 0, progress, &err))
                return done(cancelled ? InstallResult::Cancelled : InstallResult::Failed, err);
        }
        ipsw_path = cached;
        base = 0.75;
        share = 0.25;
    }

    // Downloaded here, now or by a run that was killed before it had built: not a file the caller named.
    const bool our_download = ipsw_path == cached && (remote || o.source.empty());
    if (!write_file(work, "build\n", &err)) return done(InstallResult::Failed, err);
    if (h.stop("marked")) return done(InstallResult::Failed, "stopped");
    h.say("building " + d.id + " from " + ipsw_path);
    err.clear();
    const BuildFn build = o.build ? o.build : BuildFn(build_with_ipsw);
    const bool built = build(h, d, ipsw_path, fresh, progress, &err);
    if (h.stop("built")) return done(InstallResult::Failed, "stopped");

    if (built && !cancelled) {
        const std::string got = package_build(fresh);
        if (!got.empty() && got != d.build) err = "this IPSW holds build " + got + ", not " + d.build + " (" + d.id + ")";
        else {
            std::string stamp;
            if (!read_file(fresh + "/.purplish-package", &stamp)) err = "the build left no package stamp";
            else {
                flush_tree(fresh);
                write_file(fresh + "/.purplish-package", stamp + "profile\t" + d.id + "\nbuild\t" + d.build + "\n", &err);
            }
        }
    }
    if (!built || cancelled || !err.empty()) {
        // Asked before the unfinished tree goes, which gives the space back.
        const bool full = err.find("No space left") != std::string::npos || err.find("disk full") != std::string::npos ||
                          h.free_bytes(h.state_dir) < 64ull << 20;
        std::string e2;
        if (!remove_tree(fresh, &e2) || !remove_tree(building, &e2)) h.say(e2);
        else unlink(work.c_str());
        if (cancelled) return done(InstallResult::Cancelled, "cancelled");
        // A download that cannot be built from is likely damaged: the next run fetches it again. Not for a full disk.
        if (our_download && !full) unlink(cached.c_str());
        return done(full ? InstallResult::NoSpace : InstallResult::Failed, err.empty() ? "the build failed" : err);
    }
    if (h.stop("stamped")) return done(InstallResult::Failed, "stopped");
    if (!swap_in_new(h, d, lock, &err)) return done(InstallResult::Failed, err);
    unlink(work.c_str());
    if (our_download && !o.keep_download) unlink(cached.c_str());
    return done(InstallResult::Ok, "");
}

}  // namespace purplish

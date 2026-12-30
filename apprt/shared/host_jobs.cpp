#include "host_jobs.h"
#include "host_boot.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "ipsw.h"
#include "plat/plist.h"

namespace purplish {
namespace {

using namespace fsutil;
namespace plist = plat::plist;

constexpr const char* kPickedCopy = "/downloads/picked.ipsw.tmp";
constexpr uint64_t kCopyReserve = 100ull << 20;   // left free while a picked file is copied
// A file of this size beside the job's state, given up when the job ends: on a full disk the state that says so, and
// what its owner writes then, still fit.
constexpr const char* kReserve = "/job.reserve";

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string gb(uint64_t n) {
    char b[32];
    snprintf(b, sizeof b, "%.1f GB", n / 1e9);
    return b;
}

Failure fail(const std::string& code, const std::string& message, const std::string& detail = "") {
    return Failure{code, message, detail.empty() ? message : detail};
}
Failure no_space(uint64_t need, uint64_t free) {
    return fail("no-space", "Not enough free space: about " + gb(need) + " is needed and " + gb(free) + " is free.",
                "need " + std::to_string(need) + ", free " + std::to_string(free));
}
Failure damaged(const std::string& detail) {
    return fail("damaged", "The IPSW is damaged or incomplete. Download or copy it again.", detail);
}

bool says_full(const std::string& e) {
    return e.find("No space left") != std::string::npos || e.find("disk full") != std::string::npos;
}
// What ipsw/ says when the bytes are wrong (zip, encrcdsa, UDIF, HFS+, plists).
bool says_damaged(const std::string& e) {
    for (const char* s : {"mismatch", "inflate", "read error", "bad ", "no zip", "central directory", "decompress", "corrupt"})
        if (e.find(s) != std::string::npos) return true;
    return false;
}

void json_text(std::string& out, const char* key, const std::string& v) {
    out += '"';
    out += key;
    out += "\":";
    json_string(out, v);
    out += ',';
}
void json_number(std::string& out, const char* key, uint64_t v) { out += '"' + std::string(key) + "\":" + std::to_string(v) + ','; }
void json_bool(std::string& out, const char* key, bool v) { out += '"' + std::string(key) + "\":" + (v ? "true," : "false,"); }
void close_object(std::string& out) {
    if (!out.empty() && out.back() == ',') out.back() = '}';
    else out += '}';
}

// ---- SHA-1 (FIPS 180-4), in pieces so that a gigabyte can report progress and be stopped: plat/crypto has it whole
struct Sha1 {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint64_t length = 0;
    uint8_t rest[64];
    static uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }
    void block(const uint8_t* p) {
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        for (int i = 0; i < 80; i++) {
            const uint32_t f = i < 20   ? ((b & c) | (~b & d)) + 0x5A827999
                               : i < 40 ? (b ^ c ^ d) + 0x6ED9EBA1
                               : i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDC
                                        : (b ^ c ^ d) + 0xCA62C1D6;
            const uint32_t t = rol(a, 5) + f + e + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    void update(const uint8_t* p, size_t n) {
        size_t have = length % 64;
        length += n;
        if (have) {
            const size_t take = std::min(n, 64 - have);
            memcpy(rest + have, p, take);
            p += take, n -= take;
            if (have + take < 64) return;
            block(rest);
        }
        for (; n >= 64; p += 64, n -= 64) block(p);
        memcpy(rest, p, n);
    }
    std::string hex() {
        const uint64_t bits = length * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (length % 64 != 56) update(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(len, 8);
        char out[41];
        snprintf(out, sizeof out, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
        return out;
    }
};

// ---- what the owner of a job says while it runs ----
struct Control {
    std::string stop;   // "", "cancel", "pause"
    std::string net = "ok";
    std::string gen;
};
class Watch {
public:
    explicit Watch(const std::string& path) : path_(path) {}
    const Control& poll_now() {
        read_ = now();
        std::string text;
        Control c;
        if (!path_.empty() && read_file(path_, &text))
            for (const auto& line : split(text)) {
                const size_t space = line.find(' ');
                if (space == std::string::npos) continue;
                const std::string key = line.substr(0, space), value = line.substr(space + 1);
                if (key == "stop") c.stop = value;
                else if (key == "net") c.net = value;
                else if (key == "gen") c.gen = value;
            }
        control_ = c;
        return control_;
    }
    const Control& poll() { return now() - read_ < 0.1 ? control_ : poll_now(); }

private:
    static std::vector<std::string> split(const std::string& text) {
        std::vector<std::string> out;
        for (size_t p = 0; p < text.size();) {
            size_t nl = text.find('\n', p);
            if (nl == std::string::npos) nl = text.size();
            out.push_back(text.substr(p, nl - p));
            p = nl + 1;
        }
        return out;
    }
    std::string path_;
    Control control_;
    double read_ = 0;
};

// ---- the job's state file ----
class Report {
public:
    Report(const JobRequest& r) : path_(r.status_file), kind_(r.download ? "download" : "file"), device_(r.device) {}

    void set_device(const Device& d) {
        device_ = d.id;
        version_ = d.version;
    }
    // A step's progress: from and span place the stage's own 0..1 on the job's bar.
    void progress(const std::string& stage, uint64_t done, uint64_t total, double fraction) {
        const bool fresh = stage != stage_ || state_ != "running";
        if (fresh || (!samples_.empty() && done < samples_.back().second)) samples_.clear();
        state_ = "running";
        stage_ = stage;
        done_ = done;
        total_ = total;
        fraction_ = fraction;
        why_ = Failure();
        const double t = now();
        if (samples_.empty() || t - samples_.back().first >= 0.25) samples_.emplace_back(t, done);
        while (samples_.size() > 2 && t - samples_.front().first > 3) samples_.pop_front();
        speed_ = stage != "overlay" && t - samples_.front().first > 0.4
                     ? (uint64_t)((done - samples_.front().second) / (t - samples_.front().first))
                     : 0;
        write(fresh || done == total);
    }
    void state(const std::string& s, const Failure& why = Failure()) {
        const bool change = s != state_ || why.code != why_.code || why.detail != why_.detail;
        state_ = s;
        why_ = why;
        speed_ = 0;
        samples_.clear();
        if (s == "done") stage_ = "finish", fraction_ = 1;
        write(change);
    }

private:
    void write(bool force) {
        const double t = now();
        if (path_.empty() || (!force && t - written_ < 0.25)) return;
        written_ = t;
        std::string j = "{";
        json_text(j, "state", state_);
        json_text(j, "kind", kind_);
        json_text(j, "device", device_);
        json_text(j, "version", version_);
        json_text(j, "stage", stage_);
        json_number(j, "done", done_);
        json_number(j, "total", total_);
        char f[48];
        snprintf(f, sizeof f, "\"fraction\":%.4f,", fraction_);
        j += f;
        json_number(j, "speed", speed_);
        json_text(j, "code", why_.code);
        json_text(j, "message", why_.message);
        json_text(j, "detail", why_.detail);
        close_object(j);
        // Renamed into place, so a reader never sees half of it. Not flushed: it only matters while this boot lasts.
        const std::string tmp = path_ + ".new";
        if (FILE* out = fopen(tmp.c_str(), "wb")) {
            const bool ok = fwrite(j.data(), 1, j.size(), out) == j.size();
            if (fclose(out) == 0 && ok) rename(tmp.c_str(), path_.c_str());
        }
    }
    std::string path_, kind_, device_, version_, state_, stage_;
    uint64_t done_ = 0, total_ = 0, speed_ = 0;
    double fraction_ = 0, written_ = 0;
    Failure why_;
    std::deque<std::pair<double, uint64_t>> samples_;
};

std::string stopped(const Control& c) { return c.stop == "cancel" ? "cancelled" : c.stop == "pause" ? "paused" : ""; }

// ---- a picked file that cannot be read at any position ----
// Empty state and ok why: copied. Else stopped (state) or failed (why).
std::string copy_stream(const Host& h, const JobRequest& r, int fd, const std::string& to, Watch& watch, Report& report,
                        double share, Failure* why) {
    const uint64_t hint = r.file_size > 0 ? (uint64_t)r.file_size : 0;
    const uint64_t need = hint ? hint + space_needed(hint) : 1000000000ull;
    uint64_t free = h.free_bytes(h.state_dir);
    if (free < need) {
        *why = no_space(need, free);
        return "failed";
    }
    FILE* out = fopen(to.c_str(), "wb");
    if (!out) {
        *why = fail("failed", "The file could not be copied into the app.", to + ": " + strerror(errno));
        return "failed";
    }
    std::vector<uint8_t> buf(1 << 20);
    uint64_t got = 0, checked = 0;
    std::string end;
    for (;;) {
        end = stopped(watch.poll());
        if (!end.empty()) break;
        report.progress("copy", got, hint, hint ? share * std::min(1.0, (double)got / hint) : 0);
        pollfd p = {fd, POLLIN, 0};   // a provider that stalls must not keep cancel waiting
        const int ready = poll(&p, 1, 200);
        if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
        const ssize_t n = read(fd, buf.data(), buf.size());
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            *why = fail("failed", "The file could not be read. Pick it again.", std::string("read: ") + strerror(errno));
            end = "failed";
            break;
        }
        if (fwrite(buf.data(), 1, (size_t)n, out) != (size_t)n) {
            *why = errno == ENOSPC ? no_space(need, h.free_bytes(h.state_dir))
                                   : fail("failed", "The file could not be copied into the app.", to + ": " + strerror(errno));
            end = "failed";
            break;
        }
        got += (uint64_t)n;
        if (got - checked >= (32u << 20)) {
            checked = got;
            free = h.free_bytes(h.state_dir);
            if (free < kCopyReserve) {
                *why = no_space(need > got ? need - got : kCopyReserve, free);
                end = "failed";
                break;
            }
        }
    }
    if (fclose(out) != 0 && end.empty()) {
        *why = says_full(strerror(errno)) ? no_space(need, h.free_bytes(h.state_dir))
                                          : fail("failed", "The file could not be copied into the app.", strerror(errno));
        end = "failed";
    }
    if (end.empty() && got < hint) {   // a longer one than said is left to the zip's own checks
        *why = damaged("the file ended after " + std::to_string(got) + " of " + std::to_string(hint) + " bytes");
        end = "failed";
    }
    if (!end.empty()) unlink(to.c_str());
    return end;
}

// ---- the download ----
std::string fetch(const Host& h, const JobRequest& r, const Device& d, const std::string& url, const std::string& dest,
                  Watch& watch, Report& report, Failure* why) {
    const uint64_t expected = url == d.url ? d.ipsw_size : 0;
    int retry_ms = 1000;
    const KeyValues all = settings(h, nullptr);
    if (const std::string* v = find_value(all, "PURPLISH_RETRY_MS")) retry_ms = atoi(v->c_str());   // tests
    const std::string part = dest + ".part";
    uint64_t total = d.ipsw_size;
    int failures = 0;
    for (;;) {
        // Not while there is no network, or only one that costs.
        std::string gen;
        for (;;) {
            const Control& c = watch.poll_now();
            gen = c.gen;
            if (const std::string end = stopped(c); !end.empty()) return end;
            if (c.net == "none")
                report.state("waiting-network", fail("network", "Waiting for a network connection."));
            else if (c.net == "metered" && r.wifi_only)
                report.state("waiting-wifi", fail("network", "Waiting for Wi-Fi."));
            else break;
            nap(100);
        }
        bool interrupted = false;
        const uint64_t before = file_size(part);
        std::string err;
        bool transient = false;
        const ProgressFn tick = [&](const Progress& p) {
            const Control& c = watch.poll();
            if (!c.stop.empty() || c.gen != gen || c.net == "none" || (c.net == "metered" && r.wifi_only)) {
                interrupted = true;
                return false;
            }
            if (p.total) total = p.total;
            // done is 0 until the server has answered: what is there is shown meanwhile.
            const uint64_t done = p.done ? p.done : std::min(file_size(part), total);
            report.progress("download", done, total, total ? 0.75 * done / total : 0);
            return true;
        };
        if (download(url, dest, expected, tick, &err, &transient)) return "";
        if (const std::string end = stopped(watch.poll_now()); !end.empty()) return end;
        if (interrupted) continue;   // the network changed: wait for one, or connect again at once
        if (says_full(err)) {
            *why = no_space(space_needed(total) + total - std::min(total, file_size(part)), h.free_bytes(h.state_dir));
            return "failed";
        }
        if (!transient) {
            *why = fail("server", "The server did not give the file.", err);
            return "failed";
        }
        if (file_size(part) > before) failures = 0;
        if (++failures > 10) {
            *why = fail("network",
                        "The download stopped because of the connection. Try again: it carries on from where it was.", err);
            return "failed";
        }
        h.say("download: " + err + " (trying again)");
        report.state("waiting-network", fail("network", "The connection was lost. Trying again.", err));
        const double until = now() + retry_ms * std::min(1 << std::min(failures - 1, 5), 30) / 1000.0;
        while (now() < until) {
            const Control& c = watch.poll_now();
            if (!c.stop.empty() || c.gen != gen) break;
            nap(50);
        }
    }
}

std::string verify(const Device& d, const std::string& path, Watch& watch, Report& report, Failure* why) {
    const uint64_t size = file_size(path);
    if (d.sha1.empty() || size != d.ipsw_size) return "";
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        *why = fail("failed", "The downloaded file could not be read.", path + ": " + strerror(errno));
        return "failed";
    }
    Sha1 sha;
    std::vector<uint8_t> buf(1 << 20);
    uint64_t done = 0;
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) {
        if (const std::string end = stopped(watch.poll()); !end.empty()) {
            fclose(f);
            return end;
        }
        sha.update(buf.data(), n);
        done += n;
        report.progress("verify", done, size, 0.75 + 0.03 * done / size);
    }
    fclose(f);
    const std::string got = sha.hex();
    if (got == d.sha1) return "";
    *why = fail("damaged", "The downloaded file is damaged. Try again.", "SHA-1 " + got + ", expected " + d.sha1);
    return "failed";
}

// install() of the file at source, its progress on the bar from `from` on.
std::string build(const Host& h, const JobRequest& r, const Device& d, const std::string& source, double from, Watch& watch,
                  Report& report, Failure* why) {
    std::string asked;
    InstallOptions o;
    o.source = source;
    o.build = r.build;
    o.progress = [&](const Progress& p) {
        asked = stopped(watch.poll());
        if (!asked.empty()) return false;
        report.progress(p.stage, p.done, p.total, from + (1 - from) * p.fraction);
        return true;
    };
    const InstallResult res = install(h, d, o);
    if (res.ok()) return "";
    if (!asked.empty()) return asked;
    if (res.code == InstallResult::Busy) *why = fail("running", "Shut this iOS down first.", res.error);
    else if (res.code == InstallResult::NoSpace) {
        *why = no_space(space_needed(d.ipsw_size), h.free_bytes(h.state_dir));
        why->detail = res.error;
    } else if (says_damaged(res.error)) *why = damaged(res.error);
    else *why = fail("failed", "The iOS could not be built from this IPSW.", res.error);
    return "failed";
}

std::string download_job(const Host& h, const JobRequest& r, Watch& watch, Report& report, Failure* why) {
    Device d;
    if (!find_device(r.device, &d)) {
        *why = fail("unsupported", "Purplish does not know this iOS.", "unknown device " + r.device);
        return "failed";
    }
    report.set_device(d);
    if (!d.unbuildable.empty()) {
        *why = fail("unsupported", d.unbuildable);
        return "failed";
    }
    const std::string package = h.state_dir + "/" + d.package;
    const std::string downloads = h.state_dir + "/downloads", dest = downloads + "/" + d.filename;
    if (status(h, d).state == PackageState::Ready && package_build(package) == d.build) return "";
    // Before anything is fetched: what would refuse the build anyway.
    if (status(h, d).busy) {
        *why = fail("running", "Shut this iOS down first.");
        return "failed";
    }
    if (const std::string blocker = install_blocker(h, d, false); !blocker.empty()) {
        *why = fail("failed", "Delete this iOS first: what is there cannot be built over.", blocker);
        return "failed";
    }
    std::string err;
    const std::string url = r.url.empty() ? d.url : r.url;
    if (!url_allowed(h, url, &err)) {
        *why = fail("failed", "This address may not be asked.", err);
        return "failed";
    }
    if (!make_dirs(downloads, &err)) {
        *why = fail("failed", "The app's folder could not be written.", err);
        return "failed";
    }
    // A whole file kept from before is not fetched again.
    const bool whole = is_file(dest) && (url != d.url || file_size(dest) == d.ipsw_size);
    const uint64_t have = whole ? d.ipsw_size : std::min(file_size(dest + ".part"), d.ipsw_size);
    const uint64_t need = space_needed(d.ipsw_size) + d.ipsw_size - have, free = h.free_bytes(h.state_dir);
    if (free < need) {
        *why = no_space(need, free);
        return "failed";
    }
    // The bar starts at what is there, so that a job that is carried on does not show nothing first.
    report.progress("download", have, d.ipsw_size, d.ipsw_size ? 0.75 * have / d.ipsw_size : 0);
    if (!whole) {
        if (is_file(dest)) unlink(dest.c_str());
        const std::string end = fetch(h, r, d, url, dest, watch, report, why);
        if (!end.empty()) return end;
    }
    auto discard = [&] {
        unlink(dest.c_str());
        unlink((dest + ".part").c_str());
        unlink((dest + ".part.info").c_str());
    };
    std::string end = verify(d, dest, watch, report, why);
    if (end.empty()) {
        Device got;
        *why = identify_ipsw(dest, d.id, &got);
        if (!why->ok()) end = "failed";
    }
    if (end.empty()) end = build(h, r, d, dest, 0.78, watch, report, why);
    // A file that cannot be built from is fetched again; one that only did not fit or was stopped stays.
    if (end == "failed" && why->code != "no-space" && why->code != "running") discard();
    if (end.empty() && !r.keep) discard();
    return end;
}

std::string file_job(const Host& h, const JobRequest& r, Watch& watch, Report& report, Failure* why) {
    std::string err, path = r.file;
    const std::string downloads = h.state_dir + "/downloads", copy = h.state_dir + kPickedCopy;
    if (!make_dirs(downloads, &err)) {
        *why = fail("failed", "The app's folder could not be written.", err);
        return "failed";
    }
    report.progress("verify", 0, 0, 0);
    double from = 0;
    if (r.file.compare(0, 5, "fd://") == 0) {
        const int fd = atoi(r.file.c_str() + 5);
        if (lseek(fd, 0, SEEK_CUR) < 0) {
            const std::string end = copy_stream(h, r, fd, copy, watch, report, 0.3, why);
            if (!end.empty()) return end;
            path = copy;
            from = 0.3;
        }
    }
    Device d;
    std::string end;
    *why = identify_ipsw(path, r.device, &d);
    if (!why->ok()) end = "failed";
    else {
        report.set_device(d);
        if (status(h, d).busy) {
            *why = fail("running", "Shut this iOS down first.");
            end = "failed";
        } else if (const std::string blocker = install_blocker(h, d, false); !blocker.empty()) {
            *why = fail("failed", "Delete this iOS first: what is there cannot be built over.", blocker);
            end = "failed";
        } else end = build(h, r, d, path, from, watch, report, why);
    }
    if (path == copy) unlink(copy.c_str());
    return end;
}

// ---- the list ----
// The disk a tree takes. A file with two names counts once.
uint64_t tree_bytes(const std::string& root) {
    uint64_t sum = 0;
    std::set<std::pair<dev_t, ino_t>> linked;
    std::vector<std::string> dirs = {root};
    while (!dirs.empty()) {
        const std::string dir = dirs.back();
        dirs.pop_back();
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        while (const dirent* e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            const std::string path = dir + "/" + e->d_name;
            struct stat st;
            if (lstat(path.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) dirs.push_back(path);
            else if (st.st_nlink > 1 && !linked.emplace(st.st_dev, st.st_ino).second) continue;
            sum += (uint64_t)st.st_blocks * 512;
        }
        closedir(d);
    }
    return sum;
}

// What a package takes apart from the user's data. It does not change while the stamp stays, and walking a rootfs
// takes a while, so it is kept in <state>/sizes.
uint64_t system_bytes(const Host& h, const Layout& l) {
    struct stat st;
    if (stat((l.package + "/.purplish-package").c_str(), &st) != 0) return tree_bytes(l.package) - tree_bytes(l.overlay);
    const std::string file = h.state_dir + "/sizes", key = l.package.substr(l.package.rfind('/') + 1) + "@" +
                             std::to_string((long long)st.st_mtime) + "." + std::to_string((long long)st.st_ino);
    KeyValues kept = read_env_file(file);
    if (const std::string* v = find_value(kept, key)) return strtoull(v->c_str(), nullptr, 10);
    uint64_t own = tree_bytes(l.overlay);
    for (const char* part : {"", ".tmp"})
        if (is_file(l.pcache + part)) own += file_size(l.pcache + part);   // translated code comes and goes
    const uint64_t all = tree_bytes(l.package), n = all > own ? all - own : 0;
    std::string err;
    set_env_value(file, key, std::to_string(n), &err);
    return n;
}

std::string json_field(const std::string& json, const char* key) {
    const std::string k = std::string("\"") + key + "\":\"";
    const size_t p = json.find(k);
    if (p == std::string::npos) return "";
    const size_t e = json.find('"', p + k.size());
    return e == std::string::npos ? "" : json.substr(p + k.size(), e - p - k.size());
}

}  // namespace

std::string failure_json(const Failure& f) {
    std::string j = "{";
    json_text(j, "code", f.code);
    json_text(j, "message", f.message);
    json_text(j, "detail", f.detail);
    close_object(j);
    return j;
}

Failure identify_ipsw(const std::string& path, const std::string& want, Device* out) {
    if (path.compare(0, 5, "fd://") == 0 && lseek(atoi(path.c_str() + 5), 0, SEEK_CUR) < 0)
        return fail("cannot-tell", "This file has to be copied into the app before it can be checked.", strerror(errno));
    std::string err;
    ipsw::DevPtr dev = ipsw::open_file(path, &err);
    if (!dev) return fail("failed", "The file could not be opened.", err);
    const Failure not_ipsw = fail("not-ipsw", "This file is not an iOS firmware file (IPSW).");
    uint8_t magic[4] = {};
    if (dev->size() < 22 || !dev->read(0, magic, 4) || memcmp(magic, "PK\3\4", 4)) return not_ipsw;
    ipsw::Zip zip;
    if (!zip.open(dev, &err)) return damaged(err);   // it starts as a zip does: cut off, or broken at its end
    const ipsw::ZipEntry* e = zip.find("Restore.plist");
    if (!e) return not_ipsw;
    std::vector<uint8_t> bytes;
    plist::Value restore;
    if (!zip.read_all(*e, &bytes, &err) || !plist::parse(bytes.data(), bytes.size(), &restore, &err)) return damaged(err);
    auto text = [&](const char* key) {
        const plist::Value* v = restore.get(key);
        return v && v->is(plist::Value::Type::String) ? v->s : std::string();
    };
    const std::string version = text("ProductVersion"), build_no = text("ProductBuildVersion");
    std::set<std::string> products, boards;
    if (!text("ProductType").empty()) products.insert(text("ProductType"));
    if (const plist::Value* v = restore.get("SupportedProductTypes"))
        for (const plist::Value& p : v->a) products.insert(p.s);
    if (const plist::Value* v = restore.get("DeviceMap"))
        for (const plist::Value& m : v->a)
            if (const plist::Value* b = m.get("BoardConfig")) boards.insert(b->s);
    if (version.empty() || build_no.empty() || products.empty()) return damaged("Restore.plist does not say what this is");
    std::vector<Device> fits;
    for (const Device& d : devices()) {
        std::string board = d.board;
        std::transform(board.begin(), board.end(), board.begin(), ::tolower);
        bool on_board = boards.empty();
        for (std::string b : boards) {
            std::transform(b.begin(), b.end(), b.begin(), ::tolower);
            if (b == board) on_board = true;
        }
        if (d.build == build_no && products.count(d.product) && on_board) fits.push_back(d);
    }
    std::string named;
    for (const std::string& p : products) named += (named.empty() ? "" : ", ") + p;
    const std::string what = "iOS " + version + " (" + build_no + ") for " + named;
    if (fits.empty()) return fail("unsupported", "This IPSW is " + what + ", which Purplish does not run.");
    const Device* pick = &fits.front();
    if (!want.empty()) {
        pick = nullptr;
        for (const Device& d : fits)
            if (d.id == want) pick = &d;
        Device wanted;
        if (!pick)
            return fail("unsupported", "This IPSW is " + what +
                                           (find_device(want, &wanted) ? ", not iOS " + wanted.version + " for " + wanted.product : "") +
                                           ".",
                        what + ", wanted " + want);
    }
    if (!pick->unbuildable.empty()) return fail("unsupported", pick->unbuildable, what);
    if (out) *out = *pick;
    return Failure();
}

std::string identify_json(const Host& h, const std::string& path) {
    Device d;
    const Failure f = identify_ipsw(path, "", &d);
    if (!f.ok()) return "{\"ok\":false," + failure_json(f).substr(1);
    std::string j = "{\"ok\":true,";
    json_text(j, "device", d.id);
    json_text(j, "version", d.version);
    json_text(j, "build", d.build);
    json_text(j, "product", d.product);
    json_number(j, "needBytes", space_needed(d.ipsw_size));
    json_number(j, "freeBytes", h.free_bytes(h.state_dir));
    json_bool(j, "ready", status(h, d).state == PackageState::Ready);
    close_object(j);
    return j;
}

std::string run_job(const Host& h, const JobRequest& r, Failure* why) {
    Watch watch(r.control_file);
    Report report(r);
    *why = Failure();
    const std::string reserve = h.state_dir + kReserve;
    if (FILE* f = fopen(reserve.c_str(), "wb")) {
        const std::vector<char> zeros(256 << 10, 0);
        fwrite(zeros.data(), 1, zeros.size(), f);
        fclose(f);
    }
    std::string end = stopped(watch.poll_now());
    if (end.empty()) end = r.download ? download_job(h, r, watch, report, why) : file_job(h, r, watch, report, why);
    if (end.empty()) end = "done";
    if (end == "failed") h.say("job failed (" + why->code + "): " + why->detail);
    unlink(reserve.c_str());
    report.state(end, end == "failed" ? *why
                      : end == "cancelled" ? fail("cancelled", "Cancelled.")
                      : end == "paused" ? fail("interrupted", "Paused.")
                                        : Failure());
    return end;
}

std::string catalog_json(const Host& h, const std::string& job_status_file) {
    std::string job, job_device, job_state;
    if (!job_status_file.empty() && read_file(job_status_file, &job)) {
        job_device = json_field(job, "device");
        job_state = json_field(job, "state");
    }
    const bool active = job_state == "running" || job_state.compare(0, 8, "waiting-") == 0;
    const std::string job_stage = json_field(job, "stage");
    const KeyValues all = settings(h, nullptr);
    std::string j = "{";
    json_number(j, "freeBytes", h.free_bytes(h.state_dir));
    j += "\"devices\":[";
    bool first = true;
    for (const Device& d : devices()) {
        const Status s = status(h, d);
        const Layout l = layout(h, d);
        const std::string dest = h.state_dir + "/downloads/" + d.filename;
        const uint64_t partial = s.partial_download, saved = is_file(dest) ? file_size(dest) : 0;
        const bool here = exists(l.package);
        std::string state = s.state == PackageState::Ready        ? (s.busy ? "running" : "ready")
                            : s.busy                              ? "building"
                            : s.state == PackageState::Incomplete ? "broken"
                            : saved                               ? "downloaded"
                            : partial                             ? "partial"
                                                                  : "none";
        if (active && job_device == d.id) state = job_stage == "download" || job_stage == "verify" ? "downloading" : "building";
        uint64_t system = 0, user = 0, precompiled = 0;
        if (here && state != "building") {
            user = tree_bytes(l.overlay);
            system = system_bytes(h, l);
            for (const char* part : {"", ".tmp"})
                if (is_file(l.pcache + part)) precompiled += file_size(l.pcache + part);
        }
        const uint64_t have = std::min(saved ? d.ipsw_size : partial, d.ipsw_size);
        if (!first) j += ',';
        first = false;
        j += '{';
        json_text(j, "id", d.id);
        json_text(j, "os", d.os);
        json_text(j, "board", d.board);
        json_text(j, "product", d.product);
        json_text(j, "version", d.version);
        json_text(j, "build", d.build);
        json_text(j, "file", d.filename);
        json_text(j, "url", d.url);
        json_number(j, "ipswBytes", d.ipsw_size);
        json_number(j, "needBytes", space_needed(d.ipsw_size) + d.ipsw_size - have);
        json_text(j, "state", state);
        json_bool(j, "buildable", d.unbuildable.empty());
        json_text(j, "why", d.unbuildable);
        json_number(j, "packageBytes", system + user + precompiled);
        json_number(j, "precompiledBytes", precompiled);
        json_text(j, "jailbreak", s.jailbreak == JailbreakState::Installed ? "installed" : s.jailbreak == JailbreakState::Queued ? "queued" : "none");
        json_bool(j, "safeModeQueued", s.safe_mode_queued);
        json_text(j, "jailbreakError", s.jailbreak_error);
        json_number(j, "userBytes", user);
        json_bool(j, "userData", s.user_data);
        json_number(j, "partialBytes", partial);
        json_number(j, "savedIpswBytes", saved);
        close_object(j);
    }
    j += "]}";
    return j;
}

Failure erase_data(const Host& h, const Device& d) {
    std::string err;
    if (erase_user_data(h, d, &err, false) != Erase::Refused) return Failure();
    if (status(h, d).busy) return fail("running", "Shut this iOS down first.", err);
    return fail("failed", "The data could not be erased.", err);
}

Failure delete_ios(const Host& h, const Device& d) {
    std::string err;
    if (erase_device(h, d, &err) != Erase::Refused) return Failure();
    if (status(h, d).busy) return fail("running", "Shut this iOS down first.", err);
    return fail("failed", "The iOS could not be deleted.", err);
}

Failure jailbreak_device(const Host& h, const Device& d, const std::string& progress_file) {
    std::string err, ignored;
    int shown = -1;
    const bool ok = request_jailbreak(h, d, "", [&](const Progress& p) {
        const int permille = (int)(p.fraction * 1000);
        if (!progress_file.empty() && permille != shown) write_file(progress_file, std::to_string(shown = permille), &ignored);
        return true;
    }, &err);
    if (ok) return Failure();
    if (d.os.rfind("ios1.1", 0) == 0) return fail("unsupported", err + ".", err);
    return fail("failed", std::string(d.os.rfind("ios1.", 0) == 0 ? "Installer" : "Cydia") +
                              " could not be downloaded. Check the connection and try again.", err);
}

Failure safe_mode_next(const Host& h, const Device& d) {
    std::string err;
    if (request_safe_mode(h, d, &err)) return Failure();
    return fail("failed", "Safe Mode could not be set.", err);
}

Failure delete_precompiled(const Host& h, const Device& d) {
    DeviceLock lock(h, d);
    if (!lock.held()) return fail("running", "Shut this iOS down first.", lock.error());
    const std::string file = layout(h, d).pcache;
    for (const std::string& p : {file, file + ".tmp"})
        if (unlink(p.c_str()) != 0 && errno != ENOENT) return fail("failed", "The file could not be deleted.", p + ": " + strerror(errno));
    return Failure();
}

Failure delete_ipsw(const Host& h, const Device& d) {
    const std::string dest = h.state_dir + "/downloads/" + d.filename;
    if (!exists(dest) && !exists(dest + ".part") && !exists(dest + ".part.info")) return Failure();
    DeviceLock lock(h, d);   // not while it is built from
    if (!lock.held()) return fail("running", "Shut this iOS down first.", lock.error());
    for (const std::string& p : {dest, dest + ".part", dest + ".part.info"})
        if (unlink(p.c_str()) != 0 && errno != ENOENT) return fail("failed", "The file could not be deleted.", p + ": " + strerror(errno));
    return Failure();
}

void tidy(const Host& h) {
    unlink((h.state_dir + kReserve).c_str());
    unlink((h.state_dir + kPickedCopy).c_str());
    for (const Device& d : devices()) {
        if (!exists(h.state_dir + "/" + d.package + ".work")) continue;
        DeviceLock lock(h, d);
        std::string err;
        if (lock.held() && !recover(h, d, lock, &err)) h.say(err);
    }
}

}  // namespace purplish

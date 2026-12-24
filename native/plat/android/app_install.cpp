// app.h: installing an IPA into the running guest, as the iPhone app does (apprt/shared/ipa_server.h). T76.
//
// Before iOS boots, seed_apps puts the installer into the overlay, starts the loopback server and points the guest's
// App Store at it. An IPA given to purplish_app_install_ipa is checked and moved into a queue of the app's own,
// <work_dir>/ipa-queue/<overlay>/<number>-<tries>/<name>.ipa. One thread hands them to the guest one at a time and
// takes each file away when iOS has said "done" or "failed". An app restarts by ending this process (a guest restart,
// a stop, a crash), so what has no answer yet is still on disk and goes in after the next boot.
#include "plat/android/app.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../../apprt/shared/ipa_server.h"   // relative: the NDK check has no other -I
#include "../../../apprt/shared/seed_apps.h"

namespace {

const char* const kMedia = "/private/var/mobile/Media/Purplish";
// Handed to iOS this often without an answer (the run ended each time): given up, so that no IPA can stop iOS for good.
constexpr int kMaxTries = 3;

__attribute__((format(printf, 1, 2))) void logf(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[install] %s\n", line);
}

struct State {
    std::mutex mu;
    std::condition_variable wake;
    std::string overlay, queue;   // queue "": apps cannot be installed now
    std::string off;              // ... and why, for the user
    std::string os_version;
    IpaCpu cpu = IpaCpu::armv7;
    bool worker = false;
};
State& state() {
    static State* s = new State;   // never destroyed: the worker may be waiting on it when the process exits
    return *s;
}

struct Job {
    unsigned long number = 0;
    int tries = 0;
    std::string dir, file;   // full paths
};

std::vector<std::string> names_in(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) out.push_back(e->d_name);
        closedir(d);
    }
    return out;
}

// The queue holds two levels of our own: a folder for each job, with one file.
void remove_job(const std::string& dir) {
    for (const std::string& n : names_in(dir)) unlink((dir + "/" + n).c_str());
    rmdir(dir.c_str());
}

// The queued jobs, oldest first. Folders that are no whole job (a move the run ended in) are removed.
std::vector<Job> jobs_in(const std::string& queue) {
    std::vector<Job> out;
    for (const std::string& n : names_in(queue)) {
        Job j;
        if (n[0] == '.' || sscanf(n.c_str(), "%lu-%d", &j.number, &j.tries) != 2) continue;
        j.dir = queue + "/" + n;
        for (const std::string& f : names_in(j.dir)) j.file = j.dir + "/" + f;
        if (j.file.empty()) { rmdir(j.dir.c_str()); continue; }
        out.push_back(j);
    }
    std::sort(out.begin(), out.end(), [](const Job& a, const Job& b) { return a.number < b.number; });
    return out;
}

std::string base_name(const std::string& p) {
    const size_t a = p.find_last_of('/');
    return a == std::string::npos ? p : p.substr(a + 1);
}

bool make_dirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0700);
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// from becomes to, across file systems too; from is gone only when to is whole.
bool move_file(const std::string& from, const std::string& to) {
    if (rename(from.c_str(), to.c_str()) == 0) return true;
    if (errno != EXDEV) return false;
    const int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = out >= 0;
    std::vector<char> buf(1 << 16);
    while (ok) {
        const ssize_t r = read(in, buf.data(), buf.size());
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { ok = r == 0; break; }
        for (ssize_t done = 0; ok && done < r;) {
            const ssize_t w = write(out, buf.data() + done, (size_t)(r - done));
            if (w < 0 && errno == EINTR) continue;
            ok = w > 0;
            done += w;
        }
    }
    const int err = errno;
    close(in);
    if (out >= 0 && close(out) != 0) ok = false;
    if (ok) unlink(from.c_str());
    else {
        unlink(to.c_str());
        errno = err;
    }
    return ok;
}

// Folder name of an overlay's queue: an app queued for one iOS never goes into another.
std::string queue_key(const std::string& overlay) {
    uint64_t h = 1469598103934665603ull;   // FNV-1a
    for (unsigned char c : overlay) h = (h ^ c) * 1099511628211ull;
    char b[20];
    snprintf(b, sizeof b, "%016llx", (unsigned long long)h);
    return base_name(overlay) + "-" + b;
}

// One thread for the whole run. It sleeps without waking while the queue is empty.
void worker() {
    State& s = state();
    std::unique_lock<std::mutex> lk(s.mu);
    bool busy_said = false;
    for (;;) {
        std::vector<Job> jobs;
        s.wake.wait(lk, [&] { return !s.queue.empty() && !(jobs = jobs_in(s.queue)).empty(); });
        const Job job = jobs.front();
        const std::string overlay = s.overlay, name = base_name(job.file);
        // The installer in iOS writes this when it starts; seed() removed the last run's.
        struct stat st;
        if (lstat((overlay + kMedia + "/appinstalld.pid").c_str(), &st) != 0) {
            s.wake.wait_for(lk, std::chrono::milliseconds(500));
            continue;
        }
        if (job.tries >= kMaxTries) {
            logf("FAILED %s: iOS gave no answer %d times; dropped", name.c_str(), job.tries);
            remove_job(job.dir);
            continue;
        }
        lk.unlock();
        std::string guest_name, error;
        if (!seed_apps::hand_over(overlay, job.file, &guest_name, &error)) {
            const bool busy = error == "another app is installing";
            if (!busy || !busy_said) logf("%s: %s", name.c_str(), error.c_str());
            busy_said = busy;
            if (!busy) remove_job(job.dir);
            lk.lock();
            if (busy) s.wake.wait_for(lk, std::chrono::seconds(2));
            continue;
        }
        busy_said = false;
        // Counted from here: the run may end before iOS answers.
        const std::string counted = job.dir.substr(0, job.dir.rfind('-') + 1) + std::to_string(job.tries + 1);
        const bool moved = rename(job.dir.c_str(), counted.c_str()) == 0;
        logf("%s: handed to iOS", guest_name.c_str());
        const bool ok = seed_apps::follow(overlay, guest_name, nullptr, &error);
        lk.lock();
        if (ok) logf("DONE %s", guest_name.c_str());
        else logf("FAILED %s: %s", guest_name.c_str(), error.c_str());
        // A warm restart of iOS inside this process: it goes in again.
        if (ok || error != "iOS restarted during the install") remove_job(moved ? counted : job.dir);
    }
}

}  // namespace

void purplish_app_before_boot(const char* overlay, const char* package, const char* work_dir) {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.queue.clear();
    auto off = [&](const std::string& why, const std::string& log) {
        s.off = why;
        logf("apps cannot be installed while iOS runs: %s", log.empty() ? why.c_str() : log.c_str());
    };
    if (!overlay || !*overlay || !package || !*package || !work_dir || !*work_dir)
        return off("Apps cannot be added to this iOS.", "no overlay, package or work folder was given");
    seed_apps::Boot boot;
    boot.overlay = overlay;
    boot.rootfs = std::string(package) + "/rootfs";
    if (access((boot.rootfs + "/usr/sbin/syslogd").c_str(), F_OK) != 0) boot.rootfs = package;
    boot.os_version = ipa_guest_os_version(boot.rootfs);
    if (boot.os_version.empty())
        return off("Apps cannot be added to this iOS: its version cannot be read.", "");
    // As the iPhone app. Other versions keep only the installer `purplish plan` puts in for the boot itself.
    const int major = atoi(boot.os_version.c_str());
    if (major < 2 || major > 6)
        return off("Apps can be added while iOS runs on iOS 2 to 6 only. This is iOS " + boot.os_version +
                   ", which can take them only while it starts.", "");
    boot.profile = "ios" + boot.os_version;   // the store reads only the numbers
    boot.queue_kept = true;
    if (const char* dir = getenv("PURPLISH_GUEST_DIR")) boot.guest_dir = dir;
    if (!make_dirs(boot.overlay)) return off("Apps cannot be added: the iOS data folder cannot be made.", "");
    // Gone after an erase (the overlay is made again): what was queued for the old one is dropped.
    const std::string marker = boot.overlay + kMedia + "/host-queue";
    struct stat st;
    const bool erased = lstat(marker.c_str(), &st) != 0;
    std::string error;
    if (!seed_apps::seed(boot, &error)) return off("Apps cannot be added to this iOS.", error);
    const std::string queue = std::string(work_dir) + "/ipa-queue/" + queue_key(boot.overlay);
    if (!make_dirs(queue)) return off("Apps cannot be added: the app has no folder to hold them in.", "");
    for (const std::string& n : names_in(queue)) {
        if (erased) logf("%s: this iOS was erased; a queued app is dropped", n.c_str());
        if (erased || n[0] == '.') remove_job(queue + "/" + n);
    }
    mkdir((queue + "/.tmp").c_str(), 0700);   // emptied above: what a run that ended in a check left behind
    // seed() has made the folder and checked that no part of it is a link.
    if (const int fd = open(marker.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600); fd >= 0) close(fd);
    s.overlay = boot.overlay;
    s.queue = queue;
    s.off.clear();
    s.os_version = boot.os_version;
    s.cpu = ipa_macho_armv6_only(boot.rootfs + "/usr/sbin/syslogd") ? IpaCpu::armv6
            : access((boot.rootfs + "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7s").c_str(), F_OK) == 0
                ? IpaCpu::armv7s : IpaCpu::armv7;
    if (const size_t n = jobs_in(queue).size()) logf("%zu queued from the last run", n);
    if (!s.worker) {
        s.worker = true;
        std::thread(worker).detach();
    }
    s.wake.notify_all();
}

bool purplish_app_install_ipa(const char* path, char* why, size_t n) {
    State& s = state();
    if (why && n) why[0] = 0;
    std::string queue, off, os_version;
    IpaCpu cpu;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        queue = s.queue;
        off = s.off;
        os_version = s.os_version;
        cpu = s.cpu;
    }
    const std::string src = path ? path : "";
    std::string name = base_name(src);
    auto refuse = [&](const std::string& reason) {
        logf("%s: refused: %s", name.c_str(), reason.c_str());
        if (why && n) snprintf(why, n, "%s", reason.c_str());
        if (!src.empty()) unlink(src.c_str());
        return false;
    };
    if (queue.empty()) return refuse(off.empty() ? "Start iOS first." : off);
    struct stat st;
    if (stat(src.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return refuse("The file cannot be read.");
    if (!ipa_read_info(src, nullptr, nullptr, nullptr, nullptr))
        return refuse("This file is not an app: it has no readable Payload/*.app/Info.plist.");
    std::string reason = ipa_check_min_os(src, os_version);
    if (reason.empty()) reason = ipa_check_binary(src, cpu, queue + "/.tmp");
    if (!reason.empty()) return refuse(reason);

    // The guest and its status lines carry this name.
    while (!name.empty() && name[0] == '.') name.erase(0, 1);
    if (name.size() > 4 && !strcasecmp(name.c_str() + name.size() - 4, ".ipa")) name.resize(name.size() - 4);
    if (name.size() > 100) name.resize(100);
    name = (name.empty() ? "app" : name) + ".ipa";

    std::lock_guard<std::mutex> lk(s.mu);
    unsigned long number = 1;
    for (const Job& j : jobs_in(queue)) number = std::max(number, j.number + 1);
    char b[32];
    snprintf(b, sizeof b, "%08lu", number);
    // Made under another name and renamed when whole, so a job is never half there.
    const std::string making = queue + "/.new-" + b, job = queue + "/" + b + "-0";
    remove_job(making);
    if (mkdir(making.c_str(), 0700) != 0 || !move_file(src, making + "/" + name) || rename(making.c_str(), job.c_str()) != 0) {
        const int err = errno;
        remove_job(making);
        return refuse(err == ENOSPC ? "There is not enough free space." : std::string("It could not be kept: ") + strerror(err) + ".");
    }
    logf("%s: queued", name.c_str());
    s.wake.notify_all();
    return true;
}

size_t purplish_app_install_status(char* buf, size_t n) {
    return (size_t)snprintf(buf, n, "{\"waiting\":0,\"now\":\"\",\"done\":0,\"failed\":0,\"last\":\"\",\"error\":\"\"}");
}

// Per-task fd tables over shared host file descriptions.
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <atomic>
#include <map>
#include <set>

#include "kern/kernel.h"
#include "kern/hostio.h"

namespace kern {

HostFile::~HostFile() {
    if (dir) closedir((DIR*)dir);
    if (kqueue) kqueue_closed(fd);
    if (fd >= 0 && !keep) hostio::close(fd);
}

// --- advisory record locks -------------------------------------------------------------------------
// One table for all guest tasks (they share one host process, so the host's own fcntl locks could not
// tell them apart). A lock whose owner died or no longer has the file open is stale (task exit swaps the
// fd vector out without close()) and is dropped when it would otherwise conflict.
namespace {
struct LockEnt { FdTable* owner; RecLock l; };
using LockKey = std::pair<uint64_t, uint64_t>;
struct LockState {
    std::mutex mu;
    std::set<FdTable*> live;
    std::map<LockKey, std::vector<LockEnt>> locks;
};
LockState& LS() { static LockState s; return s; }
std::atomic<int> g_nlocks{0};   // total entries; close() only fstats the fd when nonzero

bool owner_valid(LockState& s, FdTable* o, const LockKey& k) { return s.live.count(o) && o->holds(k.first, k.second); }
bool overlaps(const RecLock& a, int64_t st, int64_t en) { return a.start <= en && st <= a.end; }
void recount(LockState& s) {
    int n = 0;
    for (auto& kv : s.locks) n += (int)kv.second.size();
    g_nlocks = n;
}
}  // namespace

int reclock_set(FdTable* owner, int pid, uint64_t dev, uint64_t ino, short type, int64_t start, int64_t end) {
    LockState& s = LS();
    std::lock_guard<std::mutex> g(s.mu);
    LockKey key{dev, ino};
    auto& vec = s.locks[key];
    if (type != 2 /* F_UNLCK */) {
        for (size_t i = 0; i < vec.size();) {
            auto& e = vec[i];
            if (e.owner != owner && overlaps(e.l, start, end) && (type == 3 || e.l.type == 3)) {
                if (!owner_valid(s, e.owner, key)) { vec.erase(vec.begin() + i); continue; }   // stale
                recount(s);
                return EAGAIN;
            }
            i++;
        }
    }
    // Remove [start, end] from this owner's locks (splitting those that straddle it).
    std::vector<LockEnt> out;
    for (auto& e : vec) {
        if (e.owner != owner || !overlaps(e.l, start, end)) { out.push_back(e); continue; }
        if (e.l.start < start) { LockEnt p = e; p.l.end = start - 1; out.push_back(p); }
        if (e.l.end > end) { LockEnt p = e; p.l.start = end + 1; out.push_back(p); }
    }
    if (type != 2) {
        RecLock n; n.pid = pid; n.type = type; n.start = start; n.end = end;
        out.push_back(LockEnt{owner, n});
        // Coalesce this owner's adjacent / overlapping locks of the same type.
        std::vector<LockEnt> mine, rest;
        for (auto& e : out) (e.owner == owner ? mine : rest).push_back(e);
        std::sort(mine.begin(), mine.end(), [](const LockEnt& a, const LockEnt& b) { return a.l.start < b.l.start; });
        std::vector<LockEnt> merged;
        for (auto& e : mine) {
            if (!merged.empty() && merged.back().l.type == e.l.type &&
                (merged.back().l.end == INT64_MAX || e.l.start <= merged.back().l.end + 1)) {
                merged.back().l.end = std::max(merged.back().l.end, e.l.end);
                merged.back().l.pid = pid;
            } else merged.push_back(e);
        }
        out = rest;
        out.insert(out.end(), merged.begin(), merged.end());
    }
    vec.swap(out);
    if (vec.empty()) s.locks.erase(key);
    recount(s);
    return 0;
}

bool reclock_get(FdTable* owner, uint64_t dev, uint64_t ino, short type, int64_t start, int64_t end, RecLock* out) {
    LockState& s = LS();
    std::lock_guard<std::mutex> g(s.mu);
    LockKey key{dev, ino};
    auto it = s.locks.find(key);
    if (it == s.locks.end()) return false;
    auto& vec = it->second;
    for (size_t i = 0; i < vec.size();) {
        auto& e = vec[i];
        if (e.owner != owner && overlaps(e.l, start, end) && (type == 3 || e.l.type == 3)) {
            if (!owner_valid(s, e.owner, key)) { vec.erase(vec.begin() + i); continue; }
            *out = e.l;
            return true;
        }
        i++;
    }
    if (vec.empty()) { s.locks.erase(it); }
    recount(s);
    return false;
}

void reclock_release(FdTable* owner, uint64_t dev, uint64_t ino) {
    LockState& s = LS();
    std::lock_guard<std::mutex> g(s.mu);
    auto it = s.locks.find({dev, ino});
    if (it == s.locks.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const LockEnt& e) { return e.owner == owner; }), vec.end());
    if (vec.empty()) s.locks.erase(it);
    recount(s);
}

void reclock_release_all(FdTable* owner) {
    if (!g_nlocks) return;
    LockState& s = LS();
    std::lock_guard<std::mutex> g(s.mu);
    for (auto it = s.locks.begin(); it != s.locks.end();) {
        auto& vec = it->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const LockEnt& e) { return e.owner == owner; }), vec.end());
        it = vec.empty() ? s.locks.erase(it) : std::next(it);
    }
    recount(s);
}

FdTable::FdTable() {
    LockState& s = LS();
    std::lock_guard<std::mutex> g(s.mu);
    s.live.insert(this);
}

FdTable::~FdTable() {
    reclock_release_all(this);
    LockState& s = LS();
    std::lock_guard<std::mutex> g(s.mu);
    s.live.erase(this);
}

void FdTable::release_locks() { reclock_release_all(this); }

bool FdTable::holds(uint64_t dev, uint64_t ino) {
    std::lock_guard<std::mutex> g(mu);
    for (auto& e : v) {
        struct stat st;
        if (e.f && e.f->fd >= 0 && ::fstat(e.f->fd, &st) == 0 && (uint64_t)st.st_dev == dev && (uint64_t)st.st_ino == ino) return true;
    }
    return false;
}

// POSIX: closing any descriptor of a file drops all of the process's record locks on it.
static void drop_locks_for(FdTable* t, HostFile& f) {
    if (!g_nlocks || f.fd < 0) return;
    struct stat st;
    if (::fstat(f.fd, &st) == 0) reclock_release(t, (uint64_t)st.st_dev, (uint64_t)st.st_ino);
}

int FdTable::install(FileRef f, int min, bool cloexec) {
    std::lock_guard<std::mutex> g(mu);
    if (min < 0) return -1;
    for (int i = min; i < (int)nofile_cur; i++) {
        if (i >= (int)v.size()) v.resize(i + 1);
        if (!v[i].f) { v[i] = Ent{std::move(f), cloexec}; return i; }
    }
    return -1;   // EMFILE
}

bool FdTable::install_at(int fd, FileRef f, bool cloexec) {
    if (fd < 0 || fd >= (int)nofile_cur) return false;
    FileRef old;
    {
        std::lock_guard<std::mutex> g(mu);
        if (fd >= (int)v.size()) v.resize(fd + 1);
        old = std::move(v[fd].f);
        v[fd] = Ent{std::move(f), cloexec};
    }
    // dup2 over an open fd closes it: drop its knotes (while `old` still holds the host fd open).
    if (old && !old->kqueue) kq_fd_closed(this, fd, old->fd);
    if (old) drop_locks_for(this, *old);
    return true;
}

FileRef FdTable::get(int fd) {
    std::lock_guard<std::mutex> g(mu);
    if (fd < 0 || fd >= (int)v.size()) return nullptr;
    return v[fd].f;
}

bool FdTable::close(int fd) {
    FileRef old;
    {
        std::lock_guard<std::mutex> g(mu);
        if (fd < 0 || fd >= (int)v.size() || !v[fd].f) return false;
        old = std::move(v[fd].f);
        v[fd].cloexec = false;
    }
    // Like XNU knote_fdclose: closing a guest fd removes the knotes registered on it, even when the
    // host file stays open through another reference (a forked child, SCM_RIGHTS). Done before
    // `old` can close the host fd, so the number cannot be reused under us.
    if (!old->kqueue) kq_fd_closed(this, fd, old->fd);
    drop_locks_for(this, *old);
    return true;
}

int FdTable::find_host(int hostfd) {
    std::lock_guard<std::mutex> g(mu);
    for (size_t i = 0; i < v.size(); i++)
        if (v[i].f && v[i].f->fd == hostfd) return (int)i;
    return -1;
}

void FdTable::copy_from(FdTable& o, bool fork) {
    std::vector<Ent> old;
    if (&o != this) {
        std::lock_guard<std::mutex> g(o.mu);
        std::lock_guard<std::mutex> g2(mu);
        old = std::move(v);
        v = o.v;
        nofile_cur = o.nofile_cur; nofile_max = o.nofile_max;
    }
    std::lock_guard<std::mutex> g3(mu);
    for (auto& e : v) {
        if (!e.f) continue;
        if ((fork && (e.f->kqueue || e.f->necp)) || (!fork && (e.cloexec || e.f->kqueue))) e = Ent{};
    }
}

}  // namespace kern

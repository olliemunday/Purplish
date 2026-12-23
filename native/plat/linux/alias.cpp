// plat/alias.h on Linux and Android (T20).
//
// Two methods (T02): "mremap" (MAP_SHARED|MAP_ANONYMOUS, duplicated with mremap(p, 0, len)) and, if
// the kernel refuses that, "memfd" (one memfd pool; a view is another mmap of the same offsets).
// PURPLISH_ALIAS=memfd picks the pool for testing.
//
// Both keep one table of what these calls have mapped: address -> object and offset. It is needed
// - to view a source that spans several mappings (the mirrored audio ring): one mremap over two
//   mappings would silently map the first object past its own range, so each piece is viewed
//   by itself;
// - by the pool, to know when the last view of a page is gone. Only then is the page punched out of
//   the file (so it reads zero next time) and its offset handed out again.
// Memory mapped here must therefore be unmapped with alias_unmap. With "mremap" a shared mapping
// made elsewhere can still be viewed; with "memfd" that fails (EINVAL).
// With "memfd" a view takes the protection the source was mapped with, not a later mprotect of it.
// alias_view_at leaves dst untouched when a source is no good. Only if the process runs out of
// mappings while moving the views into place is dst left unmapped.
// One lock covers the table and the mapping calls.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "plat/alias.h"
#include "plat/platform.h"

#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace plat {
namespace {

struct Obj {
    int fd = -1;             // memfd method: the pool, or our own dup of a mapped file
    bool pool = false;       // memfd method: offsets are pool offsets, counted per page
    bool file = false;       // a file mapping: never discarded
    bool writable = true;
    ~Obj() { if (fd >= 0 && !pool) close(fd); }
};
using ObjRef = std::shared_ptr<Obj>;

struct Ent { size_t len; ObjRef obj; uint64_t off; };
struct Piece { uintptr_t addr; size_t len; ObjRef obj; uint64_t off; };   // obj null: not mapped by us

struct State {
    std::mutex mu;
    std::map<uintptr_t, Ent> maps;
    bool memfd = false;
    ObjRef pool;                          // memfd method only
    uint64_t pool_end = 0;
    std::map<uint64_t, uint64_t> freed;   // pool offset -> length
    std::vector<uint32_t> refs;           // per pool page: how many mappings

    State() {
        const char* want = getenv("PURPLISH_ALIAS");
        memfd = (want && !strcmp(want, "memfd")) || !probe_mremap();
        if (!memfd) return;
        pool = std::make_shared<Obj>();
        pool->pool = true;
        pool->fd = memfd_create("purplish-alias", MFD_CLOEXEC);
        if (pool->fd < 0) perror("[mem] alias pool memfd_create");   // every alias_alloc then fails
    }

    static bool probe_mremap() {
        const size_t ps = page_size();
        void* p = mmap(nullptr, ps, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return false;
        void* q = mremap(p, 0, ps, MREMAP_MAYMOVE);
        bool ok = false;
        if (q != MAP_FAILED) {
            *(volatile uint32_t*)p = 0x1234abcdu;
            ok = *(volatile uint32_t*)q == 0x1234abcdu;
            munmap(q, ps);
        }
        munmap(p, ps);
        return ok;
    }

    // ---- pool offsets (memfd method), mu held ----
    bool pool_take(size_t len, uint64_t* off) {
        for (auto it = freed.begin(); it != freed.end(); ++it) {
            if (it->second < len) continue;
            *off = it->first;
            const uint64_t rest = it->second - len;
            freed.erase(it);
            if (rest) freed[*off + len] = rest;
            return true;
        }
        if (ftruncate(pool->fd, (off_t)(pool_end + len)) != 0) return false;
        *off = pool_end;
        pool_end += len;
        refs.resize(pool_end / page_size(), 0);
        return true;
    }
    void pool_put(uint64_t off, uint64_t len) {
        auto next = freed.lower_bound(off);
        if (next != freed.end() && off + len == next->first) { len += next->second; next = freed.erase(next); }
        if (next != freed.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == off) { prev->second += len; return; }
        }
        freed[off] = len;
    }
    void ref(const ObjRef& o, uint64_t off, size_t len) {
        if (!o->pool) return;
        for (size_t i = off / page_size(), e = (off + len) / page_size(); i < e; i++) refs[i]++;
    }
    void unref(const ObjRef& o, uint64_t off, size_t len) {
        if (!o->pool) return;
        const size_t ps = page_size();
        for (size_t i = off / ps, e = (off + len) / ps; i < e;) {
            if (--refs[i]) { i++; continue; }
            size_t j = i + 1;
            while (j < e && refs[j] == 1) refs[j++] = 0;
            // If the hole cannot be punched the old bytes stay, so that space is not handed out again.
            if (fallocate(o->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(i * ps), (off_t)((j - i) * ps)) == 0)
                pool_put(i * ps, (j - i) * ps);
            else
                perror("[mem] alias pool punch hole");
            i = j;
        }
    }

    // ---- table, mu held ----
    void add(uintptr_t a, size_t len, ObjRef o, uint64_t off) {
        ref(o, off, len);
        maps[a] = Ent{len, std::move(o), off};
    }
    // Takes [a, a+len) out of the table; what was there goes to `gone` (the caller releases it).
    void cut(uintptr_t a, size_t len, std::vector<Ent>& gone) {
        const uintptr_t end = a + len;
        auto it = maps.upper_bound(a);
        if (it != maps.begin()) --it;
        while (it != maps.end() && it->first < end) {
            const uintptr_t s = it->first, e = s + it->second.len;
            if (e <= a) { ++it; continue; }
            const Ent m = it->second;
            it = maps.erase(it);
            const uintptr_t cs = std::max(s, a), ce = std::min(e, end);
            gone.push_back(Ent{ce - cs, m.obj, m.off + (cs - s)});
            if (s < a) maps[s] = Ent{a - s, m.obj, m.off};
            if (e > end) it = maps.emplace(end, Ent{e - end, m.obj, m.off + (end - s)}).first;
        }
    }
    void release(const std::vector<Ent>& gone) {
        for (const Ent& g : gone) unref(g.obj, g.off, g.len);
    }
    // The source cut into runs that are each one object at consecutive offsets.
    bool pieces(uintptr_t a, size_t len, std::vector<Piece>& out) {
        const uintptr_t end = a + len;
        while (a < end) {
            Piece p{a, 0, nullptr, 0};
            auto it = maps.upper_bound(a);
            if (it != maps.begin() && std::prev(it)->first + std::prev(it)->second.len > a) {
                auto cur = std::prev(it);
                p.obj = cur->second.obj;
                p.off = cur->second.off + (a - cur->first);
                p.len = std::min<uintptr_t>(cur->first + cur->second.len, end) - a;
            } else {
                if (memfd) { errno = EINVAL; return false; }
                p.len = std::min<uintptr_t>(it == maps.end() ? end : it->first, end) - a;
            }
            a += p.len;
            if (!out.empty() && out.back().obj == p.obj && (!p.obj || out.back().off + out.back().len == p.off))
                out.back().len += p.len;
            else
                out.push_back(std::move(p));
        }
        return true;
    }
    // A new mapping of one piece, anywhere. MAP_FAILED with errno set.
    void* raw_view(const Piece& p) {
        if (memfd)
            return mmap(nullptr, p.len, PROT_READ | (p.obj->writable ? PROT_WRITE : 0), MAP_SHARED, p.obj->fd, (off_t)p.off);
        return mremap((void*)p.addr, 0, p.len, MREMAP_MAYMOVE);   // EINVAL for a private source
    }
    // Views of every piece, anywhere, then moved to dst. *lost: the failure left dst unmapped, so the
    // caller must not unmap it again (another thread may have mapped there since).
    bool place(uintptr_t dst, const std::vector<Piece>& ps, bool* lost) {
        std::vector<void*> tmp;
        for (const Piece& p : ps) {
            void* t = raw_view(p);
            if (t == MAP_FAILED) {
                const int err = errno;
                for (size_t i = 0; i < tmp.size(); i++) munmap(tmp[i], ps[i].len);
                errno = err;
                return false;
            }
            tmp.push_back(t);
        }
        size_t total = 0;
        for (const Piece& p : ps) total += p.len;
        std::vector<Ent> gone;
        uintptr_t at = dst;
        for (size_t i = 0; i < ps.size(); i++) {
            if (mremap(tmp[i], ps[i].len, ps[i].len, MREMAP_MAYMOVE | MREMAP_FIXED, (void*)at) == MAP_FAILED) {
                // Out of mappings; the call may already have unmapped its target. Give all of dst up.
                const int err = errno;
                for (size_t j = i; j < ps.size(); j++) munmap(tmp[j], ps[j].len);
                munmap((void*)dst, total);
                *lost = true;
                cut(dst, total, gone);
                release(gone);
                errno = err;
                return false;
            }
            at += ps[i].len;
        }
        cut(dst, total, gone);
        at = dst;
        for (const Piece& p : ps) {   // new references before the old ones drop: dst may have held the same pages
            add(at, p.len, p.obj ? p.obj : std::make_shared<Obj>(), p.off);
            at += p.len;
        }
        release(gone);
        return true;
    }
};

State& state() { static State* s = new State; return *s; }   // never destroyed: mappings outlive static dtors

bool whole_pages(const void* a, size_t len) {
    const size_t mask = page_size() - 1;
    if (len && !((uintptr_t)a & mask) && !(len & mask) && (uintptr_t)a + len >= (uintptr_t)a) return true;
    errno = EINVAL;
    return false;
}

}  // namespace

void* alias_alloc(size_t len) {
    if (!whole_pages(nullptr, len)) return nullptr;
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    if (!s.memfd) {
        void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return nullptr;
        s.add((uintptr_t)p, len, std::make_shared<Obj>(), 0);
        return p;
    }
    uint64_t off = 0;
    if (s.pool->fd < 0 || !s.pool_take(len, &off)) return nullptr;
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, s.pool->fd, (off_t)off);
    if (p == MAP_FAILED) { const int err = errno; s.pool_put(off, len); errno = err; return nullptr; }
    s.add((uintptr_t)p, len, s.pool, off);
    return p;
}

void* alias_view(void* src, size_t len) {
    if (!src || !whole_pages(src, len)) { errno = EINVAL; return nullptr; }
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    std::vector<Piece> ps;
    if (!s.pieces((uintptr_t)src, len, ps)) return nullptr;
    if (ps.size() == 1) {
        void* v = s.raw_view(ps[0]);
        if (v == MAP_FAILED) return nullptr;
        s.add((uintptr_t)v, len, ps[0].obj ? ps[0].obj : std::make_shared<Obj>(), ps[0].off);
        return v;
    }
    void* r = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) return nullptr;
    bool lost = false;
    if (!s.place((uintptr_t)r, ps, &lost)) {
        const int err = errno;
        if (!lost) munmap(r, len);
        errno = err;
        return nullptr;
    }
    return r;
}

bool alias_view_at(void* dst, void* src, size_t len) {
    if (!dst || !src || !whole_pages(dst, len) || !whole_pages(src, len)) { errno = EINVAL; return false; }
    if ((uintptr_t)dst < (uintptr_t)src + len && (uintptr_t)src < (uintptr_t)dst + len) { errno = EINVAL; return false; }
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    std::vector<Piece> ps;
    bool lost = false;
    return s.pieces((uintptr_t)src, len, ps) && s.place((uintptr_t)dst, ps, &lost);
}

void* alias_map_file(int fd, int64_t off, size_t len, bool writable) {
    if (off < 0 || !whole_pages(nullptr, len) || (off & (int64_t)(page_size() - 1))) { errno = EINVAL; return nullptr; }
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    void* p = mmap(nullptr, len, PROT_READ | (writable ? PROT_WRITE : 0), MAP_SHARED, fd, (off_t)off);
    if (p == MAP_FAILED) return nullptr;
    ObjRef o = std::make_shared<Obj>();
    o->file = true;
    o->writable = writable;
    if (s.memfd && (o->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) {
        const int err = errno;
        munmap(p, len);
        errno = err;
        return nullptr;
    }
    s.add((uintptr_t)p, len, std::move(o), (uint64_t)off);
    return p;
}

void alias_unmap(void* p, size_t len) {
    if (!p || !len) return;
    const size_t mask = page_size() - 1;
    len = (len + mask) & ~mask;
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    if (munmap(p, len) != 0) { perror("[mem] alias_unmap"); return; }
    std::vector<Ent> gone;
    s.cut((uintptr_t)p, len, gone);
    s.release(gone);
}

bool alias_discard(void* rw, size_t len) {
    if (!rw || !whole_pages(rw, len)) { errno = EINVAL; return false; }
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    const uintptr_t a = (uintptr_t)rw, end = a + len;
    auto it = s.maps.upper_bound(a);
    if (it != s.maps.begin()) --it;
    for (; it != s.maps.end() && it->first < end; ++it)
        if (it->first + it->second.len > a && it->second.obj->file) { errno = EINVAL; return false; }   // would punch the file
    return madvise(rw, len, MADV_REMOVE) == 0;
}

const char* alias_method() { return state().memfd ? "memfd" : "mremap"; }

}  // namespace plat

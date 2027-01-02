// mmap and plat/alias.h on Windows placeholders. Every mapping made here is a run of pieces, each exactly one placeholder
// filled with private memory, a view of a pagefile section or a view of a file. Placeholders split at 4K, so Linux's
// "any page range" holds. Replacing part of a view takes it away for a moment: a thread that touches the rest meanwhile
// faults, waits for the lock in the exception handler and goes on.
#include "plat/win/lx_int.h"
#include "plat/alias.h"

#include <stdarg.h>

namespace lx {
namespace {
constexpr uint64_t kPage = 4096;
constexpr uint64_t up(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }

using VirtualAlloc2_t = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3_t = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
using UnmapViewOfFile2_t = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
struct Api {
    HMODULE k = GetModuleHandleW(L"kernelbase.dll");
    VirtualAlloc2_t alloc = (VirtualAlloc2_t)(void*)GetProcAddress(k, "VirtualAlloc2");
    MapViewOfFile3_t map = (MapViewOfFile3_t)(void*)GetProcAddress(k, "MapViewOfFile3");
    UnmapViewOfFile2_t unmap = (UnmapViewOfFile2_t)(void*)GetProcAddress(k, "UnmapViewOfFile2");
};
const Api& api() { static const Api a; return a; }
constexpr ULONG kReserve = 0x2000, kCommit = 0x1000, kRelease = 0x8000, kPlaceholder = 0x40000, kReplace = 0x4000, kPreserve = 2, kCoalesce = 1;

struct Section {
    HANDLE h;
    bool file, cow;
    ~Section() { CloseHandle(h); }
};
using Sec = std::shared_ptr<Section>;
struct Piece {
    uint64_t len;
    Sec sec;          // null: private memory
    uint64_t off = 0;
    uint64_t view = 0;   // bytes mapped: less than len at the end of a file
};
Lock g_mu;
std::map<uint64_t, Piece>& pieces() { static auto* m = new std::map<uint64_t, Piece>; return *m; }
thread_local int t_inside = 0;   // this thread holds g_mu for writing
struct Change {
    Change() { g_mu.lock(); t_inside++; }
    ~Change() { t_inside--; g_mu.unlock(); }
};

DWORD protection(int prot, bool cow) {
    const bool w = prot & PROT_WRITE, x = prot & PROT_EXEC;
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return PAGE_NOACCESS;
    if (w) return x ? (cow ? PAGE_EXECUTE_WRITECOPY : PAGE_EXECUTE_READWRITE) : (cow ? PAGE_WRITECOPY : PAGE_READWRITE);
    return x ? PAGE_EXECUTE_READ : PAGE_READONLY;
}
bool can(DWORD p, int rw) {   // rw: 0 read, 1 write, 8 execute
    if (p & PAGE_GUARD) return false;
    p &= 0xff;
    if (rw == 1) return p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
    if (rw == 8) return p >= PAGE_EXECUTE;
    return p != PAGE_NOACCESS && p != PAGE_EXECUTE && p != 0;
}
struct Run { uint64_t off, len; DWORD prot; };   // prot 0: reserved only
std::vector<Run> runs_of(uint64_t at, uint64_t len) {
    std::vector<Run> v;
    for (uint64_t a = at; a < at + len;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((void*)a, &m, sizeof m)) break;
        const uint64_t e = std::min(at + len, (uint64_t)m.BaseAddress + m.RegionSize);
        v.push_back({a - at, e - a, m.State == MEM_COMMIT ? m.Protect & 0xff : 0});
        a = e;
    }
    return v;
}
void* hole(uint64_t len) { return api().alloc(GetCurrentProcess(), nullptr, len, kReserve | kPlaceholder, PAGE_NOACCESS, nullptr, 0); }
bool split(uint64_t at, uint64_t len) { return VirtualFree((void*)at, len, kRelease | kPreserve); }

int report(const char* what, uint64_t at, uint64_t len) {
    const DWORD e = GetLastError();
    fprintf(stderr, "[mem] %s %llx+%llx: error %lu\n", what, (unsigned long long)at, (unsigned long long)len, e);
    return e == ERROR_COMMITMENT_LIMIT || e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_NO_SYSTEM_RESOURCES ? -ENOMEM : -EINVAL;
}
// One placeholder of exactly [at, at+p.len) becomes the piece.
int fill(uint64_t at, const Piece& p, int prot) {
    void* r;
    if (!p.sec) {
        const bool none = protection(prot, false) == PAGE_NOACCESS;
        r = api().alloc(GetCurrentProcess(), (void*)at, p.len, kReserve | kReplace | (none ? 0 : kCommit), protection(prot, false), nullptr, 0);
    } else {
        // The widest rights, so mprotect can give them later; private file pages get theirs when asked (writable ones
        // are charged against the commit limit).
        const DWORD wide = p.sec->cow ? (prot & PROT_WRITE ? PAGE_WRITECOPY : PAGE_READONLY)
                           : p.sec->file ? PAGE_READWRITE : PAGE_EXECUTE_READWRITE;
        r = api().map(p.sec->h, GetCurrentProcess(), (void*)at, p.off, p.view, kReplace, wide, nullptr, 0);
        if (!r && p.sec->file && !p.sec->cow) r = api().map(p.sec->h, GetCurrentProcess(), (void*)at, p.off, p.view, kReplace, PAGE_READONLY, nullptr, 0);
        const DWORD want = protection(p.sec->file ? prot & ~PROT_EXEC : prot, p.sec->cow);
        DWORD was;
        if (r && want != wide) VirtualProtect(r, p.len, want, &was);
    }
    if (!r) return report("cannot map", at, p.len);
    pieces()[at] = p;
    return 0;
}
void restore(uint64_t at, uint64_t skip, uint64_t len, const std::vector<Run>& runs) {   // [skip, skip+len) of the old piece
    for (const Run& r : runs) {
        const uint64_t a = std::max(r.off, skip), b = std::min(r.off + r.len, skip + len);
        DWORD was;
        if (a < b && r.prot) VirtualProtect((void*)(at + a - skip), b - a, r.prot, &was);
    }
}
using Spans = std::vector<std::pair<uint64_t, uint64_t>>;   // address, length
// [at, at+len) becomes placeholders (holes stay holes), one for each span in `made`. Returns their bytes.
uint64_t punch(uint64_t at, uint64_t len, Spans* made = nullptr) {
    auto& m = pieces();
    const uint64_t end = at + len;
    auto it = m.upper_bound(at);
    if (it != m.begin()) {
        auto p = std::prev(it);
        if (p->first + p->second.len > at) it = p;
    }
    uint64_t done = 0;
    while (it != m.end() && it->first < end) {
        const uint64_t ps = it->first, pe = ps + it->second.len, s = std::max(ps, at), e = std::min(pe, end);
        const Piece p = it->second;
        it = m.erase(it);
        const bool whole = s == ps && e == pe;
        if (!p.sec) {
            if (!split(s, e - s)) report("cannot free", s, e - s);
            if (ps < s) m[ps] = {s - ps, nullptr, 0, 0};
            if (e < pe) m[e] = {pe - e, nullptr, 0, 0};
        } else {
            std::vector<Run> runs;
            std::string keep;   // private pages already written would be lost
            if (!whole) {
                runs = runs_of(ps, pe - ps);
                if (p.sec->cow)
                    for (const Run& r : runs) if (r.prot == PAGE_READWRITE || r.prot == PAGE_WRITECOPY) { keep.assign((char*)ps, p.view); break; }
            }
            if (!api().unmap(GetCurrentProcess(), (void*)ps, kPreserve)) report("cannot unmap", ps, pe - ps);
            if (ps < s) split(ps, s - ps);
            if (e < pe) split(s, e - s);
            auto again = [&](uint64_t a, uint64_t b) {
                if (a >= b) return;
                const uint64_t skip = a - ps;
                Piece q{b - a, p.sec, p.off + skip, std::min(p.view, b - ps) - skip};
                if (keep.empty()) { if (!fill(a, q, PROT_READ | (p.sec->cow ? 0 : PROT_WRITE))) restore(a, skip, b - a, runs); return; }
                q = {b - a, nullptr, 0, 0};
                if (fill(a, q, PROT_READ | PROT_WRITE)) return;
                memcpy((void*)a, keep.data() + skip, std::min(keep.size() - skip, b - a));
                for (Run& r : runs) if (r.prot == PAGE_WRITECOPY) r.prot = PAGE_READWRITE;
                restore(a, skip, b - a, runs);
            };
            again(ps, s);
            again(e, pe);
        }
        done += e - s;
        if (made) made->push_back({s, e - s});
    }
    return done;
}
// Placeholders go back to the system. Each is freed once, by its own address: the heap can take an address the moment it
// is free, so looking at what is there afterwards (VirtualQuery) and freeing that would free the heap's new block.
void release(const Spans& v) {
    for (auto& [a, n] : v) if (!VirtualFree((void*)a, 0, kRelease)) report("cannot release", a, n);
}
void release_joined(uint64_t at, uint64_t len) {   // [at, at+len) is placeholders only, split anyhow
    VirtualFree((void*)at, len, kRelease | kCoalesce);   // fails when it is one already
    release({{at, len}});
}
// Fills [at, at+sum of len) with `want`, in order. The range must be placeholders only.
int fill_all(uint64_t at, uint64_t len, const std::vector<std::pair<Piece, int>>& want, bool many) {
    if (many) VirtualFree((void*)at, len, kRelease | kCoalesce);   // fails when it is one already
    uint64_t a = at, left = len;
    for (auto& [p, prot] : want) {
        if (left > p.len && !split(a, p.len)) { const int e = report("cannot split", a, p.len); punch(at, a - at); release_joined(at, len); return e; }
        if (const int e = fill(a, p, prot)) {
            punch(at, a - at);
            release_joined(at, len);
            return e;
        }
        a += p.len;
        left -= p.len;
    }
    return 0;
}
int64_t place(void* at, uint64_t len, const std::vector<std::pair<Piece, int>>& want) {
    if (!at) {
        at = hole(len);
        if (!at) return -ENOMEM;
        const int e = fill_all((uint64_t)at, len, want, false);
        return e ? e : (int64_t)at;
    }
    Spans made;
    if (punch((uint64_t)at, len, &made) != len) {   // holes: only whole free 64K units could be had
        MEMORY_BASIC_INFORMATION m;
        if (VirtualQuery(at, &m, sizeof m) && m.State == MEM_FREE && m.RegionSize >= len &&
            api().alloc(GetCurrentProcess(), at, len, kReserve | kPlaceholder, PAGE_NOACCESS, nullptr, 0)) {
        } else { release(made); return -ENOMEM; }
    }
    const int e = fill_all((uint64_t)at, len, want, true);
    return e ? e : (int64_t)at;
}
int file_pieces(Obj* o, uint64_t off, uint64_t len, int prot, bool shared, std::vector<std::pair<Piece, int>>* out) {
    HANDLE h = file_handle(o);
    if (!h) return -ENODEV;
    const int acc = o->flags & O_ACCMODE;
    if (acc == O_WRONLY || (shared && (prot & PROT_WRITE) && acc != O_RDWR)) return -EACCES;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size)) return -win_errno(GetLastError());
    const uint64_t have = (uint64_t)size.QuadPart > off ? std::min((uint64_t)size.QuadPart - off, len) : 0;
    if (have) {
        const bool rw = shared && acc == O_RDWR;
        HANDLE s = CreateFileMappingW(h, nullptr, rw ? PAGE_READWRITE : shared ? PAGE_READONLY : PAGE_WRITECOPY, 0, 0, nullptr);
        if (!s) return -win_errno(GetLastError());
        out->push_back({Piece{up(have), Sec(new Section{s, true, !shared}), off, have}, prot});
    }
    if (up(have) < len) out->push_back({Piece{len - up(have), nullptr, 0, 0}, prot});   // Linux: SIGBUS; zeros do no harm
    return 0;
}
int64_t map_file(void* at, uint64_t len, int prot, bool shared, int fd, int64_t off) {
    Ref o = get(fd);
    if (!o) return -EBADF;
    std::vector<std::pair<Piece, int>> want;
    if (const int e = file_pieces(o.get(), (uint64_t)off, len, prot, shared, &want)) return e;
    Change c;
    return place(at, len, want);
}
Sec new_section(uint64_t len) {
    HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, (DWORD)(len >> 32), (DWORD)len, nullptr);
    return s ? Sec(new Section{s, false, false}) : nullptr;
}
int64_t map_anon_shared(void* at, uint64_t len, int prot) {
    Sec s = new_section(len);
    if (!s) return -ENOMEM;
    Change c;
    return place(at, len, {{Piece{len, s, 0, len}, prot}});
}
bool bad(const void* p, size_t n) { return !n || ((uintptr_t)p & (kPage - 1)) || (n & (kPage - 1)); }
// Another view of [src, src+len): what it is made of. Lock held.
int view_of(uint64_t src, uint64_t len, std::vector<std::pair<Piece, int>>* want, std::vector<Run>* prot) {
    auto& m = pieces();
    for (uint64_t a = src; a < src + len;) {
        auto it = m.upper_bound(a);
        if (it == m.begin()) return -EINVAL;
        --it;
        const Piece& p = it->second;
        const uint64_t skip = a - it->first;
        if (skip >= p.len || !p.sec || p.sec->cow) return -EINVAL;
        const uint64_t n = std::min(p.len - skip, src + len - a);
        want->push_back({Piece{n, p.sec, p.off + skip, std::min(p.view - skip, n)}, PROT_READ | PROT_WRITE});
        a += n;
    }
    *prot = runs_of(src, len);
    return 0;
}
int64_t alias(void* dst, void* src, uint64_t len) {
    Change c;
    std::vector<std::pair<Piece, int>> want;
    std::vector<Run> prot;
    if (const int e = view_of((uint64_t)src, len, &want, &prot)) return e;
    const int64_t r = place(dst, len, want);
    if (r > 0 || r < -4096) restore((uint64_t)r, 0, len, prot);
    return r;
}

// ---- faults ----
extern "C" int lx_safe_copy(void* to, const void* from, size_t n);
extern "C" char lx_safe_copy_at[], lx_safe_copy_bad[];
asm(R"(
    .globl lx_safe_copy, lx_safe_copy_at, lx_safe_copy_bad
lx_safe_copy:
    movq %rdi, %r9
    movq %rsi, %r10
    movq %rcx, %rdi
    movq %rdx, %rsi
    movq %r8, %rcx
lx_safe_copy_at:
    rep movsb
    movq %r9, %rdi
    movq %r10, %rsi
    xorl %eax, %eax
    ret
lx_safe_copy_bad:
    movq %r9, %rdi
    movq %r10, %rsi
    movl $1, %eax
    ret
)");
bool ready(uint64_t at, int rw) {   // takes the lock: waits for a change under way
    HoldShared h(g_mu);
    MEMORY_BASIC_INFORMATION m;
    return VirtualQuery((void*)at, &m, sizeof m) && m.State == MEM_COMMIT && can(m.Protect, rw);
}
void module_of(uint64_t pc, char* out, size_t n) {
    HMODULE m = nullptr;
    wchar_t w[260] = L"?";
    if (GetModuleHandleExW(6, (LPCWSTR)pc, &m)) GetModuleFileNameW(m, w, 260);
    const wchar_t* b = wcsrchr(w, L'\\');
    snprintf(out, n, "%ls+0x%llx", b ? b + 1 : w, (unsigned long long)(m ? pc - (uint64_t)m + 0x140000000ull : pc));
}
LONG CALLBACK on_crash(EXCEPTION_POINTERS* x) {   // nobody took it: say where, then let Windows end the process
    const auto* r = x->ExceptionRecord;
    char m[320];
    module_of((uint64_t)r->ExceptionAddress, m, sizeof m);
    fprintf(stderr, "[crash] code %08lx at %s thread %lu", r->ExceptionCode, m, GetCurrentThreadId());
    if (r->NumberParameters >= 2) fprintf(stderr, " %s %llx", r->ExceptionInformation[0] == 1 ? "writing" : "reading", (unsigned long long)r->ExceptionInformation[1]);
    const auto* c = x->ContextRecord;
    fprintf(stderr, "\n[crash] rax %llx rbx %llx rcx %llx rdx %llx rsi %llx rdi %llx rbp %llx rsp %llx r8 %llx r9 %llx r10 %llx r11 %llx r12 %llx r13 %llx r14 %llx r15 %llx\n",
            c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15);
    CONTEXT u = *c;
    for (int i = 0; i < 40 && u.Rip; i++) {
        module_of(u.Rip, m, sizeof m);
        fprintf(stderr, "[crash]   %s\n", m);
        DWORD64 base;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(u.Rip, &base, nullptr);
        if (!f) {
            MEMORY_BASIC_INFORMATION q;
            if (!VirtualQuery((void*)u.Rsp, &q, sizeof q) || q.State != MEM_COMMIT) break;
            u.Rip = *(DWORD64*)u.Rsp;
            u.Rsp += 8;
            continue;
        }
        void* hd;
        DWORD64 est;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, u.Rip, f, &u, &hd, &est, nullptr);
    }
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
LONG CALLBACK on_fault(EXCEPTION_POINTERS* x) {
    const auto* r = x->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && r->ExceptionCode != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
    static thread_local uint64_t last_at = 0, last_pc = 0;
    static thread_local int tries = 0;
    const uint64_t at = r->ExceptionInformation[1], pc = x->ContextRecord->Rip;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !t_inside && at >= 0x10000 && at < (1ull << 47)) {
        if (at != last_at || pc != last_pc) { last_at = at; last_pc = pc; tries = 0; }
        if (++tries < 100 && ready(at, (int)r->ExceptionInformation[0])) return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (pc == (uint64_t)lx_safe_copy_at) { x->ContextRecord->Rip = (uint64_t)lx_safe_copy_bad; return EXCEPTION_CONTINUE_EXECUTION; }
    return EXCEPTION_CONTINUE_SEARCH;
}
struct Handlers {
    Handlers() {
        AddVectoredExceptionHandler(1, on_fault);
        SetUnhandledExceptionFilter(on_crash);
    }
} g_handlers;
}  // namespace

bool mem_settled(const void* p, size_t n, bool write) {
    HoldShared h(g_mu);
    for (uint64_t a = (uint64_t)p, e = a + n; a < e;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((void*)a, &m, sizeof m) || m.State != MEM_COMMIT || !can(m.Protect, write)) return false;
        a = (uint64_t)m.BaseAddress + m.RegionSize;
    }
    return true;
}
bool safe_copy(void* to, const void* from, size_t n) { return !n || !lx_safe_copy(to, from, n); }
}  // namespace lx

using namespace lx;
extern "C" {
void* lx_mmap(void* at, size_t n, int prot, int flags, int fd, lx_off_t off) {
    const bool fixed = flags & MAP_FIXED, shared = flags & MAP_SHARED;
    if (!n || (fixed && ((uintptr_t)at & (kPage - 1))) || (off & (int64_t)(kPage - 1)) || off < 0) { errno = EINVAL; return MAP_FAILED; }
    if (!fixed) at = nullptr;   // a hint only
    n = up(n);
    int64_t r;
    if (!(flags & MAP_ANONYMOUS)) r = map_file(at, n, prot, shared, fd, off);
    else if (shared) r = map_anon_shared(at, n, prot);
    else {
        Change c;
        r = place(at, n, {{Piece{n, nullptr, 0, 0}, prot}});
    }
    if (r < 0 && r > -4096) { errno = (int)-r; return MAP_FAILED; }
    return (void*)r;
}
int lx_munmap(void* p, size_t n) {
    if (!n || ((uintptr_t)p & (kPage - 1))) return ret(-EINVAL);
    Change c;
    Spans made;
    punch((uint64_t)p, up(n), &made);
    release(made);
    return 0;
}
int lx_mprotect(void* p, size_t n, int prot) {
    if ((uintptr_t)p & (kPage - 1)) return ret(-EINVAL);
    const uint64_t at = (uint64_t)p, end = at + up(n);
    Change c;
    auto& m = pieces();
    for (uint64_t a = at; a < end;) {
        auto it = m.upper_bound(a);
        if (it == m.begin()) return ret(-ENOMEM);
        --it;
        const Piece q = it->second;
        const uint64_t ps = it->first, e = std::min(end, ps + q.len);
        if (ps + q.len <= a) return ret(-ENOMEM);
        const DWORD want = protection(q.sec && q.sec->file ? prot & ~PROT_EXEC : prot, q.sec && q.sec->cow);
        for (const Run& r : runs_of(a, e - a)) {
            void* s = (void*)(a + r.off);
            DWORD was;
            if (!r.prot) {
                if (want != PAGE_NOACCESS && !VirtualAlloc(s, r.len, MEM_COMMIT, want)) return ret(-ENOMEM);
            } else if (!VirtualProtect(s, r.len, want, &was)) {
                if (!q.sec || !q.sec->cow) return ret(-EACCES);
                // A private file view made read-only: nothing was written yet, so it can be made again, writable.
                const auto old = runs_of(ps, q.len);
                punch(ps, q.len);
                if (const int x = fill(ps, q, PROT_READ | PROT_WRITE)) return ret(x);
                restore(ps, 0, q.len, old);
                if (!VirtualProtect(s, r.len, want, &was)) return ret(-EACCES);
            }
        }
        a = e;
    }
    return 0;
}
int lx_madvise(void* p, size_t n, int advice) {
    if ((uintptr_t)p & (kPage - 1)) return ret(-EINVAL);
    if (advice != MADV_DONTNEED) return 0;
    const uint64_t at = (uint64_t)p, end = at + up(n);
    HoldShared h(g_mu);
    auto& m = pieces();
    for (uint64_t a = at; a < end;) {
        auto it = m.upper_bound(a);
        if (it == m.begin()) return ret(-ENOMEM);
        --it;
        const uint64_t e = std::min(end, it->first + it->second.len);
        if (e <= a) return ret(-ENOMEM);
        if (!it->second.sec)
            for (const Run& r : runs_of(a, e - a)) {
                void* s = (void*)(a + r.off);
                if (r.prot) { VirtualFree(s, r.len, MEM_DECOMMIT); VirtualAlloc(s, r.len, MEM_COMMIT, r.prot); }
            }
        a = e;
    }
    return 0;
}
int lx_msync(void* p, size_t n, int) { return FlushViewOfFile(p, n) ? 0 : ret(-ENOMEM); }
int lx_mincore(void* p, size_t n, unsigned char* vec) {
    for (uint64_t i = 0; i < up(n) / kPage; i++) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((char*)p + i * kPage, &m, sizeof m) || m.State != MEM_COMMIT) return ret(-ENOMEM);
        vec[i] = 1;
    }
    return 0;
}
int lx_mlock(const void*, size_t) { return 0; }
int lx_munlock(const void*, size_t) { return 0; }
}

namespace plat {
static void* got(int64_t r) {
    if (r < 0 && r > -4096) { errno = (int)-r; return nullptr; }
    return (void*)r;
}
void* alias_alloc(size_t len) { return got(bad(nullptr, len) ? -EINVAL : map_anon_shared(nullptr, len, PROT_READ | PROT_WRITE)); }
void* alias_view(void* src, size_t len) { return got(!src || bad(src, len) ? -EINVAL : alias(nullptr, src, len)); }
bool alias_view_at(void* dst, void* src, size_t len) {
    const uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
    const bool no = !dst || !src || bad(dst, len) || bad(src, len) || (d < s + len && s < d + len);
    return got(no ? -EINVAL : alias(dst, src, len)) != nullptr;
}
void* alias_map_file(int fd, int64_t off, size_t len, bool writable) {
    return got(bad(nullptr, len) || off < 0 || (off & 4095) ? -EINVAL : map_file(nullptr, len, PROT_READ | (writable ? PROT_WRITE : 0), true, fd, off));
}
void alias_unmap(void* p, size_t len) { if (p && len) lx_munmap(p, len); }
bool alias_discard(void* rw, size_t len) {
    if (!rw || bad(rw, len)) { errno = EINVAL; return false; }
    {
        HoldShared h(g_mu);
        auto& m = pieces();
        for (uint64_t a = (uint64_t)rw, e = a + len; a < e;) {
            auto it = m.upper_bound(a);
            if (it == m.begin() || ((--it)->first + it->second.len) <= a || !it->second.sec || it->second.sec->file) { errno = EINVAL; return false; }
            a = it->first + it->second.len;
        }
    }
    for (uint64_t a = (uint64_t)rw, e = a + len; a < e;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void*)a, &mi, sizeof mi) || !(mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) { errno = EACCES; return false; }
        a = (uint64_t)mi.BaseAddress + mi.RegionSize;
    }
    memset(rw, 0, len);
    return true;
}
const char* alias_method() { return "section"; }
}

// iOS 6 psynch (xnu-2107 syscalls 301..): the kernel half of libpthread's mutexes, condvars and
// rwlocks. The real kernel keeps sequence-number queues; here libpthread's lock words stay the
// truth and the kernel only counts handoffs (mutex grants, condvar wakeups) per (task, address).
#include <cerrno>
#include <algorithm>
#include <chrono>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>
#include <vector>

#include "kern/kernel.h"

namespace kern {
namespace {

using Clock = std::chrono::steady_clock;

// --- mutexes ---
// Libc-825 (iOS 6) mutexes are fairshare by default: a contended locker bumps L and sets E|K in
// the lock word, then sleeps in psynch_mutexwait. An unlock that sees waiters (L - U > 0) leaves
// E set, bumps U and calls psynch_mutexdrop: the kernel hands the mutex to exactly one waiter,
// which returns from mutexwait owning it (libpthread only re-asserts E|K, it never re-checks).
// So each drop is one grant: to a blocked waiter, or kept as a credit for a waiter that bumped
// L but has not entered the kernel yet. A credit is bounded by the waiters libpthread counts
// (L - U), so a stray drop never lets a later locker in while the mutex is held. pthread_cond_wait
// passes the mutex to psynch_cvwait only when its unlock needs this same grant.
// (Waking on "E clear" instead let a waiter take a held mutex after a timeout, and one drop woke
// every waiter: configd, mDNSResponder, apsd, itunesstored then failed SCNetworkReachability's
// MUTEX_ASSERT_HELD and aborted.)
bool g_mx_trace = getenv("IOSUSER_PSYNCH_TRACE") != nullptr;
struct Mtx { int waiting = 0, grants = 0, pre = 0; };
std::map<std::pair<Task*, uint32_t>, Mtx> g_mtxs;

int outstanding(uint32_t lgen, uint32_t ugen) {
    int32_t d = (int32_t)((lgen & ~0xffu) - (ugen & ~0xffu)) >> 8;
    return d < 0 || d > 4096 ? 0 : d;
}

// Ipc::mu held. mgen/ugen: the lock word after the unlock (L, U).
void mutex_grant(Kernel& k, Task& t, uint32_t addr, uint32_t mgen, uint32_t ugen) {
    Mtx& m = g_mtxs[{&t, addr}];
    if (m.waiting - m.grants > 0) { m.grants++; k.ipc.cv.notify_key(&m); return; }
    if (m.pre < outstanding(mgen, ugen)) m.pre++;
}

// psynch_mutexwait(mutex, mgen, ugen, tid_lo, tid_hi, flags). Returns the mutex granted; -1 (EINTR)
// makes libpthread call again.
Ret sys_psynch_mutexwait(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    Mtx& m = g_mtxs[{&t, a[0]}];
    if (g_mx_trace) fprintf(stderr, "[mx] wait p%d t%llu lock=%x mgen=%x ugen=%x tid=%x pre=%d\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2], a[3], m.pre);
    uint32_t updateval = a[1] | 3;
    if (m.pre > 0) { m.pre--; return Ret::ok(updateval); }
    m.waiting++;
    for (;;) {
        if (m.grants > 0) { m.grants--; m.waiting--; return Ret::ok(updateval); }
        if (t.exiting || k.thread().kicked) { m.waiting--; return Ret::fail(EINTR); }
        k.ipc.cv.wait_key_until(lk, &m, Clock::now() + std::chrono::seconds(30));
    }
}

// psynch_mutexdrop(mutex, mgen, ugen, tid_lo, tid_hi, flags)
Ret sys_psynch_mutexdrop(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    if (g_mx_trace) fprintf(stderr, "[mx] drop p%d t%llu lock=%x mgen=%x ugen=%x\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2]);
    mutex_grant(k, t, a[0], a[1], a[2]);
    return Ret::ok(0);
}

// --- condition variables ---
// libpthread counts waiters in user space (lgen up on every wait, ugen up by the updateval the
// kernel returns): a woken waiter gets 0x100 (one wait released). A timeout or interrupt returns
// -1 and libpthread adds the 0x100 itself. A signal with nobody blocked yet (the waiter bumped
// lgen but has not entered the kernel) is kept as a prepost: a credit that carries the signaller's
// L, for a wait that had begun by then. As in xnu's ksyn_queue_find_cvpreposeq, a wait takes the
// lowest credit at or above its own sequence and never one below it. (A plain count let a thread
// that signalled and then waited on the same cv take its own signal before the other thread arrived;
// both then slept forever.)
// A broadcast credits every wait begun by its L that has not returned: L - S, not L - U. libpthread
// raises U before the signal's syscall gets here, so U can count a signal still on its way, and a wait
// left out for it sleeps forever. xnu instead leaves an entry that lets any number of waits through
// until L == S. A count errs on the high side here (S rises when the woken thread is back in user space), and
// what is left over cannot wake wait after wait on a cv made again at the same address.
// Each waiter queues with its sequence (L after its own bump). A signal goes to a chosen waiter as in
// xnu-2050 psynch_cvsignal / ksyn_queue_find_signalseq: signalseq = U + 0x100 is the oldest wait not yet
// released, so the lowest waiter at or above it (and at or below the signaller's L) is woken; if only
// older waiters are queued, the signal becomes a broadcast. (Waking whichever host thread got there
// first let a signal meant for an older waiter go to a newer one, and the older one slept forever:
// Cydia's main thread hung behind a worker in pthread_cond_wait while installing WinterBoard.)
struct CvW { uint32_t seq; bool woken = false; };
struct CvPre { uint32_t upto; int n; bool all; };   // all: from a broadcast, n covers every wait still on its way
struct Cv { std::deque<CvW*> q; std::vector<CvPre> pre; uint32_t expired = 0; };   // both sorted by sequence; expired: the newest wait that timed out
std::map<std::pair<Task*, uint32_t>, Cv> g_cvs;
inline bool cv_lower(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }

void cv_wake(Kernel& k, Cv& cv, CvW* w) {
    w->woken = true;
    cv.q.erase(std::remove(cv.q.begin(), cv.q.end(), w), cv.q.end());
    k.ipc.cv.notify_key(w);
}
auto cv_pre_at(Cv& cv, uint32_t seq) {   // the first credit at or above seq
    return std::find_if(cv.pre.begin(), cv.pre.end(), [&](const CvPre& p) { return !cv_lower(p.upto, seq); });
}
void cv_credit(Cv& cv, uint32_t upto, int n, bool all) {
    // A credit whose wait timed out on its way out is never used. psynch_cvwait drops it once no earlier
    // wait is left; on a cv that is never idle it goes after a million waits, long before the sequence wraps.
    auto live = std::find_if(cv.pre.begin(), cv.pre.end(), [&](const CvPre& p) { return !cv_lower(p.upto, upto - (1u << 28)); });
    cv.pre.erase(cv.pre.begin(), live);
    auto it = cv_pre_at(cv, upto);
    if (it != cv.pre.end() && it->upto == upto) { it->n += n; it->all |= all; }
    else cv.pre.insert(it, CvPre{upto, n, all});
}
// The waits begun by `upto` that have not returned. The caller reads L before S: a newer wait that timed out in
// between is counted in S, so then every wait up to that one is counted.
int cv_unreturned(const Cv& cv, uint32_t upto, uint32_t sgen) {
    return std::max(outstanding(upto, sgen), outstanding(cv.expired, sgen));
}
bool cv_take_credit(Cv& cv, uint32_t seq, uint32_t sgen) {
    auto it = cv_pre_at(cv, seq);
    if (it == cv.pre.end()) return false;
    it->n--;
    if (it->upto != seq && !it->all) {
        // Meant for a newer wait, whose own signal may be on its way with a lower L: like xnu, make it a broadcast.
        it->n = std::max(it->n, cv_unreturned(cv, it->upto, sgen) - 1);
        it->all = true;
    }
    if (it->n <= 0) cv.pre.erase(it);
    return true;
}
// Releases every wait begun by lgen: the blocked ones now, the ones still on their way by credit.
void cv_broadcast(Kernel& k, Cv& cv, uint32_t lgen, uint32_t sgen) {
    const uint32_t upto = lgen & ~0xffu;
    int late = cv_unreturned(cv, upto, sgen);
    while (!cv.q.empty() && !cv_lower(upto, cv.q.front()->seq)) { cv_wake(k, cv, cv.q.front()); late--; }
    cv.pre.erase(cv.pre.begin(), cv_pre_at(cv, upto + 0x100));   // `late` counts their waits too
    if (late > 0) cv_credit(cv, upto, late, true);
}

// psynch_cvwait(cv, lsgen_lo, lsgen_hi, ugen, mutex, mugen_lo, mugen_hi | stack: flags, sec_lo, sec_hi, nsec)
Ret sys_psynch_cvwait(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    uint32_t sec, nsec;
    if (t.mem->is64) { sec = (uint32_t)k.cpu().xreg(6); nsec = (uint32_t)k.cpu().xreg(7); }   // A64: in registers
    else { uint32_t sp = k.cpu().reg(13); sec = t.mem->r32(sp + 32); nsec = t.mem->r32(sp + 40); }
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    Cv& cv = g_cvs[{&t, a[0]}];
    // The mutex: libpthread already did the unlock and passes it only when a waiter needs the
    // handoff (a[5], a[6] = its L and U after the unlock).
    if (a[4]) mutex_grant(k, t, a[4], a[5], a[6]);
    if (g_mx_trace) fprintf(stderr, "[cv] wait p%d t%llu cv=%x L=%x S=%x U=%x sec=%u nsec=%u pre=%zu qn=%zu\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2], a[3], sec, nsec, cv.pre.size(), cv.q.size());
    const uint32_t seq = a[1] & ~0xffu;
    const bool alone = outstanding(seq, a[2]) == 1;   // every earlier wait has returned
    if (alone) cv.pre.erase(cv.pre.begin(), cv_pre_at(cv, seq));
    if (alone && cv.q.empty()) cv.expired = seq;
    if (cv_take_credit(cv, seq, a[2])) return Ret::ok(0x100);
    bool timed = sec || nsec;
    Clock::time_point d = timed ? Clock::now() + std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec) : Clock::time_point::max();
    CvW w{seq};
    auto it = cv.q.begin();
    while (it != cv.q.end() && !cv_lower(w.seq, (*it)->seq)) ++it;
    cv.q.insert(it, &w);
    for (;;) {
        if (w.woken) return Ret::ok(0x100);
        bool intr = t.exiting || k.thread().kicked, to = timed && Clock::now() >= d;
        if (intr || to) {
            if (cv_lower(cv.expired, seq)) cv.expired = seq;
            cv.q.erase(std::remove(cv.q.begin(), cv.q.end(), &w), cv.q.end());
            return Ret::fail(intr ? EINTR : ETIMEDOUT);
        }
        k.ipc.cv.wait_key_until(lk, &w, timed ? d : Clock::now() + std::chrono::seconds(30));
    }
}

// psynch_cvsignal(cv, lsgen_lo, lsgen_hi, ugen, thread_port, mutex, ...)
Ret sys_psynch_cvsignal(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Cv& cv = g_cvs[{&t, a[0]}];
    const uint32_t upto = a[1] & ~0xffu, sigseq = (a[3] & ~0xffu) + 0x100;
    if (g_mx_trace) fprintf(stderr, "[cv] signal p%d t%llu cv=%x L=%x S=%x U=%x port=%x qn=%zu pre=%zu\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2], a[3], a[4], cv.q.size(), cv.pre.size());
    bool older = false;
    for (CvW* w : cv.q) {   // sorted by seq
        if (cv_lower(upto, w->seq)) break;
        if (!cv_lower(w->seq, sigseq) && !a[4]) { cv_wake(k, cv, w); return Ret::ok(0); }
        older = true;
    }
    // A specific thread (pthread_cond_signal_thread_np) or only older waiters: xnu broadcasts.
    if (older || a[4]) cv_broadcast(k, cv, a[1], a[2]);
    // Nobody in the kernel yet: keep a credit for a waiter that bumped L but has not arrived.
    else cv_credit(cv, upto, 1, false);
    return Ret::ok(0);
}

// psynch_cvbroad(cv, cvlsgen = L | S << 32, cvudgen = diffgen | U << 32, flags, mutex, mugen, tid).
// xnu-2050 pthread_support.c psynch_cvbroad: cugen is the HIGH word of cvudgen (a[4]); the low word
// (a[3]) is diffgen = L - U, the waiter count. S2: this used a[3] as U, so outstanding(L, diffgen)
// was 0 for a fresh cv (L 0x100, diffgen 0x100): a broadcast that beat its waiter into the kernel
// left no prepost and the waiter slept forever (Epic Citadel splash hang: game thread in an untimed
// cvwait on lgen 0x100). On small busy cvs it handed out ~U/0x100 bogus credits instead.
Ret sys_psynch_cvbroad(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Cv& cv = g_cvs[{&t, a[0]}];
    if (g_mx_trace) fprintf(stderr, "[cv] broad p%d t%llu cv=%x lgen=%x sgen=%x diff=%x ugen=%x qn=%zu pre=%zu\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2], a[3], a[4], cv.q.size(), cv.pre.size());
    cv_broadcast(k, cv, a[1], a[2]);
    return Ret::ok(0);
}

// psynch_cvclrprepost(cv, cvgen, cvugen, cvsgen, prepocnt, preposeq, flags): drops credits up to preposeq.
Ret sys_psynch_cvclrprepost(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    auto& pre = g_cvs[{&t, a[0]}].pre;
    pre.erase(std::remove_if(pre.begin(), pre.end(), [&](const CvPre& p) { return !cv_lower(a[5] & ~0xffu, p.upto); }), pre.end());
    return Ret::ok(0);
}

// --- rwlocks ---
// Libc-825 rwlock words: L (lock count: +0x100 per request, low byte = K E W Y L U M I bits),
// S (the kernel's next-to-grant sequence, plus saved bits; bit 1 = a kernel handoff is pending) and
// U (unlock count: +0x100 per unlock). Request n has sequence L'(n) & ~0xff and may own the lock
// once every request before it has unlocked (U count == seq - 0x100); a reader may also join a
// reader batch granted right before it. Fast-path requests never reach the kernel. A request enters
// the kernel (psynch_rw_rdlock/wrlock/longrdlock/yieldwrlock) when L has K/W/U set; an unlock enters
// it (psynch_rw_unlock) when libpthread sees the last granted request release (S count == U' + 0x100).
//
// The kernel half (ksyn_rw in xnu-2050 pthread_synch.c) keeps the queued requests ordered by
// sequence, and every arrival and unlock re-examines the head (so an unlock that beats its waiter
// into the kernel is not lost: the "prepost"). The head is granted once the highest U seen covers
// every earlier request (a contiguous reader run goes together), or, for a reader, when the request
// right before it was a reader this kernel granted (that batch was settled or joined the same way,
// so nothing before it can be a writer still holding). A grant returns the update word libpthread
// merges in rwlock_action_onreturn: 0x100 | MBIT | EBIT|KBIT for a writer | KBIT/WBIT/YBIT while
// requests stay queued. MBIT ("overlapping grant") makes every grantee add its own 0x100 to S
// unconditionally, so S stays libpthread's next-sequence-to-grant (the first blocker after a reset
// set it to its own sequence; every grant, user or kernel, steps it once) and the kernel needs no
// copy of S. (The step used to come from an S the waiter passed in, but that S can predate the
// returns of earlier grantees: S and the kernel's copy over-advanced, and a later reader "joined"
// while a writer held the lock -- found by a model of Libc-825's user side, ~1 in 7500 random runs.)
// No grant is ever made on a timeout: waits end only by grant or EINTR (the caller retries).
constexpr uint32_t RW_K = 1, RW_E = 2, RW_W = 4, RW_Y = 8, RW_M = 0x40;
struct RwReq { uint32_t seq; bool write; bool yield; bool granted = false; uint32_t ret = 0; };
struct Rw {
    std::deque<RwReq*> q;                           // sorted by seq
    bool ubest_valid = false; uint32_t ubest = 0;   // highest U count seen (counts only)
    bool last_valid = false; uint32_t last = 0;     // sequence of the last request granted here
    bool last_read = false;                         // ... and it was a reader
};
std::map<std::pair<Task*, uint32_t>, Rw> g_rws;
bool g_rw_trace = getenv("IOSUSER_PSYNCH_TRACE") != nullptr;

inline bool seq_lower(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }

// Ipc::mu held.
void rw_eval(Kernel& k, Rw& r) {
    while (!r.q.empty()) {
        RwReq* h = r.q.front();
        bool settled = r.ubest_valid && !seq_lower(r.ubest, h->seq - 0x100);
        bool join = !h->write && r.last_valid && r.last_read && h->seq == r.last + 0x100;
        if (!settled && !join) break;
        // a batch is contiguous: a lower sequence still in flight (L bumped, not in the kernel yet) ends it
        size_t n = 1;
        if (!h->write) while (n < r.q.size() && !r.q[n]->write && r.q[n]->seq == r.q[n - 1]->seq + 0x100) n++;
        bool more_w = false, more_y = false;
        for (size_t i = n; i < r.q.size(); i++) (r.q[i]->yield ? more_y : more_w) = true;
        uint32_t bits = 0x100 | RW_M;
        if (h->write) bits |= RW_E | RW_K;
        if (r.q.size() > n) bits |= RW_K;
        if (more_w) bits |= RW_W;
        if (more_y) bits |= RW_Y;
        for (size_t i = 0; i < n; i++) {
            RwReq* w = r.q[i];
            w->ret = bits;
            w->granted = true;
            if (g_rw_trace) fprintf(stderr, "[rw] grant seq=%x %s ret=%x%s\n", w->seq, w->write ? "W" : "R", w->ret, settled ? "" : " (join)");
            k.ipc.cv.notify_key(w);
        }
        r.last = r.q[n - 1]->seq; r.last_valid = true; r.last_read = !h->write;
        r.q.erase(r.q.begin(), r.q.begin() + n);
    }
}

void rw_note_u(Rw& r, uint32_t ugen) {
    if (!r.ubest_valid || !seq_lower(ugen & ~0xffu, r.ubest)) { r.ubest = ugen & ~0xffu; r.ubest_valid = true; }
}

// rdlock/longrdlock/wrlock/yieldwrlock(rwlock, lgen, ugen, rw_wc, flags). lgen already counts
// this request. Returns the update word; -1/EINTR makes libpthread call again.
Ret rw_wait(Kernel& k, const uint32_t* a, bool write, bool yield) {
    Task& t = k.task();
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    Rw& r = g_rws[{&t, a[0]}];
    uint32_t seq = a[1] & ~0xffu;
    // A fresh (re)initialised lock, or a new lock at a freed one's address: a live waiter's sequence
    // is always above every unlock count seen (U <= seq - 0x100; held in the rwsim model), so U >= seq
    // means stale state. (A reused address whose old U is exactly seq - 0x100 is not detectable.)
    if (r.q.empty() && (seq == 0x100 || (r.ubest_valid && !seq_lower(r.ubest, seq)))) r = Rw();
    rw_note_u(r, a[2]);
    RwReq w{seq, write, yield};
    auto it = r.q.begin();
    while (it != r.q.end() && seq_lower((*it)->seq, seq)) ++it;
    r.q.insert(it, &w);
    if (g_rw_trace) fprintf(stderr, "[rw] wait p%d t%llu lock=%x L=%x U=%x S=%x %s qn=%zu ubest=%x last=%x\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2], a[3], write ? "W" : "R", r.q.size(), r.ubest, r.last);
    rw_eval(k, r);
    for (;;) {
        if (w.granted) return Ret::ok(w.ret);
        if (t.exiting || k.thread().kicked) {
            r.q.erase(std::remove(r.q.begin(), r.q.end(), &w), r.q.end());
            return Ret::fail(EINTR);
        }
        k.ipc.cv.wait_key_until(lk, &w, Clock::now() + std::chrono::seconds(30));
    }
}

// rw_unlock / rw_unlock2(rwlock, lgen, ugen, rw_wc, flags). ugen is the unlock count after this unlock.
Ret rw_unlock(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Rw& r = g_rws[{&t, a[0]}];
    rw_note_u(r, a[2]);
    if (g_rw_trace) fprintf(stderr, "[rw] unlock p%d t%llu lock=%x L=%x U=%x S=%x qn=%zu last=%x\n", t.pid, (unsigned long long)k.thread().tid, a[0], a[1], a[2], a[3], r.q.size(), r.last);
    rw_eval(k, r);
    return Ret::ok(0);
}
Ret sys_rw_rdlock(Kernel& k, const uint32_t* a) { return rw_wait(k, a, false, false); }
Ret sys_rw_wrlock(Kernel& k, const uint32_t* a) { return rw_wait(k, a, true, false); }
// psynch_rw_downgrade / psynch_rw_upgrade: xnu-2050 compiles the real ones out (#if NOTYET) and
// returns 0 from stubs, as here.
Ret sys_rw_ok(Kernel&, const uint32_t*) { return Ret::ok(0); }
// psynch_rw_longrdlock / psynch_rw_yieldwrlock: also NOTYET in xnu-2050: the stubs return ESRCH.
Ret sys_rw_esrch(Kernel&, const uint32_t*) { return Ret::fail(ESRCH); }

}  // namespace

// exec in place: the new image must not inherit kernel lock state by address (entries a thread
// still waits on stay: their waiters hold references and leave with EINTR).
void psynch_forget_task(Kernel& k, Task& t) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    auto drop = [&](auto& m, auto idle) {
        for (auto it = m.lower_bound({&t, 0u}); it != m.end() && it->first.first == &t;)
            it = idle(it->second) ? m.erase(it) : std::next(it);
    };
    drop(g_mtxs, [](const Mtx& m) { return m.waiting == 0; });
    drop(g_cvs, [](const Cv& c) { return c.q.empty(); });
    drop(g_rws, [](const Rw& r) { return r.q.empty(); });
}

void register_bsd_psynch(SyscallTable& t) {
    t.bsd[301] = sys_psynch_mutexwait;
    t.bsd[302] = sys_psynch_mutexdrop;
    t.bsd[303] = sys_psynch_cvbroad;
    t.bsd[304] = sys_psynch_cvsignal;
    t.bsd[305] = sys_psynch_cvwait;
    t.bsd[312] = sys_psynch_cvclrprepost;
    t.bsd_names[303] = "psynch_cvbroad"; t.bsd_names[304] = "psynch_cvsignal";
    t.bsd_names[305] = "psynch_cvwait"; t.bsd_names[312] = "psynch_cvclrprepost";
    t.bsd[297] = sys_rw_esrch; t.bsd[298] = sys_rw_esrch; t.bsd[306] = sys_rw_rdlock; t.bsd[307] = sys_rw_wrlock;
    t.bsd[308] = rw_unlock; t.bsd[309] = rw_unlock; t.bsd[299] = sys_rw_ok; t.bsd[300] = sys_rw_ok;
    t.bsd_names[297] = "psynch_rw_longrdlock"; t.bsd_names[298] = "psynch_rw_yieldwrlock";
    t.bsd_names[299] = "psynch_rw_downgrade"; t.bsd_names[300] = "psynch_rw_upgrade";
    t.bsd_names[306] = "psynch_rw_rdlock"; t.bsd_names[307] = "psynch_rw_wrlock";
    t.bsd_names[308] = "psynch_rw_unlock"; t.bsd_names[309] = "psynch_rw_unlock2";
    t.bsd_names[301] = "psynch_mutexwait";
    t.bsd_names[302] = "psynch_mutexdrop";
}

}  // namespace kern

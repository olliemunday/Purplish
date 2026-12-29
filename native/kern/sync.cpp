#include "plat/clock.h"
#include "kern/sync.h"

#include "kern/host_time.h"
#include <sys/time.h>

#include <cerrno>
#include <chrono>
#include <cstdio>

#include "kern/ipc/mig.h"
#include "kern/kernel.h"
#include "kern/timerq.h"

#ifdef __linux__
#include <sys/prctl.h>
#endif

namespace kern {

using namespace ipc;
using Clock = std::chrono::steady_clock;

void Semaphore::handle(Kernel& k, Task&, std::unique_ptr<Message> msg) {
    fprintf(stderr, "[sem] message id %d to a semaphore port -> MIG_BAD_ID\n", msg->id);
    if (msg->reply) k.ipc.deliver(Reply::error(*msg, MIG_BAD_ID));
    k.ipc.destroy_message(std::move(msg));
}

// mach_voucher.defs (subsystem 5400): extract_attr_content / extract_attr_recipe / extract_all_attr_recipes /
// attr_command reply {NDR, RetCode, count, data[]}: success with nothing. debug_info: KERN_NOT_SUPPORTED.
void Voucher::handle(Kernel& k, Task&, std::unique_ptr<Message> msg) {
    if (msg->reply) {
        if (msg->id >= 5400 && msg->id <= 5403) {
            Reply r(*msg); r.ndr(); r.u32(0); r.u32(0);
            k.ipc.deliver(r.build());
        } else {
            k.ipc.deliver(Reply::error(*msg, msg->id == 5404 ? 46 /*KERN_NOT_SUPPORTED*/ : MIG_BAD_ID));
        }
    }
    k.ipc.destroy_message(std::move(msg));
}

PortRef new_voucher(Kernel& k) { return k.ipc.new_port("voucher", std::make_shared<Voucher>()); }

PortRef new_semaphore(Kernel& k, int value) {
    auto s = std::make_shared<Semaphore>();
    s->count = value;
    return k.ipc.new_port("semaphore", s);
}

static Semaphore* sem_of(Task& t, uint32_t name) {
    Entry* e = t.space.find(name);
    if (!e || !e->port || !(e->type & TYPE_SEND)) return nullptr;
    auto* sm = dynamic_cast<Semaphore*>(e->port->kobj.get());
    return sm && !sm->terminated ? sm : nullptr;
}

static void sem_signal(Kernel& k, Semaphore* s, bool all) {
    if (all) { if (s->waiters > 0) s->count += s->waiters; }
    else s->count++;
    k.ipc.cv.notify_key(s);   // only this semaphore's waiters (exit and kick still broadcast)
}

// Returns KERN_SUCCESS, KERN_OPERATION_TIMED_OUT or KERN_ABORTED.
// Linux lets a thread's timers run 50 us late, to wake the CPU less often; a device's end on time. A thread that
// naps for a few milliseconds at a time (a game waiting for its next frame) gets them on time, from its first such
// nap on; all others keep the allowance.
static inline void exact_naps(Clock::duration left) {
#ifdef __linux__
    static thread_local bool set = false;
    if (set || left > std::chrono::milliseconds(4)) return;
    set = true;
    prctl(PR_SET_TIMERSLACK, 1000ul, 0, 0, 0);
#else
    (void)left;
#endif
}

static int32_t sem_wait(Kernel& k, Task& t, Semaphore* s, std::unique_lock<std::mutex>& lk, bool timed, Clock::time_point deadline) {
    if (timed && s->count <= 0) {
        const auto left = deadline - Clock::now();
        if (left <= Clock::duration::zero()) return KERN_OPERATION_TIMED_OUT;
        exact_naps(left);
    }
#ifdef IOS_USER_COOPERATIVE
    // A parked waiter stays counted (semaphore_signal_all adds it); a restart does not count it
    // again; the thread dying or leaving for another call undoes it (RestartState).
    Thread& th = k.thread();
    if (!th.restart.has(sched::RestartState::kCounted)) { s->waiters++; th.restart.count([](void* o) { ((Semaphore*)o)->waiters--; }, s); }
#else
    s->waiters++;
#endif
    int32_t kr = KERN_SUCCESS;
    while (s->count <= 0) {
        if (s->terminated) { kr = 54; break; }   // KERN_TERMINATED
        if (t.exiting) { kr = KERN_ABORTED; break; }
        if (timed) {
            if (k.ipc.cv.wait_key_until(lk, s, deadline, ipc::WaitPoint::MachSemaphore) == std::cv_status::timeout && s->count <= 0) { kr = KERN_OPERATION_TIMED_OUT; break; }
        } else {
            k.ipc.cv.wait_key(lk, s, ipc::WaitPoint::MachSemaphore);
        }
        if (k.ipc.cv.parked()) return KERN_ABORTED;   // cooperative: restart (value unused), still counted
    }
#ifdef IOS_USER_COOPERATIVE
    th.restart.undo = nullptr;   // uncounted here, not again by finish()
#endif
    s->waiters--;
    if (kr == KERN_SUCCESS) s->count--;
    return kr;
}

int32_t sem_trap(Kernel& k, int num, std::unique_lock<std::mutex>& lk) {
    cpu::Cpu& c = k.cpu();
    Task& t = k.task();
    uint32_t r0 = c.reg(0), r1 = c.reg(1);
    switch (num) {
    case -33:    // semaphore_signal_trap(sem)
    case -34:    // semaphore_signal_all_trap(sem)
    case -35: {  // semaphore_signal_thread_trap(sem, thread)
        Semaphore* s = sem_of(t, r0);
        if (!s) return KERN_INVALID_ARGUMENT;
        sem_signal(k, s, num == -34);
        return KERN_SUCCESS;
    }
    case -36: {  // semaphore_wait_trap(sem)
        Semaphore* s = sem_of(t, r0);
        if (!s) return KERN_INVALID_ARGUMENT;
        return sem_wait(k, t, s, lk, false, {});
    }
    case -37: {  // semaphore_wait_signal_trap(wait, signal)
        Semaphore *w = sem_of(t, r0), *s = sem_of(t, r1);
        if (!w || (r1 && !s)) return KERN_INVALID_ARGUMENT;
#ifdef IOS_USER_COOPERATIVE
        if (s && !coop::first(k.thread(), sched::RestartState::kPreDone)) s = nullptr;
#endif
        if (s) sem_signal(k, s, false);
        return sem_wait(k, t, w, lk, false, {});
    }
    case -38: {  // semaphore_timedwait_trap(sem, sec, nsec)
        Semaphore* s = sem_of(t, r0);
        if (!s) return KERN_INVALID_ARGUMENT;
        auto d = Clock::now() + std::chrono::seconds(r1) + std::chrono::nanoseconds(c.reg(2));
#ifdef IOS_USER_COOPERATIVE
        d = coop::deadline_once(k.thread(), d);
#endif
        return sem_wait(k, t, s, lk, true, d);
    }
    case -39: {  // semaphore_timedwait_signal_trap(wait, signal, sec, nsec)
        Semaphore *w = sem_of(t, r0), *s = sem_of(t, r1);
        if (!w || (r1 && !s)) return KERN_INVALID_ARGUMENT;
#ifdef IOS_USER_COOPERATIVE
        if (s && !coop::first(k.thread(), sched::RestartState::kPreDone)) s = nullptr;
#endif
        if (s) sem_signal(k, s, false);
        auto d = Clock::now() + std::chrono::seconds(c.reg(2)) + std::chrono::nanoseconds(c.reg(3));
#ifdef IOS_USER_COOPERATIVE
        d = coop::deadline_once(k.thread(), d);
#endif
        return sem_wait(k, t, w, lk, true, d);
    }
    }
    return KERN_FAILURE;
}

// misd (Internet sharing) starts at boot with sleep(5) when no request is queued yet, to stay out
// of the way of a slow boot. SpringBoard then asks it a question before the lock screen and waits for the answer. A
// device gets there after the 5 seconds; here SpringBoard is ready after 3 and stood still for the rest. misd
// skips the sleep itself when a request is already queued, so ending it at once is a path it has.
static bool is_boot_delay(const Task& t, int64_t sec, int32_t nsec) {
    return sec == 5 && nsec == 0 && t.exe == "/usr/libexec/misd";
}

int semwait_signal(Kernel& k, uint32_t cond, uint32_t mutex, bool timeout, bool relative, int64_t sec, int32_t nsec) {
    ipc::BriefLock lk(k.ipc.mu);
    Task& t = k.task();
    Semaphore* cs = cond ? sem_of(t, cond) : nullptr;
    Semaphore* ms = mutex ? sem_of(t, mutex) : nullptr;
    if ((cond && !cs) || (mutex && !ms)) return EINVAL;
#ifdef IOS_USER_COOPERATIVE
    if (ms && !coop::first(k.thread(), sched::RestartState::kPreDone)) ms = nullptr;
#endif
    if (ms) sem_signal(k, ms, false);
    Clock::time_point d{};
    if (timeout) {
        if (relative) {
            if (is_boot_delay(t, sec, nsec)) return ETIMEDOUT;
            d = Clock::now() + std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec);
        } else {
            struct timeval tv;
            gettimeofday(&tv, nullptr);
            int64_t now_ns = (int64_t)tv.tv_sec * 1000000000 + tv.tv_usec * 1000;
            int64_t ns = sec * 1000000000 + nsec - now_ns;
            d = Clock::now() + std::chrono::nanoseconds(ns > 0 ? ns : 0);
        }
    }
#ifdef IOS_USER_COOPERATIVE
    if (timeout) d = coop::deadline_once(k.thread(), d);
#endif
    if (cs) {
        int32_t kr = sem_wait(k, t, cs, lk, timeout, d);
        if (kr == KERN_OPERATION_TIMED_OUT) return ETIMEDOUT;
        if (kr == KERN_ABORTED) return EINTR;
        return 0;
    }
    if (!timeout) return 0;
    // Plain sleep: keyed on the thread so only exit/kick broadcasts cut it short.
    while (!t.exiting && Clock::now() < d) {
        k.ipc.cv.wait_key_until(lk, &k.thread(), d, ipc::WaitPoint::SemwaitSignal);
        if (k.ipc.cv.parked()) return EINTR;   // cooperative: restart (value unused)
    }
    return t.exiting ? EINTR : ETIMEDOUT;
}

// --- mk_timer ---

#ifdef IOS_USER_COOPERATIVE
TimerService::TimerService(Kernel& k) : k_(k) {}   // S9: arm() queues a timer per deadline
#else
TimerService::TimerService(Kernel& k) : k_(k) { th_ = timerq::service("mk_timer", [this] { loop(); }); }
#endif

TimerService::~TimerService() {
    {
        ipc::BriefLock g(k_.ipc.mu);
        quit_ = true;
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
}

static uint64_t ticks_to_ns(uint64_t t) {
    static kern::HostTimebase tb = [] { kern::HostTimebase x; mach_timebase_info(&x); return x; }();
    return (uint64_t)((__uint128_t)t * tb.numer / tb.denom);
}

void TimerService::loop() {
    ipc::BriefLock lk(k_.ipc.mu);
    while (!quit_) {
        uint64_t now = plat::ticks();
        uint64_t next = UINT64_MAX;
        if (deliver_due(now, next)) continue;
        if (next == UINT64_MAX) cv_.wait(lk);
        else cv_.wait_for(lk, std::chrono::nanoseconds(ticks_to_ns(next - now)));
    }
}

bool TimerService::deliver_due(uint64_t now, uint64_t& next) {
    {
        std::vector<Port*> due;
        for (auto& [p, tm] : timers_) {
            if (!tm.armed) continue;
            if (tm.deadline <= now) due.push_back(p);
            else next = std::min(next, tm.deadline);
        }
        for (Port* p : due) {
            Timer& tm = timers_[p];
            tm.armed = false;
            PortRef ref = tm.ref.lock();
            if (!ref || ref->dead) continue;
            auto m = std::make_unique<Message>();
            ref->srights++;
            m->dest = Right{ref, PORT_SEND};
            m->id = 0;
            m->data.assign(48, 0);  // mk_timer_expire_msg_t: header + uint64_t unused[3]
            k_.ipc.deliver(std::move(m));
        }
        return !due.empty();
    }
}

uint32_t TimerService::create(Task& t) {
    uint32_t name = 0;
    k_.ipc.allocate(t, RIGHT_RECEIVE, name);
    Port* p = t.space.find(name)->port.get();
    p->label = "mk_timer";
    Timer tm;
    tm.port = p;
    tm.ref = t.space.find(name)->port;
    timers_[p] = tm;
    p->on_destroy = [this, p] { timers_.erase(p); };
    return name;
}

int32_t TimerService::arm(Task& t, uint32_t name, uint64_t deadline) {
    Entry* e = t.space.find(name);
    if (!e || !(e->type & TYPE_RECEIVE)) return KERN_INVALID_ARGUMENT;
    auto it = timers_.find(e->port.get());
    if (it == timers_.end()) return KERN_INVALID_ARGUMENT;
    it->second.deadline = deadline;
    it->second.armed = true;
    cv_.notify_all();
#ifdef IOS_USER_COOPERATIVE
    // S9: one scheduler timer per arm (mach ticks = steady ns on web). A stale one finds nothing due.
    timerq::run_at(deadline, plat::ticks, [this](uint64_t) -> uint64_t {
        ipc::BriefLock g(k_.ipc.mu);
        uint64_t next = UINT64_MAX;
        deliver_due(plat::ticks(), next);
        return 0;
    });
#endif
    return KERN_SUCCESS;
}

std::string TimerService::describe(const ipc::Port* p) const {
    auto it = timers_.find(const_cast<ipc::Port*>(p));
    if (it == timers_.end()) return "";
    if (!it->second.armed) return " idle";
    const uint64_t now = plat::ticks(), d = it->second.deadline;
    char b[48];
    snprintf(b, sizeof b, " armed %s%.1fms", d >= now ? "+" : "-", (double)ticks_to_ns(d >= now ? d - now : now - d) / 1e6);
    return b;
}

int32_t TimerService::cancel(Task& t, uint32_t name, uint32_t result_addr) {
    Entry* e = t.space.find(name);
    if (!e || !(e->type & TYPE_RECEIVE)) return KERN_INVALID_ARGUMENT;
    auto it = timers_.find(e->port.get());
    if (it == timers_.end()) return KERN_INVALID_ARGUMENT;
    uint64_t was = it->second.armed ? it->second.deadline : 0;
    it->second.armed = false;
    if (result_addr) t.mem->write(result_addr, &was, 8);
    return KERN_SUCCESS;
}

}  // namespace kern

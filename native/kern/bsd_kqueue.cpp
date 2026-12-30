// kqueue / kevent. A guest kqueue is a host kqueue (fd filters, signals, timers pass through,
// with 32-bit <-> 64-bit struct kevent translation) plus a list of EVFILT_MACHPORT knotes that
// are checked against the IPC state. A host EVFILT_USER event wakes a blocked kevent() whenever
// a message is queued anywhere (Ipc::on_enqueue) or the task exits. Host events are fetched no
// more than the guest's list can take (see sys_kevent): a fetched-and-dropped EV_DISPATCH or
// EV_CLEAR event is lost for good.
#include "profile/profile.h"
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <vector>

#include "kern/abi64.h"
#include "kern/guest_abi.h"
#include "kern/kernel.h"
#include "kern/hostio.h"
#include "kern/timerq.h"
#include "plat/clock.h"
#include "plat/errno_map.h"

namespace kern {
namespace {

constexpr uintptr_t kWakeIdent = 0x10c0de;
constexpr int16_t kFiltMachPort = gabi::EVFILT_MACHPORT_;
// Guest changes go to the host kqueue as they are, so <sys/event.h> (plat's off Apple) must have the guest's values.
static_assert(EVFILT_READ == gabi::EVFILT_READ_ && EVFILT_WRITE == gabi::EVFILT_WRITE_ && EVFILT_VNODE == gabi::EVFILT_VNODE_);
static_assert(EVFILT_TIMER == gabi::EVFILT_TIMER_ && EVFILT_USER == gabi::EVFILT_USER_ && NOTE_TRIGGER == gabi::NOTE_TRIGGER_);
static_assert(EV_ADD == gabi::EV_ADD_ && EV_DELETE == gabi::EV_DELETE_ && EV_RECEIPT == gabi::EV_RECEIPT_ && EV_ERROR == gabi::EV_ERROR_);

#pragma pack(push, 4)
struct GKevent32 {  // armv7 struct kevent
    uint32_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int32_t data;
    uint32_t udata;
};
#pragma pack(pop)
static_assert(sizeof(GKevent32) == 20);
// One guest event, either layout. ext0/ext1 are kevent64_s ext[2] (0 for 32-bit kevent).
// ident/data/udata are 64-bit so kevent64 keeps them whole; the 32-bit kevent layout narrows on copy.
struct GKevent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext0 = 0, ext1 = 0;
};

// MACH_RCV_MSG in a kevent64 EVFILT_MACHPORT knote's fflags (iOS 6 libdispatch): like xnu-2050
// filt_machport, the kernel receives the message itself into ext[0] (buffer) / ext[1] (size) and
// returns the mach_msg result in fflags. 32-bit kevent never carries it.
constexpr uint32_t kMachRcvMsg = 0x2, kMachRcvLarge = 0x4, kMachRcvTimeout = 0x100;
constexpr uint32_t kMachRcvOptMask = kMachRcvMsg | kMachRcvLarge | 0xff000000u;   // + trailer type/elements

struct MachKnote { uint32_t name; uint16_t flags; uint32_t fflags; uint64_t udata; bool enabled = true; uint64_t ext0 = 0, ext1 = 0; bool direct = false; const void* obj = nullptr; bool uspec = false; bool deferdel = false; };   // obj: the port / port set the name denoted when first seen
// EVFILT_SIGNAL / EVFILT_PROC: guest signals and pids are not host ones, so these are kept here
// and fired by the kernel's signal and exit paths. EVFILT_VM (libdispatch DISPATCH_SOURCE_TYPE_VM, UIKit's
// memory warning) too: guest memory pressure is the host app's, fired by kq_post_vm_pressure.
constexpr int16_t kEVFILT_VM = gabi::EVFILT_VM_;
constexpr uint32_t kNOTE_VM_PRESSURE = 0x80000000u;
struct SoftKnote {
    int16_t filter; uint64_t ident; uint16_t flags; uint32_t fflags; uint64_t udata; bool enabled = true;
    uint32_t pend_fflags = 0; int64_t data = 0; bool pending = false;
    bool uspec = false;   // EV_UDATA_SPECIFIC: one knote per (ident, filter, udata)
    bool deferdel = false;   // KN_DEFERDELETE (see kDispatch2)
};
// xnu-3248 kevent_register: an EV_UDATA_SPECIFIC change names the knote with the same ident, filter and
// udata (libdispatch sources: launchd keeps two EVFILT_PROC sources on one pid, its job's and xpcproxy's
// exec watch; matching on ident alone let the second replace the first, so the job never saw NOTE_EXIT).
constexpr uint16_t kEV_UDATA_SPECIFIC = 0x0100;
// EV_DISPATCH2 deferred delete (kevent_register / knote_process; xnu-3248 = iOS 9 on). An EV_DELETE without EV_ENABLE on a
// DISPATCH2 knote that is disabled (its event was handed out and not re-armed) does not drop it: the change fails
// with EINPROGRESS and the knote is marked deferred-delete; a later EV_ENABLE makes it deliver one last fake event
// (EV_DELETE|EV_DISPATCH2|EV_ONESHOT, same udata), and then it is dropped. A delivered DISPATCH2 EV_ONESHOT event
// enters the same state instead of dropping the knote. libdispatch 703 frees a source's dispatch_kevent_t as soon
// as its delete returns 0, so an immediate drop while another thread still held the event let that thread walk
// the freed dk_sources list (_dispatch_kevent_merge: random libdispatch crashes in daemons).
// The error/receipt event of a change is the change itself with EV_ERROR added (xnu-3789 kevent_internal
// kev.flags |= EV_ERROR; xnu-2050 replaced the flags): libdispatch 703 _dispatch_kevent_error only takes an
// EINPROGRESS as a deferred delete when the event still has EV_DELETE|EV_UDATA_SPECIFIC.
constexpr uint16_t kDispatch2 = gabi::EV_DISPATCH_ | kEV_UDATA_SPECIFIC;
constexpr uint16_t kDelFake = gabi::EV_DELETE_ | kDispatch2 | gabi::EV_ONESHOT_;
inline bool xnu3789() { return profile::ios10plus(); }
// Deferred delete is older than xnu-3789: xnu-3248 has it too. Without it iOS 9's libdispatch freed a source whose event
// another thread still held (launchd / notifyd segfaults, launchd's stopping iOS). Its change-error receipt differs
// (flags replaced by EV_ERROR, as before xnu-3789).
inline bool xnu_deferdel() { return profile::ios9plus(); }
// A guest kqueue is two host kqueues: G (the guest-visible fd: guest fd filters, timers, plus a
// "ready" EVFILT_USER fired only when a Mach or soft knote has an event, so select()/poll() on
// the kqueue fd reports readable exactly when kevent() would return something) and W, private,
// on which a blocked kevent() waits: G readable or a wakeup (exit, signal kick).
// Host fd knotes (EVFILT_READ/WRITE/VNODE) are keyed by host fd, but XNU keys them by the guest fd
// and drops them when that fd is closed in the owning process. FdReg records which guest fd each
// host knote was registered through: it is the ident returned to the guest (a dup of the same host
// file must not answer for it), and closing that guest fd deletes the host knote (kq_fd_closed).
// Without this a pipe read end that a forked child still held kept firing EV_EOF into launchd with
// the udata of a job it had already freed (use after free: "pointer being freed/reallocated was
// not allocated" aborts in launchd).
// It also keeps the knote's last registration (flags, fflags, data, udata, enabled), so the knote can be
// put back when the host file under hfd is swapped (kq_host_fd_replaced).
struct FdReg {
    int gfd; int16_t filter; int hfd;
    uint16_t flags = 0; uint32_t fflags = 0; int64_t data = 0; uint64_t udata = 0; bool enabled = true;
};
// Filters whose ident is a file descriptor (translated guest <-> host). EVFILT_SOCK (-13): socket state
// (connected, reset, closed...); iOS 7+ CFNetwork arms it on every TCP socket and drops the connection if it fails.
inline bool fd_filter(int16_t f) { return f == EVFILT_READ || f == EVFILT_WRITE || f == EVFILT_VNODE || (f == -13 && profile::ios7plus()); }
struct Kq {
    Task* owner = nullptr; FdTable* fdt = nullptr; int w = -1;
    std::vector<MachKnote> mach; std::vector<SoftKnote> soft; std::vector<FdReg> regs;
    int poke = 0;   // pending workq_poke wakeups (kevent workqueue threads)
};
constexpr uintptr_t kReadyIdent = 0x10c0df;

std::mutex g_mu;
std::map<int, Kq> g_kqs;  // host kqueue fd -> state

void trigger(int fd, uintptr_t ident) {
    struct kevent ev;
    EV_SET(&ev, ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr);
}
void wake_one(int fd) { trigger(fd, kReadyIdent); }   // soft knote fired: G becomes readable
// Untrigger G's ready event (delete + re-add drops a pending activation; g_mu held). kevent() calls
// it before re-checking what is left when it filled the guest list from Mach or soft knotes and
// never fetched from G, or the trigger would outlive the event: select() would then report
// the kqueue readable with nothing to return (fairplayd blocked in kevent() forever on a NOTE_EXIT
// it had already taken, which hung checkpointd and, behind it, Settings > Wallpaper).
void reset_ready(int fd) {
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_DELETE, 0, 0, nullptr);
    EV_SET(&ev[1], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 2, nullptr, 0, nullptr);
}

// Is any enabled Mach knote of this kq ready? (Ipc::mu and g_mu held)
bool mach_any(Kq& kq) {
    if (!kq.owner || kq.owner->zombie) return false;
    for (auto& kn : kq.mach) {
        if (!kn.enabled) continue;
        if (kn.deferdel) return true;   // its fake EV_DELETE is due
        ipc::Entry* e = kq.owner->space.find(kn.name);
        if (!e) continue;
        if ((e->type & ipc::TYPE_RECEIVE) && e->port && !e->port->queue.empty()) return true;
        if (e->type & ipc::TYPE_PORT_SET)
            for (ipc::Port* p : e->pset->members)
                if (!p->queue.empty()) return true;
    }
    return false;
}

// Ipc::on_enqueue (Ipc::mu held): a message was queued somewhere, or a task is exiting.
// A direct receive in mach_ready runs with g_mu held and can queue notifications (copyout
// releases rights): then the scan is deferred until mach_ready returns (t_defer).
// With a port: a Mach knote names a right in its kqueue owner's space, and a port (or a set holding it) can
// only be watched from the space with its receive right, so only the receiver's kqueues can have become
// ready (xnu keeps the knotes on the port's klist for the same reason). Others are not scanned.
thread_local bool t_in_ready = false, t_deferred = false;
Kernel* g_kern = nullptr;   // the Kernel whose Ipc::on_enqueue is armed
void on_enqueue_locked(ipc::Port* port = nullptr) {
    static const bool all = getenv("IOSUSER_KQ_SCAN_ALL") != nullptr;   // debug: the old scan of every kqueue
    Task* only = port && !all ? port->receiver : nullptr;
    if (port && !all && !only) return;   // in transit or a kernel object: in no space, no knote can see it
    for (auto& [fd, kq] : g_kqs) {
        if (only && kq.owner != only) continue;
        if (mach_any(kq)) trigger(fd, kReadyIdent);
        if (mach_any(kq) && g_kern && kq.owner) {
            const int which = kq.owner->wq_kq.fd[0] == fd ? 0 : kq.owner->wq_kq.fd[1] == fd ? 1 : -1;
            if (which >= 0) workq_kev_wakeup(*g_kern, *kq.owner, which);
        }
        if (kq.owner && kq.owner->exiting) trigger(kq.w, kWakeIdent);
    }
}
void on_enqueue(ipc::Port* port) {
    if (t_in_ready) { t_deferred = true; return; }   // the deferred pass scans every kqueue
    std::lock_guard<std::mutex> g(g_mu);
    on_enqueue_locked(port);
}

void wake_all() {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) trigger(kq.w, kWakeIdent);
}

// A host kqueue pair (G, W) registered in g_kqs for `t`; the host fd of G, or -1.
int make_kq(Kernel& k, Task& t) {
    int fd = hostio::kqueue();
    if (fd < 0) return -1;
    int w = hostio::kqueue();
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 1, nullptr, 0, nullptr);
    EV_SET(&ev[0], (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    EV_SET(&ev[1], kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(w, ev, 2, nullptr, 0, nullptr);
    {
        std::lock_guard<std::mutex> g(g_mu);
        Kq q;
        q.owner = &t;
        q.fdt = &t.fds;
        q.w = w;
        g_kqs[fd] = q;
    }
    // Once per Kernel (the host app runs a new one when it switches devices).
    static std::atomic<void*> armed{nullptr};
    if (armed.load() != &k.ipc) {
        std::lock_guard<std::mutex> g(g_mu);
        if (armed.load() != &k.ipc) { k.ipc.on_enqueue = on_enqueue; g_kern = &k; armed = &k.ipc; }
    }
    return fd;
}

Ret sys_kqueue(Kernel& k, const uint32_t*) {
    int fd = make_kq(k, k.task());
    if (fd < 0) return Ret::fail(errno);
    return Ret::ok(k.new_fd(fd, false, true));
}

// Pending soft events (g_mu held).
void soft_ready(Kq& kq, std::vector<GKevent>& out, size_t max) {
    for (auto& kn : kq.soft) {
        if (kn.deferdel) {   // deferred delete: one fake EV_DELETE once re-enabled, then dropped
            if (kn.enabled && out.size() < max) { out.push_back(GKevent{kn.ident, kn.filter, kDelFake, 0, 0, kn.udata}); kn.enabled = false; kn.flags = EV_ONESHOT; kn.deferdel = false; kn.pending = false; }
            continue;
        }
        if (!kn.enabled || !kn.pending || out.size() >= max) continue;
        uint16_t fl = kn.flags;
        if (kn.filter == gabi::EVFILT_PROC_ && (kn.pend_fflags & gabi::NOTE_EXIT_)) fl |= gabi::EV_EOF_;
        out.push_back(GKevent{kn.ident, kn.filter, fl, kn.pend_fflags, kn.data, kn.udata});
        if (kn.filter == kEVFILT_VM && kq.owner)   // rare: one per memory warning a task takes
            fprintf(stderr, "[vm] pid %d (%s) took the memory pressure note\n", kq.owner->pid, kq.owner->exe.c_str());
        kn.pending = false;
        kn.pend_fflags = 0;
        kn.data = 0;
        if (kn.flags & (gabi::EV_ONESHOT_ | gabi::EV_DISPATCH_)) kn.enabled = false;
        if ((kn.flags & gabi::EV_ONESHOT_) && (kn.flags & kDispatch2) == kDispatch2 && xnu_deferdel()) kn.deferdel = true;   // knote_process: defer the drop
    }
    kq.soft.erase(std::remove_if(kq.soft.begin(), kq.soft.end(), [](const SoftKnote& n) { return (n.flags & gabi::EV_ONESHOT_) && !n.enabled && !n.deferdel; }), kq.soft.end());
}

// The data area of a kevent_qos call (a[5] data_out, a[6] data_available), where iOS 10's direct Mach receives land when
// the knote gives no buffer (xnu-3789 kevent_qos: process_data fp_data_out / fp_data_resid).
thread_local uint32_t t_data_out = 0, t_data_avail = 0;
// kq_workq_wait's timeout for the kevent_qos wait it makes (kevent_qos itself has none): -1 = forever.
thread_local int64_t t_wq_timeout_ns = -1;

// Pending EVFILT_MACHPORT events (Ipc::mu held, via lk).
void mach_ready(Kernel& k, Kq& kq, std::vector<GKevent>& out, size_t max, std::unique_lock<std::mutex>& lk) {
    Task& t = *kq.owner;
    for (size_t ki = 0; ki < kq.mach.size(); ki++) {
        MachKnote& kn = kq.mach[ki];
        if (kn.deferdel) {   // deferred delete: one fake EV_DELETE once re-enabled (no receive), then dropped
            if (kn.enabled && out.size() < max) {
                out.push_back(GKevent{kn.name, kFiltMachPort, kDelFake, 0, 0, kn.udata});
                kq.mach.erase(kq.mach.begin() + ki); ki--;
            }
            continue;
        }
        ipc::Entry* e = t.space.find(kn.name);
        // xnu hangs a machport knote on the port object, so it dies with the port. Here knotes go by name: one whose name now
        // denotes another port (or none) is dropped, or its freed libdispatch udata would be delivered for the new port.
        const void* cur = !e ? nullptr : (e->type & ipc::TYPE_PORT_SET) ? (const void*)e->pset.get() : (e->type & ipc::TYPE_RECEIVE) ? (const void*)e->port.get() : nullptr;
        if (kn.obj && cur != kn.obj) {
            if (k.trace) fprintf(stderr, "[kq] stale machport knote name 0x%x udata 0x%llx dropped\n", kn.name, (unsigned long long)kn.udata);
            kq.mach.erase(kq.mach.begin() + ki); ki--; continue;
        }
        if (cur && !kn.obj) kn.obj = cur;
        if (!kn.enabled || out.size() >= max) continue;
        if (!e) continue;
        ipc::Port* ready = nullptr;
        if (e->type & ipc::TYPE_RECEIVE) { if (!e->port->queue.empty()) ready = e->port.get(); }
        else if (e->type & ipc::TYPE_PORT_SET)
            for (ipc::Port* p : e->pset->members)
                if (!p->queue.empty()) { ready = p; break; }
        if (!ready) continue;
        // Like xnu-1504 filt_machport: data = the name of the port holding the message (a member
        // for a port set). libdispatch looks its source up by this name; with anything else it
        // never disables the knote and its manager thread spins on the same event.
        auto rn = t.space.rev.find(ready);
        uint32_t rname = rn != t.space.rev.end() ? rn->second : kn.name;
        GKevent ev{kn.name, kFiltMachPort, kn.flags, kn.fflags, (int64_t)(uint32_t)rname, kn.udata, kn.ext0, kn.ext1};
        if (kn.direct && &t == &k.task()) {
            // Direct receive (xnu-2050 filt_machport). Never waits; on MACH_RCV_TOO_LARGE with
            // MACH_RCV_LARGE the message stays queued and data/ext[1] give its port and size.
            uint32_t opt = (kn.fflags & kMachRcvOptMask) | kMachRcvTimeout;
            // No buffer in the knote: the call's data area, handed out in turn (kevent_qos, iOS 10).
            const bool kbuf = !kn.ext0 && t_data_out;
            const uint32_t buf = kbuf ? t_data_out : (uint32_t)kn.ext0;
            const uint32_t bsz = kbuf ? t_data_avail : (uint32_t)kn.ext1;
            if (kbuf && bsz < 64) continue;   // no room left for a message: it stays queued for the next call
            int32_t kr = k.ipc.receive(t, buf, opt, bsz, rname, 0, lk);
            if (kr == ipc::RCV_TIMED_OUT) continue;
            ev.fflags = (uint32_t)kr;
            ev.data = 0;
            if (kbuf) ev.ext0 = abi64::out(*t.mem, buf);   // a 64-bit task gets the full address
            // xnu-3789 thread->ith_msize = msgh_size + the requested trailer: libdispatch 703 copies ext[1] bytes and then
            // reads the context from the trailer of the copy (libxpc: a short copy gave it heap garbage as the connection).
            static const uint32_t kTrailer[16] = {8, 12, 20, 52, 60, 64, 64, 64, 68, 68, 68, 68, 68, 68, 68, 68};
            const uint32_t tsz = profile::ios10plus() ? kTrailer[(kn.fflags >> 24) & 0xf] : 0;
            if (kr == ipc::KERN_SUCCESS) {
                ev.ext1 = t.mem->r32(buf + 4) + tsz;
                if (kbuf) { uint32_t used = (uint32_t)((ev.ext1 + 7) & ~7u); t_data_out += used; t_data_avail -= std::min(used, t_data_avail); }
            } else if (kr == ipc::RCV_TOO_LARGE && (kn.fflags & kMachRcvLarge)) { ev.data = (int64_t)(uint32_t)rname; ev.ext1 = t.mem->r32(buf + 4) + tsz; }
            if (k.trace) {
                uint32_t h[6] = {}, b = buf;
                t.mem->read(b, h, 24);
                uint32_t tb = b + ((h[1] + 3) & ~3u), tr[15] = {};
                if (kr == ipc::KERN_SUCCESS) t.mem->read(tb, tr, 60);
                fprintf(stderr, "[kq] t%llu machport 0x%x direct receive -> 0x%x size %llu (bits 0x%x remote 0x%x local 0x%x id 0x%x; trailer type %u size %u seq %u ctx 0x%x%08x)\n",
                        (unsigned long long)k.thread().tid, rname, (uint32_t)kr, (unsigned long long)ev.ext1, h[0], h[2], h[3], h[5], tr[0], tr[1], tr[2], tr[14], tr[13]);
                if (kr == ipc::KERN_SUCCESS && h[1] > 24) {
                    uint32_t w[16] = {}, n = std::min<uint32_t>((h[1] - 24) / 4, 16);
                    t.mem->read(b + 24, w, n * 4);
                    fprintf(stderr, "[kq]   body:");
                    for (uint32_t i = 0; i < n; i++) fprintf(stderr, " %08x", w[i]);
                    fprintf(stderr, "\n");
                }
            }
        }
        out.push_back(ev);
        if (kn.flags & gabi::EV_ONESHOT_) kn.enabled = false;
        if (kn.flags & gabi::EV_DISPATCH_) kn.enabled = false;
        if ((kn.flags & gabi::EV_ONESHOT_) && (kn.flags & kDispatch2) == kDispatch2 && xnu_deferdel()) kn.deferdel = true;   // knote_process: defer the drop
    }
}

// kevent(kq, changelist, nchanges, eventlist, nevents, const struct timespec* timeout)
// kevent64_s (iOS 6): ident u64, filter i16, flags u16, fflags u32, data i64, udata u64, ext[2] u64.
// A 64-bit task's struct kevent (LP64) is kevent64_s without ext[2]: 32 bytes.
// kevent_qos_s (iOS 9, xnu-3248): ident u64, filter i16, flags u16, qos i32, udata u64, fflags u32, xflags u32,
// data i64, ext[4] u64: 72 bytes. Layouts: kLayLegacy (kevent), kLayK64 (kevent64), kLayQos (kevent_qos).
enum { kLayLegacy = 0, kLayK64 = 1, kLayQos = 2 };
bool kev_read(Kernel& k, int lay, uint32_t addr, uint32_t i, GKevent& c) {
    const bool k64 = lay != kLayLegacy;
    if (lay == kLayQos) {
        uint8_t b[72];
        if (!k.mem().read(addr + 72 * i, b, 72)) return false;
        c = GKevent{};
        memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
        memcpy(&c.udata, b + 16, 8); memcpy(&c.fflags, b + 24, 4); memcpy(&c.data, b + 32, 8);
        memcpy(&c.ext0, b + 40, 8); memcpy(&c.ext1, b + 48, 8);
        return true;
    }
    if (!k64 && k.mem().is64) {
        uint8_t b[32];
        if (!k.mem().read(addr + 32 * i, b, 32)) return false;
        c = GKevent{};
        memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
        memcpy(&c.fflags, b + 12, 4); memcpy(&c.data, b + 16, 8); memcpy(&c.udata, b + 24, 8);
        return true;
    }
    if (!k64) {
        GKevent32 g;
        if (!k.mem().read(addr + 20 * i, &g, sizeof g)) return false;
        c = GKevent{g.ident, g.filter, g.flags, g.fflags, g.data, g.udata};   // data sign-extends (intptr_t)
        return true;
    }
    uint8_t b[48];
    if (!k.mem().read(addr + 48 * i, b, 48)) return false;
    memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
    memcpy(&c.fflags, b + 12, 4); memcpy(&c.data, b + 16, 8); memcpy(&c.udata, b + 24, 8);
    memcpy(&c.ext0, b + 32, 8); memcpy(&c.ext1, b + 40, 8);
    return true;
}
// Debug ring (IOSUSER_KQ_RING=1): the last events handed to guests, printed with a guest fault.
struct RingEv { int pid; uint64_t tid; int16_t filter; uint64_t ident; uint16_t flags; uint32_t fflags; uint64_t udata, data, ext0, ext1; };
static RingEv g_ring[512]; static std::atomic<uint64_t> g_ring_n{0};
static const bool g_ring_on = getenv("IOSUSER_KQ_RING") != nullptr;
void kev_write(Kernel& k, int lay, uint32_t addr, uint32_t i, const GKevent& e) {
    if (g_ring_on) { uint64_t n = g_ring_n.fetch_add(1); g_ring[n % 512] = RingEv{k.task().pid, k.thread().tid, e.filter, e.ident, e.flags, e.fflags, e.udata, (uint64_t)e.data, e.ext0, e.ext1}; }
    const bool k64 = lay != kLayLegacy;
    if (lay == kLayQos) {   // qos, xflags and ext[2..3] out as 0
        uint8_t b[72] = {};
        memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
        memcpy(b + 16, &e.udata, 8); memcpy(b + 24, &e.fflags, 4); memcpy(b + 32, &e.data, 8);
        memcpy(b + 40, &e.ext0, 8); memcpy(b + 48, &e.ext1, 8);
        k.mem().write(addr + 72 * i, b, 72);
        return;
    }
    if (!k64 && k.mem().is64) {
        uint8_t b[32];
        memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
        memcpy(b + 12, &e.fflags, 4); memcpy(b + 16, &e.data, 8); memcpy(b + 24, &e.udata, 8);
        k.mem().write(addr + 32 * i, b, 32);
        return;
    }
    if (!k64) {
        GKevent32 g{(uint32_t)e.ident, e.filter, e.flags, e.fflags, (int32_t)e.data, (uint32_t)e.udata};
        k.mem().write(addr + 20 * i, &g, 20);
        return;
    }
    uint8_t b[48] = {};
    memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
    memcpy(b + 12, &e.fflags, 4);
    memcpy(b + 16, &e.data, 8);
    memcpy(b + 24, &e.udata, 8);
    memcpy(b + 32, &e.ext0, 8); memcpy(b + 40, &e.ext1, 8);
    k.mem().write(addr + 48 * i, b, 48);
}

// kevent_qos KEVENT_FLAG_* (xnu-3248 sys/event.h).
constexpr uint32_t kKevImmediate = 0x01, kKevErrorEvents = 0x02, kKevStackEvents = 0x04, kKevWorkq = 0x20;

// trace: the port a Mach knote names
std::string machdesc(Kernel& k, uint32_t name) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    ipc::Entry* e = k.task().space.find(name);
    if (!e) return " (no entry)";
    char b[96];
    if (e->type & ipc::TYPE_PORT_SET) { snprintf(b, sizeof b, " (set of %zu)", e->pset->members.size()); return b; }
    if (e->port) { snprintf(b, sizeof b, " (%s#%llu queue %zu)", e->port->label.c_str(), (unsigned long long)e->port->serial, e->port->queue.size()); return b; }
    return " (?)";
}

constexpr uint32_t kKevPoke = 0x1000;   // internal: a kqueue poke (workq_poke) ends the wait with no events
Ret kevent_on(Kernel& k, int kqfd, uint32_t* a, int lay, uint32_t qflags);
Ret sys_kevent_impl(Kernel& k, uint32_t* a, int lay, uint32_t qflags = 0) {
    FileRef kqf = k.task().fds.get((int)a[0]);
    if (!kqf || !kqf->kqueue) return Ret::fail(EBADF);
    return kevent_on(k, kqf->fd, a, lay, qflags);
}

Ret kevent_on(Kernel& k, int kqfd, uint32_t* a, int lay, uint32_t qflags) {
    // a[5] (kevent64 `flags`) is ignored, as in xnu 2107 (kevent_internal: __unused flags; the iOS 6 SDK has
    // no KEVENT_FLAG_*). The timeout is checked first (itimerfix: negative or >= 1e9 ns is EINVAL).
    // kevent_qos (lay kLayQos) has no timeout: it waits forever unless qflags has KEVENT_FLAG_IMMEDIATE;
    // KEVENT_FLAG_ERROR_EVENTS returns only the change errors/receipts, never waiting; KEVENT_FLAG_STACK_EVENTS
    // fills the event list from its end down (xnu-3248 kevent_internal / kevent_copyout).
    const bool k64 = lay != kLayLegacy;
    const bool immediate = qflags & kKevImmediate;
    uint32_t tsaddr = lay == kLayQos ? 0 : k64 ? a[6] : a[5];
    int32_t tsv[2] = {0, 0};
    if (tsaddr) {
        if (!abi64::read_tvs(k.mem(), tsaddr, tsv, 1)) return Ret::fail(EFAULT);
        if (tsv[0] < 0 || tsv[1] < 0 || tsv[1] >= 1000000000) return Ret::fail(EINVAL);
    }
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_kqs.count(kqfd)) return Ret::fail(EBADF);
    }
    if (lay == kLayQos) { t_data_out = a[5]; t_data_avail = a[5] ? a[6] : 0; } else { t_data_out = 0; t_data_avail = 0; }
    std::vector<GKevent> out;
    const uint32_t max = a[4];
    auto slot = [&](size_t i) { return (uint32_t)((qflags & kKevStackEvents) ? max - 1 - i : i); };
    // xnu kevent_internal: an error or EV_RECEIPT takes an output slot (data = errno). With no slot left
    // an error ends the call and is returned as the errno (nevents == 0: the first error).
    int32_t fatal = 0;
    // The error/receipt event for change c (see kDispatch2).
    auto errev = [&](const GKevent& c, int32_t host_err) {
        const int32_t err = plat::darwin_errno(host_err);   // the guest reads `data`; `fatal` stays a host errno
        if (!xnu3789()) return GKevent{c.ident, c.filter, (uint16_t)gabi::EV_ERROR_, 0, err, c.udata};
        GKevent e = c; e.flags = (uint16_t)((c.flags & ~gabi::EV_SYSFLAGS_) | gabi::EV_ERROR_); e.data = err; return e;
    };
    auto emit = [&](const GKevent& ev, int32_t err) {
        if (out.size() < max) { out.push_back(ev); return true; }
        if (err) fatal = err;
        return err == 0;
    };
    // Changes.
    for (uint32_t i = 0; i < a[2] && !fatal; i++) {
        GKevent c;
        if (!kev_read(k, lay, a[1], i, c)) return Ret::fail(EFAULT);
        if (k.trace) fprintf(stderr, "[kq] t%llu kq%d change ident %llu filter %d flags 0x%x fflags 0x%x udata 0x%llx%s\n", (unsigned long long)k.thread().tid, kqfd, (unsigned long long)c.ident, c.filter, c.flags, c.fflags, (unsigned long long)c.udata, c.filter == kFiltMachPort ? machdesc(k, (uint32_t)c.ident).c_str() : "");
        if (c.filter == kFiltMachPort) {
            int32_t err = 0;
            {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].mach;
                // xnu-3789: with EV_UDATA_SPECIFIC the knote's identity is (ident, filter, udata): libdispatch registers a new
                // unote for a port name while the old one's delete may still follow, and the two must not be mixed up.
                const bool us = (c.flags & kEV_UDATA_SPECIFIC) != 0;
                // xnu-3789 knote_fdfind: a udata-specific change names only the udata-specific knote with its udata, any
                // other change only a knote that is not udata-specific.
                auto it = xnu3789() ? std::find_if(v.begin(), v.end(), [&](const MachKnote& n) { return n.name == c.ident && (us ? n.uspec && n.udata == c.udata : !n.uspec); })
                                    : std::find_if(v.begin(), v.end(), [&](const MachKnote& n) { return n.name == c.ident && (!us || !(n.flags & kEV_UDATA_SPECIFIC) || n.udata == c.udata); });
                if (c.flags & gabi::EV_DELETE_) {
                    if (it == v.end()) err = ENOENT;
                    else if (xnu_deferdel() && !(c.flags & gabi::EV_ENABLE_) && (it->flags & kDispatch2) == kDispatch2 && !it->enabled) { it->deferdel = true; err = EINPROGRESS; }
                    else v.erase(it);
                } else if (it != v.end() && it->deferdel) {
                    if (c.flags & gabi::EV_ENABLE_) it->enabled = true;   // re-enabling a deferred-delete knote: its last event is the fake EV_DELETE
                } else {
                    if (it == v.end()) {
                        if (!(c.flags & gabi::EV_ADD_)) err = ENOENT;
                        else { v.push_back(MachKnote{(uint32_t)c.ident, c.flags, c.fflags, c.udata, true}); it = v.end() - 1; it->uspec = us; }
                    }
                    if (!err) {
                        it->udata = c.udata;
                        it->direct = k64 && (c.fflags & kMachRcvMsg);   // only kevent64 (iOS 6) asks for it
                        if (k64) { it->fflags = c.fflags; it->ext0 = c.ext0; it->ext1 = c.ext1; }
                        // EV_UDATA_SPECIFIC stays in the knote's flags and comes back in every event, as in
                        // xnu-3789 (kn_kevent keeps it): libdispatch 703 _dispatch_mach_kevent_merge treats a
                        // machport event without it as an error (data = the port name, "enable: Unknown error").
                        it->flags = c.flags & (gabi::EV_ONESHOT_ | gabi::EV_CLEAR_ | gabi::EV_DISPATCH_ | kEV_UDATA_SPECIFIC);
                        if (c.flags & gabi::EV_DISABLE_) it->enabled = false;
                        if (c.flags & (gabi::EV_ENABLE_ | gabi::EV_ADD_)) it->enabled = !(c.flags & gabi::EV_DISABLE_);
                        // libdispatch 703 re-arms a delivered EV_DISPATCH machport knote with a plain update
                        // (EV_DISPATCH|EV_UDATA_SPECIFIC, no EV_ENABLE): a non-disabling update re-enables it.
                        else if ((c.flags & kEV_UDATA_SPECIFIC) && (c.flags & gabi::EV_DISPATCH_) && !(c.flags & gabi::EV_DISABLE_)) it->enabled = true;
                    }
                }
            }
            if ((err || (c.flags & gabi::EV_RECEIPT_)) && !emit(errev(c, err), err)) break;
            continue;
        }
        if (c.filter == gabi::EVFILT_PROC_ || c.filter == gabi::EVFILT_SIGNAL_ || c.filter == kEVFILT_VM) {
            int32_t err = 0;
            if (c.filter == gabi::EVFILT_PROC_ && (c.flags & gabi::EV_ADD_)) {
                std::lock_guard<std::mutex> g(k.ipc.mu);
                Task* t = k.find_task((int)(uint32_t)c.ident);
                if (!t || t->zombie) err = ESRCH;
            }
            if (!err) {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].soft;
                const bool us = (c.flags & kEV_UDATA_SPECIFIC) != 0;
                auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) {
                    return n.filter == c.filter && n.ident == c.ident && n.uspec == us && (!us || n.udata == c.udata);
                });
                if (c.flags & gabi::EV_DELETE_) {
                    if (it == v.end()) err = ENOENT;
                    else if (xnu_deferdel() && !(c.flags & gabi::EV_ENABLE_) && (it->flags & kDispatch2) == kDispatch2 && !it->enabled) { it->deferdel = true; err = EINPROGRESS; }
                    else v.erase(it);
                } else if (it != v.end() && it->deferdel) {
                    if (c.flags & gabi::EV_ENABLE_) { it->enabled = true; wake_one(kqfd); }   // its last event is the fake EV_DELETE
                } else {
                    if (it == v.end() && (c.flags & gabi::EV_ADD_)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; it->uspec = us; }
                    if (it != v.end()) {
                        it->flags = c.flags & (gabi::EV_ONESHOT_ | gabi::EV_CLEAR_ | gabi::EV_DISPATCH_ | kEV_UDATA_SPECIFIC);
                        if (c.filter == kEVFILT_VM) it->flags |= gabi::EV_CLEAR_;   // xnu filt_vmattach
                        it->fflags = c.fflags;
                        it->udata = c.udata;
                        if (c.flags & gabi::EV_DISABLE_) it->enabled = false;
                        if (c.flags & (gabi::EV_ENABLE_ | gabi::EV_ADD_)) it->enabled = !(c.flags & gabi::EV_DISABLE_);
                    } else err = ENOENT;
                }
            }
            if (k.trace) fprintf(stderr, "[kq] %d soft knote %s %llu flags 0x%x fflags 0x%x -> %d\n", k.task().pid, c.filter == EVFILT_PROC ? "proc" : c.filter == kEVFILT_VM ? "vm" : "signal", (unsigned long long)c.ident, c.flags, c.fflags, err);
            if ((err || (c.flags & gabi::EV_RECEIPT_)) && !emit(errev(c, err), err)) break;
            continue;
        }
        uintptr_t ident = c.ident;
        if (fd_filter(c.filter)) {
            int h = (c.ident >> 32) ? -1 : k.hfd((uint32_t)c.ident);
            if (h < 0) { if (!emit(errev(c, EBADF), EBADF)) break; continue; }
            ident = (uintptr_t)h;
        }
        struct kevent hc;
        EV_SET(&hc, ident, c.filter, c.flags | EV_RECEIPT, c.fflags, c.data, (void*)(uintptr_t)c.udata);   // 64-bit data/udata pass whole (host struct kevent)
        struct kevent res;
        struct timespec zero = {0, 0};
        // g_mu across the host change and the regs update: a knote that is ready at once (a connection already waiting on
        // a listening socket) can be fetched by another thread before this one records it. That thread took it for a
        // stale knote and deleted it, so lockdownd never accepted again (boot stuck at the Apple logo).
        std::unique_lock<std::mutex> reg_lk(g_mu, std::defer_lock);
        if (fd_filter(c.filter)) reg_lk.lock();
        int n = hostio::kevent(kqfd, &hc, 1, &res, 1, &zero);
        int32_t err = (n == 1 && (res.flags & EV_ERROR)) ? (int32_t)res.data : (n < 0 ? errno : 0);
        if (err && k.trace) fprintf(stderr, "[kq] change ident %llu filter %d -> error %d\n", (unsigned long long)c.ident, c.filter, err);
        if (fd_filter(c.filter)) {
            auto& regs = g_kqs[kqfd].regs;
            auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.gfd == (int)(uint32_t)c.ident && r.filter == c.filter; });
            if (c.flags & gabi::EV_DELETE_) { if (it != regs.end() && err != EINPROGRESS) regs.erase(it); }   // EINPROGRESS: the host defers it (kDispatch2)
            else if (!err) {
                if (it == regs.end() && (c.flags & gabi::EV_ADD_)) { regs.push_back(FdReg{(int)(uint32_t)c.ident, c.filter, (int)ident}); it = regs.end() - 1; }
                if (it != regs.end()) {
                    it->hfd = (int)ident;
                    it->flags = c.flags & (gabi::EV_ONESHOT_ | gabi::EV_CLEAR_ | gabi::EV_DISPATCH_);
                    it->fflags = c.fflags;
                    it->data = c.data;
                    it->udata = c.udata;
                    if (c.flags & gabi::EV_DISABLE_) it->enabled = false;
                    else if (c.flags & (gabi::EV_ENABLE_ | gabi::EV_ADD_)) it->enabled = true;
                }
            }
        }
        if (reg_lk.owns_lock()) reg_lk.unlock();
        if ((err || (c.flags & gabi::EV_RECEIPT_)) && !emit(errev(c, err), err)) break;
    }
    if (fatal) {
        for (size_t i = 0; i < out.size(); i++) kev_write(k, lay, a[3], slot(i), out[i]);
        return Ret::fail(fatal);
    }
    if (a[2]) {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        if (mach_any(g_kqs[kqfd])) trigger(kqfd, kReadyIdent);
    }
    if (k.trace) fprintf(stderr, "[kq] t%llu kevent(%d, nchanges %u, nevents %u) -> %zu receipts/errors\n", (unsigned long long)k.thread().tid, kqfd, a[2], max, out.size());
    if (max == 0 || !out.empty() || (qflags & kKevErrorEvents)) {
        for (size_t i = 0; i < out.size(); i++) kev_write(k, lay, a[3], slot(i), out[i]);
        return Ret::ok((int64_t)out.size());
    }
    const bool wq_timeout = lay == kLayQos && !immediate && t_wq_timeout_ns >= 0;
    bool has_timeout = tsaddr != 0 || immediate || wq_timeout;
    struct timespec deadline_ts{};
#ifdef __APPLE__
    struct timeval start;
    gettimeofday(&start, nullptr);
#else
    const uint64_t start = plat::clock_ns(CLOCK_MONOTONIC);   // a timeout must not follow the wall clock being set
#endif
    int64_t limit_ns = 0;
    if (wq_timeout) limit_ns = t_wq_timeout_ns;
    else if (has_timeout) {
        limit_ns = (int64_t)tsv[0] * 1000000000 + tsv[1];
    }
    Task& t = k.task();
    if (k.trace) fprintf(stderr, "[kq] t%llu kevent(%d) waiting (%s)\n", (unsigned long long)k.thread().tid, kqfd, has_timeout ? "timeout" : "forever");
    // Last pass: did Mach/soft knotes give events, and did the host fetch take kReadyIdent?
    bool from_ipc = false, ate_ready = false;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            std::lock_guard<std::mutex> g(g_mu);
            t_in_ready = true;
            mach_ready(k, g_kqs[kqfd], out, max, lk);
            t_in_ready = false;
            if (t_deferred) { t_deferred = false; on_enqueue_locked(); }
            soft_ready(g_kqs[kqfd], out, max);
        }
        from_ipc = !out.empty();   // out is empty at the top of every pass
        // Guest-visible host events (never blocks), then wait on W if there is nothing yet.
        // Fetch exactly the room left: a host event fetched but not handed to the guest is lost for
        // good when its knote is EV_CLEAR or EV_DISPATCH (libdispatch read/write sources are
        // EV_DISPATCH and its manager waits with nevents = 1; a dropped read event left lockdownd
        // never reading a client request, and SpringBoard/DataMigrator blocked in select forever).
        // Only our kReadyIdent (or a stale knote) can take a slot without giving the guest an
        // event; then fetch once more for that slot. A level-triggered event the first fetch
        // already returned comes back: skip it. An EV_CLEAR one that fired again: merge it.
        struct timespec zero = {0, 0};
        struct Seen { uintptr_t ident; int16_t filter; size_t idx; };
        std::vector<Seen> seen;
        ate_ready = false;
        for (int pass = 0; pass < 2 && out.size() < max; pass++) {
        std::vector<struct kevent> hev(max - out.size());
        int n = hostio::kevent(kqfd, nullptr, 0, hev.data(), (int)hev.size(), &zero);
        if (n < 0 && errno != EINTR) return Ret::fail(errno);
        bool internal = false;
        for (int i = 0; i < n; i++) {
            if (hev[i].filter == EVFILT_USER && (hev[i].ident == kWakeIdent || hev[i].ident == kReadyIdent)) { internal = ate_ready = true; continue; }
#ifndef __APPLE__
            // Our kqueue reports host errnos: a socket's error in fflags with EV_EOF, and EV_ERROR data.
            if ((hev[i].filter == EVFILT_READ || hev[i].filter == EVFILT_WRITE) && (hev[i].flags & EV_EOF)) hev[i].fflags = (uint32_t)plat::darwin_errno((int)hev[i].fflags);
            if (hev[i].flags & EV_ERROR) hev[i].data = plat::darwin_errno((int)hev[i].data);
#endif
            if (pass > 0) {
                auto sit = std::find_if(seen.begin(), seen.end(), [&](const Seen& s) { return s.ident == hev[i].ident && s.filter == hev[i].filter; });
                if (sit != seen.end()) {
                    if (hev[i].flags & EV_CLEAR) {
                        GKevent& o = out[sit->idx];
                        o.fflags |= hev[i].fflags;
                        o.data = hev[i].filter == EVFILT_TIMER ? o.data + (int64_t)hev[i].data : (int64_t)hev[i].data;
                        o.flags |= (uint16_t)(hev[i].flags & (EV_EOF | EV_ERROR));
                    }
                    continue;
                }
            }
            uint64_t ident = hev[i].ident;   // whole: 64-bit launchd names a job's respawn timer by the job's address
            if (fd_filter(hev[i].filter)) {
                int g = -1;
                std::unique_lock<std::mutex> gl(g_mu);   // held to the stale delete: the fd number must not be registered again between
                {
                    auto& regs = g_kqs[kqfd].regs;
                    auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                    if (it != regs.end()) {
                        g = it->gfd;
                        // the host dropped it (a DISPATCH2 one-shot is only dropped with its fake EV_DELETE, see kDispatch2)
                        if ((hev[i].flags & EV_ONESHOT) && ((hev[i].flags & EV_DELETE) || (hev[i].flags & kDispatch2) != kDispatch2)) regs.erase(it);
                    }
                }
                if (g < 0) {
                    // No guest fd owns this host knote any more (missed close path): never hand the
                    // guest a stale udata. Delete it so a level-triggered EOF stops waking us.
                    fprintf(stderr, "[kq] pid %d: dropping stale host knote fd %d filter %d flags 0x%x udata 0x%x\n", t.pid, (int)hev[i].ident, hev[i].filter, hev[i].flags, (uint32_t)(uintptr_t)hev[i].udata);
                    struct kevent d;
                    EV_SET(&d, hev[i].ident, hev[i].filter, EV_DELETE, 0, 0, nullptr);
                    hostio::kevent(kqfd, &d, 1, nullptr, 0, nullptr);
                    internal = true;
                    continue;
                }
                ident = (uint32_t)g;
            }
            GKevent e{ident, hev[i].filter, (uint16_t)(hev[i].flags & ~EV_RECEIPT), hev[i].fflags, (int64_t)hev[i].data, (uint64_t)(uintptr_t)hev[i].udata};
            seen.push_back({hev[i].ident, hev[i].filter, out.size()});
            out.push_back(e);
        }
        if (!internal || n < (int)hev.size()) break;   // drained, or every slot went to the guest
        }
        // kReadyIdent was consumed with nothing to show: a message may have been queued after
        // mach_ready ran (its trigger is now gone). Look again instead of blocking on W.
        if (out.empty() && (qflags & kKevPoke)) {
            std::lock_guard<std::mutex> g(g_mu);
            if (g_kqs[kqfd].poke > 0) { g_kqs[kqfd].poke--; break; }
        }
        if (out.empty() && ate_ready && !t.exiting && !k.thread().kicked) continue;
        struct timespec* tp = &zero;
        if (out.empty() && !t.exiting && !k.thread().kicked) {
            if (has_timeout) {
#ifdef __APPLE__
                struct timeval now;
                gettimeofday(&now, nullptr);
                int64_t el = ((int64_t)now.tv_sec - start.tv_sec) * 1000000000 + ((int64_t)now.tv_usec - start.tv_usec) * 1000;
#else
                const int64_t el = (int64_t)(plat::clock_ns(CLOCK_MONOTONIC) - start);
#endif
                int64_t left = limit_ns - el;
                if (left < 0) left = 0;
                deadline_ts = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
                tp = &deadline_ts;
            } else {
                tp = nullptr;
            }
            int w;
            {
                std::lock_guard<std::mutex> g(g_mu);
                w = g_kqs[kqfd].w;
            }
            struct kevent wev[4];
#ifdef __APPLE__
            hostio::kevent(w, nullptr, 0, wev, 4, tp);
#else
            hostio::kevent_wait(w, wev, 4, tp, [&] { return t.exiting || k.thread().kicked; });   // kicks set these first
#endif
        }
        if (!out.empty() || t.exiting) break;
        if (k.thread().kicked) return Ret::fail(EINTR);
        if (has_timeout && tp && tp->tv_sec == 0 && tp->tv_nsec == 0) break;
    }
    {
        // G readable exactly when Mach or soft events are left (max reached). When the last pass
        // filled the list from Mach/soft knotes without fetching kReadyIdent from G (the list was
        // full first), the trigger that announced them is stale: drop it, then set it again if
        // anything is still pending. Both locks are held, so a post (kq_post_proc/signal,
        // on_enqueue) is either seen here or triggers after.
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        Kq& q = g_kqs[kqfd];
        if (from_ipc && !ate_ready) reset_ready(kqfd);
        bool more = mach_any(q);
        for (auto& kn : q.soft) more |= kn.enabled && (kn.pending || kn.deferdel);
        if (more) trigger(kqfd, kReadyIdent);
    }
    for (size_t i = 0; i < out.size(); i++) kev_write(k, lay, a[3], slot(i), out[i]);
    if (k.trace) {
        fprintf(stderr, "[kq] kevent(%d) -> %zu events", kqfd, out.size());
        for (auto& e : out) fprintf(stderr, " {ident 0x%llx filter %d flags 0x%x fflags 0x%x data %lld}", (unsigned long long)e.ident, e.filter, e.flags, e.fflags, (long long)e.data);
        fprintf(stderr, "\n");
    }
    return Ret::ok((int64_t)out.size());
}

Ret sys_kevent(Kernel& k, const uint32_t* a) { uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i]; return sys_kevent_impl(k, v, kLayLegacy); }
Ret sys_kevent64(Kernel& k, const uint32_t* a) { uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i]; return sys_kevent_impl(k, v, kLayK64); }
// kevent_qos(fd, changelist, nchanges, eventlist, nevents, data_out, size_t* data_available, flags) (iOS 9).
// No filter here returns out-of-line data, so data_out / *data_available are left alone (xnu writes
// *data_available back only when it changed). The workq kqueue (KEVENT_FLAG_WORKQ) is never set up:
// bsdthread_register reports no kevent workqueue feature, so libdispatch does not ask for it.
Ret kevent_qos_impl(Kernel& k, const uint32_t* a) {
    uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i];
    if (k.trace) fprintf(stderr, "[kq] kevent_qos(fd %d, nchanges %u, nevents %u, data_out 0x%x, avail 0x%x, flags 0x%x)\n", (int)v[0], v[2], v[4], v[5], v[6], v[7]);
    if (v[7] & kKevWorkq) {   // KEVENT_FLAG_WORKQ (iOS 10): the task's workqueue kqueues
        unsigned touched = 0;
        int64_t n = kq_workq_changes(k, v[1], v[2], v[3], v[4], v[7], &touched);
        if (n < 0) return Ret::fail((int)-n);
        if (touched) workq_kev_ensure(k, touched, true);
        return Ret::ok(n);
    }
    return sys_kevent_impl(k, v, kLayQos, v[7] & 0x2f);
}

}  // namespace

void kq_dump_ring(int pid) {
    if (!g_ring_on) return;
    const uint64_t n = g_ring_n.load();
    int shown = 0;
    for (uint64_t i = n; i > 0 && n - i < 512 && shown < 30; i--) {
        const RingEv& r = g_ring[(i - 1) % 512];
        if (r.pid != pid) continue;
        fprintf(stderr, "[kqring] #%llu t%llu filter %d ident %llu flags 0x%x fflags 0x%x udata 0x%llx data 0x%llx ext0 0x%llx ext1 0x%llx\n", (unsigned long long)(i - 1), (unsigned long long)r.tid, r.filter,
                (unsigned long long)r.ident, r.flags, r.fflags, (unsigned long long)r.udata, (unsigned long long)r.data, (unsigned long long)r.ext0, (unsigned long long)r.ext1);
        shown++;
    }
}

Ret sys_kevent64_ios6(Kernel& k, const uint32_t* a) { return sys_kevent64(k, a); }
Ret sys_kevent_qos(Kernel& k, const uint32_t* a) { return kevent_qos_impl(k, a); }

// ---- kevent workqueue (iOS 10): the task's two hidden kqueues, [0] default QoS and [1] event manager ----
void Task::WqKq::release() {
    for (int& f : fd) {
        if (f < 0) continue;
        kqueue_closed(f);
        hostio::close(f);
        f = -1;
    }
}

namespace {
int wq_kq_fd(Kernel& k, Task& t, int which) {
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (t.wq_kq.fd[which] >= 0) return t.wq_kq.fd[which];
    }
    int fd = make_kq(k, t);
    std::lock_guard<std::mutex> g(g_mu);
    if (t.wq_kq.fd[which] >= 0) {   // lost a race: drop ours
        if (fd >= 0) { auto it = g_kqs.find(fd); if (it != g_kqs.end()) { hostio::close(it->second.w); g_kqs.erase(it); } hostio::close(fd); }
        return t.wq_kq.fd[which];
    }
    t.wq_kq.fd[which] = fd;
    return fd;
}
constexpr int32_t kQosEventManager = 0x02000000;   // _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG
}  // namespace

// kevent_qos(-1, changes, n, events, nevents, ..., KEVENT_FLAG_WORKQ): the changes go to the default or the manager
// kqueue by their qos field; only receipts/errors come back (the events are for workqueue threads). `touched`
// gets bit 0/1 for each queue that took a change. Returns the number of events written (errors), or -errno.
int64_t kq_workq_changes(Kernel& k, uint32_t changes, uint32_t nchanges, uint32_t events, uint32_t nevents, uint32_t qflags, unsigned* touched) {
    // xnu has one workq kqueue: a change without EV_ADD names a knote added with any qos. Here a knote lives in the
    // kqueue its qos picked, so a change that finds nothing (ENOENT) is tried on the other one. Each change is
    // copied below the stack pointer first: the error receipt is written over the change when the lists overlap.
    const uint32_t sp = k.cpu().is64() ? (uint32_t)k.cpu().xreg(31) : k.cpu().reg(13);
    const uint32_t tmp = (sp - 512 - 72) & ~15u;
    int nout = 0;
    for (uint32_t i = 0; i < nchanges; i++) {
        uint8_t raw[72];
        if (!k.mem().read(changes + i * 72, raw, sizeof raw) || !k.mem().write(tmp, raw, sizeof raw)) return -EFAULT;
        int32_t qos; memcpy(&qos, raw + 12, 4);
        uint16_t cflags; memcpy(&cflags, raw + 10, 2);
        const int first = (qos & kQosEventManager) ? 1 : 0;
        for (int attempt = 0; attempt < 2; attempt++) {
            const int which = attempt ? 1 - first : first;
            int fd = wq_kq_fd(k, k.task(), which);
            if (fd < 0) return -EMFILE;
            uint32_t v[8] = {0, tmp, 1, events + nout * 72, nevents - (uint32_t)nout, 0, 0, 0};
            Ret r = kevent_on(k, fd, v, kLayQos, (qflags & kKevStackEvents) | kKevImmediate | kKevErrorEvents);
            if (r.err == ENOENT && !(cflags & gabi::EV_ADD_) && !attempt) continue;   // no event slot: the error is the errno
            if (r.err) return -(int64_t)r.err;
            if (r.val == 1 && !(cflags & gabi::EV_ADD_) && !attempt) {
                int64_t data = 0;
                k.mem().read(events + nout * 72 + 32, &data, 8);
                if ((int32_t)data == gabi::ENOENT_) continue;
            }
            nout += (int)r.val;
            if (touched) *touched |= 1u << which;
            break;
        }
    }
    return nout;
}

// Wait on a hidden kqueue for up to `max` events into the guest buffer (or a poke): the event count.
int64_t kq_workq_wait(Kernel& k, int which, uint32_t buf, uint32_t max, uint32_t data, uint32_t dsize, int64_t timeout_ns) {
    int fd = wq_kq_fd(k, k.task(), which);
    if (fd < 0) return -EMFILE;
    uint32_t v[8] = {0, 0, 0, buf, max, data, dsize, 0};
    t_wq_timeout_ns = timeout_ns;
    Ret r = kevent_on(k, fd, v, kLayQos, kKevPoke);
    t_wq_timeout_ns = -1;
    if (r.err) return -(int64_t)r.err;
    return r.val;
}

void kq_workq_poke(Kernel& k, int which) {
    int fd = wq_kq_fd(k, k.task(), which);
    if (fd < 0) return;
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_kqs.find(fd);
    if (it == g_kqs.end()) return;
    it->second.poke++;
    trigger(it->second.w, kWakeIdent);
}

// ---- idle kevent workqueue watch (iOS 10) ----
// xnu-3789 keeps no thread for an idle kevent workqueue: a knote that activates files a thread request and the pool
// makes or wakes a thread; idle ones are reaped. Here the thread that waits on a hidden kqueue is what notices host
// knotes (fd, timer, proc, user) firing, so the last one of each queue stayed parked forever: 2 host threads per
// process, ~280 of ~550 at the end of an iOS 10 first boot. Now the last one may retire too once its queue is
// handed to this watch: one host thread with one host kqueue holding a one-shot EVFILT_READ on each idle queue's G
// fd (G is readable exactly while it has a host event or the kReadyIdent trigger that Mach and soft knotes post).
// When it fires the task gets a kevent thread again (workq_kev_wakeup: only if none is parked). Mach messages
// still spawn at once through on_enqueue_locked.
namespace {
std::mutex g_watch_mu;   // held for a pass (kq_watch_forget takes it: a pass never outlives its Kernel)
int g_watch_kq = -1;
Kernel* g_watch_kern = nullptr;   // the Kernel whose queues are watched (g_watch_mu)
#ifndef IOS_USER_COOPERATIVE
void kev_watch_loop(int xq) {
    for (;;) {
        struct kevent ev[16];
        const int n = hostio::kevent(xq, nullptr, 0, ev, 16, nullptr);
        if (n <= 0) continue;
        std::lock_guard<std::mutex> wg(g_watch_mu);
        Kernel* k = g_watch_kern;
        if (!k) continue;
        std::lock_guard<std::mutex> lk(k->ipc.mu);
        for (int i = 0; i < n; i++) {
            if (ev[i].flags & EV_ERROR) continue;
            const int fd = (int)ev[i].ident;
            const uintptr_t u = (uintptr_t)ev[i].udata;
            const int pid = (int)(u >> 1), which = (int)(u & 1);
            Task* t = nullptr;
            for (auto& tp : k->tasks)
                if (tp && tp->pid == pid && !tp->zombie && !tp->exiting) { t = tp.get(); break; }
            if (!t) continue;
            { std::lock_guard<std::mutex> g(g_mu); if (t->wq_kq.fd[which] != fd) continue; }   // closed, fd reused
            workq_kev_wakeup(*k, *t, which);
        }
    }
}
#endif
}  // namespace

void kq_watch_forget(Kernel& k) {
    std::lock_guard<std::mutex> g(g_watch_mu);
    if (g_watch_kern == &k) g_watch_kern = nullptr;
}

bool kq_workq_watch(Kernel& k, Task& t, int which) {
#ifdef IOS_USER_COOPERATIVE
    (void)k; (void)t; (void)which;
    return false;
#else
    int xq;
    {
        std::lock_guard<std::mutex> g(g_watch_mu);
        g_watch_kern = &k;
        if (g_watch_kq < 0) {   // started by the first retiring thread, long before any host thread cap
            int q = hostio::kqueue();
            if (q >= 0) {
                try { timerq::service("kev watch", [q] { kev_watch_loop(q); }).detach(); g_watch_kq = q; }
                catch (const std::exception&) { hostio::close(q); }
            }
        }
        xq = g_watch_kq;
    }
    if (xq < 0) return false;
    int fd;
    { std::lock_guard<std::mutex> g(g_mu); fd = t.wq_kq.fd[which]; }
    if (fd < 0) return false;
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, (void*)(uintptr_t)(((uintptr_t)t.pid << 1) | (uintptr_t)which));
    return hostio::kevent(xq, &ev, 1, nullptr, 0, nullptr) == 0;
#endif
}

void kqueue_closed(int fd) {
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_kqs.find(fd);
    if (it == g_kqs.end()) return;
    if (it->second.w >= 0) hostio::close(it->second.w);
    g_kqs.erase(it);
}

void kq_fd_closed(FdTable* fdt, int gfd, int hostfd) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.fdt != fdt) continue;
        for (size_t i = 0; i < kq.regs.size();) {
            FdReg r = kq.regs[i];
            if (r.gfd != gfd) { i++; continue; }
            kq.regs.erase(kq.regs.begin() + i);
            if (r.hfd != hostfd) continue;
            bool shared = std::any_of(kq.regs.begin(), kq.regs.end(), [&](const FdReg& o) { return o.hfd == r.hfd && o.filter == r.filter; });
            if (shared) continue;   // a dup of the same host file is still registered for this filter
            struct kevent d;
            EV_SET(&d, (uintptr_t)r.hfd, r.filter, EV_DELETE, 0, 0, nullptr);
            hostio::kevent(fd, &d, 1, nullptr, 0, nullptr);
        }
    }
}

int kq_host_fd_replaced(int hostfd) {
    std::lock_guard<std::mutex> g(g_mu);
    int n = 0;
    for (auto& [fd, kq] : g_kqs)
        for (auto& r : kq.regs) {
            if (r.hfd != hostfd) continue;
            // dup2 closed the old file, which took its knotes with it. A dup sharing this host fd and filter
            // registers the same knote: the last registration wins, as it does on the host.
            struct kevent ev;
            EV_SET(&ev, (uintptr_t)r.hfd, r.filter, EV_ADD | r.flags | (r.enabled ? 0 : EV_DISABLE), r.fflags, r.data,
                   (void*)(uintptr_t)r.udata);
            if (hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr) == 0) n++;
        }
    return n;
}

void kq_post_signal(Task& t, int sig) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.owner != &t) continue;
        bool hit = false;
        for (auto& kn : kq.soft)
            if (kn.filter == gabi::EVFILT_SIGNAL_ && kn.ident == (uint32_t)sig) { kn.pending = true; kn.data++; hit = true; }
        if (hit) wake_one(fd);
    }
}

void kq_post_proc(int pid, uint32_t note, int32_t data) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        bool hit = false;
        for (auto& kn : kq.soft)
            if (kn.filter == gabi::EVFILT_PROC_ && kn.ident == (uint32_t)pid && (kn.fflags & note)) {
                kn.pending = true; kn.pend_fflags |= note; kn.data = data; hit = true;
            }
        if (hit) wake_one(fd);
    }
}

int kq_post_vm_pressure(const Task* only) {
    std::lock_guard<std::mutex> g(g_mu);
    int n = 0;
    for (auto& [fd, kq] : g_kqs) {
        if (only && kq.owner != only) continue;
        bool hit = false;
        for (auto& kn : kq.soft)   // xnu filt_vm: NOTE_VM_PRESSURE for knotes that asked for it
            if (kn.filter == kEVFILT_VM && (kn.fflags & kNOTE_VM_PRESSURE)) {
                kn.pending = true; kn.pend_fflags |= kNOTE_VM_PRESSURE; hit = true;
            }
        if (hit) { wake_one(fd); n++; }
    }
    return n;
}

void kq_wake_all() { wake_all(); }

void register_bsd_kqueue(SyscallTable& t) {
    t.bsd[362] = sys_kqueue;
    t.bsd[363] = sys_kevent;
}

}  // namespace kern

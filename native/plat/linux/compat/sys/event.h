// Darwin <sys/event.h> for non-Apple hosts. kqueue() and kevent() are our own, implemented over
// epoll in plat/linux/kqueue.cpp (T13), so kern/hostio.h's inline ::kqueue / ::kevent wrappers and
// kern/bsd_kqueue.cpp work unchanged. Rules:
//  - a kqueue is a real host fd: close() destroys it, and it can be polled / added to another kqueue;
//  - knotes on an fd die when it is closed: kern::hostio::close calls plat_kqueue_fd_closed() first;
//  - failures return -1 with a HOST errno; per-change errors come back as EV_ERROR events whose
//    data is also a HOST errno (the caller translates with plat::darwin_errno, T26);
//  - thread safe like the real one.
#pragma once
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

struct kevent {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};
struct kevent64_s {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
};
#define EV_SET(kevp, a, b, c, d, e, f) do { struct kevent* k_ = (kevp); k_->ident = (uintptr_t)(a); k_->filter = (int16_t)(b); \
    k_->flags = (uint16_t)(c); k_->fflags = (uint32_t)(d); k_->data = (intptr_t)(e); k_->udata = (f); } while (0)

#ifdef __cplusplus
extern "C" {
#endif
int kqueue(void);
int kevent(int kq, const struct kevent* changelist, int nchanges, struct kevent* eventlist, int nevents, const struct timespec* timeout);
void plat_kqueue_fd_closed(int fd);
// The socket error kevent() took from fd while filling an event (on Linux reading SO_ERROR clears it, on
// Darwin's filters it does not). 0 if none; reading it here clears it. For getsockopt(SO_ERROR) and reads (T26).
int plat_kqueue_so_error(int fd);
#ifdef __cplusplus
}
#endif

// kqueue filters
#define EVFILT_READ (-1)
#define EVFILT_WRITE (-2)
#define EVFILT_AIO (-3)
#define EVFILT_VNODE (-4)
#define EVFILT_PROC (-5)
#define EVFILT_SIGNAL (-6)
#define EVFILT_TIMER (-7)
#define EVFILT_MACHPORT (-8)
#define EVFILT_FS (-9)
#define EVFILT_USER (-10)
#define EVFILT_VM (-12)
#define EVFILT_SOCK (-13)
#define EVFILT_MEMORYSTATUS (-14)
#define EVFILT_EXCEPT (-15)
#define EVFILT_SYSCOUNT 0x13
// kevent flags
#define EV_ADD 0x1
#define EV_DELETE 0x2
#define EV_ENABLE 0x4
#define EV_DISABLE 0x8
#define EV_ONESHOT 0x10
#define EV_CLEAR 0x20
#define EV_RECEIPT 0x40
#define EV_DISPATCH 0x80
#define EV_UDATA_SPECIFIC 0x100
#define EV_DISPATCH2 0x180
#define EV_VANISHED 0x200
#define EV_SYSFLAGS 0xf000
#define EV_FLAG0 0x1000
#define EV_FLAG1 0x2000
#define EV_EOF 0x8000
#define EV_ERROR 0x4000
// fflags: user, read/write, vnode, proc, timer, vm
#define NOTE_TRIGGER 0x1000000
#define NOTE_FFNOP 0x0
#define NOTE_FFAND 0x40000000
#define NOTE_FFOR 0x80000000u
#define NOTE_FFCOPY 0xc0000000u
#define NOTE_FFCTRLMASK 0xc0000000u
#define NOTE_FFLAGSMASK 0xffffff
#define NOTE_LOWAT 0x1
#define NOTE_OOB 0x2
#define NOTE_DELETE 0x1
#define NOTE_WRITE 0x2
#define NOTE_EXTEND 0x4
#define NOTE_ATTRIB 0x8
#define NOTE_LINK 0x10
#define NOTE_RENAME 0x20
#define NOTE_REVOKE 0x40
#define NOTE_NONE 0x80
#define NOTE_FUNLOCK 0x100
#define NOTE_EXIT 0x80000000u
#define NOTE_FORK 0x40000000
#define NOTE_EXEC 0x20000000
#define NOTE_REAP 0x10000000
#define NOTE_SIGNAL 0x8000000
#define NOTE_EXITSTATUS 0x4000000
#define NOTE_EXIT_DETAIL 0x2000000
#define NOTE_PDATAMASK 0xfffff
#define NOTE_PCTRLMASK (-1048576)
#define NOTE_TRACK 0x1
#define NOTE_TRACKERR 0x2
#define NOTE_CHILD 0x4
#define NOTE_SECONDS 0x1
#define NOTE_USECONDS 0x2
#define NOTE_NSECONDS 0x4
#define NOTE_ABSOLUTE 0x8
#define NOTE_LEEWAY 0x10
#define NOTE_CRITICAL 0x20
#define NOTE_BACKGROUND 0x40
#define NOTE_MACH_CONTINUOUS_TIME 0x80
#define NOTE_MACHTIME 0x100
#define NOTE_VM_PRESSURE 0x80000000u
#define NOTE_VM_PRESSURE_TERMINATE 0x40000000
#define NOTE_VM_PRESSURE_SUDDEN_TERMINATE 0x20000000
#define NOTE_VM_ERROR 0x10000000
#define NOTE_CONNRESET 0x1
#define NOTE_READCLOSED 0x2
#define NOTE_WRITECLOSED 0x4
#define NOTE_TIMEOUT 0x8
#define NOTE_NOSRCADDR 0x10
#define NOTE_CONNECTED 0x800
#define NOTE_DISCONNECTED 0x1000

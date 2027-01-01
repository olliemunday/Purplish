// The POSIX layer of the Windows build: what <unistd.h>, <sys/socket.h>, <sys/epoll.h> ... give the core elsewhere,
// with LINUX numbers, structs and behaviour, so the core's Linux side (plat/linux, kern/file_abi.h) is used as it is.
// Every header in plat/win/compat ends up here. Implemented in plat/win/lx_*.cpp, in this process only: pipes,
// local sockets, epoll and signals between threads never reach the OS.
//
// Names: functions are lx_<name> at link level (an asm label, so C++ members called read or open are not touched) and
// structs are lx_<name> through macros. errno keeps the UCRT's numbers (see the block below for the ones it lacks).
// The implementation includes this after <windows.h> with LX_IMPL set and then uses the lx_ names itself.
//
// Paths: "/Users/x" is on the drive the program was started on (Windows reads it the same way), "/d:/x" and "D:\x"
// name another. File modes, owners, links and sockets on disk are stored as WSL stores them.
#pragma once
#include <corecrt.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#ifndef LX_IMPL
#define LXFN(ret, name, args) ret name args __asm__("lx_" #name)
#else
#define LXFN(ret, name, args) ret lx_##name args
#endif

// ---- types (before mingw's <sys/types.h> can say otherwise) ----
#ifndef LX_IMPL
#ifndef _INO_T_DEFINED
#define _INO_T_DEFINED
typedef unsigned short _ino_t;
typedef uint64_t ino_t;
#endif
#ifndef _DEV_T_DEFINED
#define _DEV_T_DEFINED
typedef unsigned int _dev_t;
typedef uint64_t dev_t;
#endif
#ifndef _PID_T_
#define _PID_T_
typedef int _pid_t;
typedef int pid_t;
#endif
#ifndef _MODE_T_
#define _MODE_T_
typedef unsigned short _mode_t;
typedef uint32_t mode_t;
#endif
typedef uint32_t uid_t;
typedef uint32_t gid_t;
typedef uint64_t nlink_t;
typedef int64_t blkcnt_t;
typedef int64_t blksize_t;
typedef uint64_t fsblkcnt_t;
typedef uint64_t fsfilcnt_t;
typedef uint32_t id_t;
typedef char* caddr_t;
typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned long u_long;
typedef uint8_t u_int8_t;
typedef uint16_t u_int16_t;
typedef uint32_t u_int32_t;
typedef uint64_t u_int64_t;
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#ifndef __NO_OFF_T_COLLISION
#include <_mingw_off_t.h>
#endif
typedef int64_t lx_off_t;
#ifndef LX_IMPL
typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;
typedef uint32_t in_addr_t;
typedef uint16_t in_port_t;
typedef unsigned long nfds_t;
typedef unsigned int tcflag_t;
typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef uint64_t rlim_t;
typedef unsigned useconds_t;
#endif
#ifndef _POSIX_THREAD_SAFE_FUNCTIONS
#define _POSIX_THREAD_SAFE_FUNCTIONS 200112L   // gmtime_r, localtime_r
#endif
#include <sys/timeb.h>
#include <time.h>
#include <_timeval.h>

// ---- errno: names the UCRT lacks (never returned by it) ----
#undef EWOULDBLOCK
#define EWOULDBLOCK EAGAIN
#ifndef ENOTBLK
#define ENOTBLK 215
#endif
#ifndef EREMOTE
#define EREMOTE 266
#endif
#ifndef EMULTIHOP
#define EMULTIHOP 272
#endif
#ifndef EUSERS
#define EUSERS 287
#endif
#ifndef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT 294
#endif
#ifndef EPFNOSUPPORT
#define EPFNOSUPPORT 296
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 308
#endif
#ifndef ETOOMANYREFS
#define ETOOMANYREFS 309
#endif
#ifndef EHOSTDOWN
#define EHOSTDOWN 312
#endif
#ifndef ESTALE
#define ESTALE 316
#endif
#ifndef EDQUOT
#define EDQUOT 322
#endif

#include "plat/win/lx_const.h"

#define S_ISREG_LX(m) (((m) & S_IFMT) == S_IFREG)
#ifndef LX_IMPL
#undef S_ISREG
#undef S_ISDIR
#undef S_ISLNK
#undef S_ISCHR
#undef S_ISBLK
#undef S_ISFIFO
#undef S_ISSOCK
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m) (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f)
#define WTERMSIG(s) ((s) & 0x7f)
#define WIFSTOPPED(s) (((s) & 0xff) == 0x7f)
#define WSTOPSIG(s) (((s) >> 8) & 0xff)
#define NSIG 65
#endif

// ---- structs ----
#ifdef LX_IMPL   // macros of the Windows headers
#undef s_addr
#undef s6_addr
#undef s6_words
#endif
struct lx_stat {
    uint64_t st_dev, st_ino, st_nlink;
    uint32_t st_mode, st_uid, st_gid, pad0;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_blksize, st_blocks;
    struct timespec st_atim, st_mtim, st_ctim;
};
struct lx_statx_timestamp { int64_t tv_sec; uint32_t tv_nsec; int32_t pad; };
struct lx_statx { uint32_t stx_mask, stx_blksize; uint64_t stx_attributes; struct lx_statx_timestamp stx_atime, stx_btime, stx_ctime, stx_mtime; };
struct lx_statvfs { uint64_t f_bsize, f_frsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail, f_fsid, f_flag, f_namemax; };
struct lx_statfs { int64_t f_type, f_bsize; uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree; struct { int val[2]; } f_fsid; int64_t f_namelen, f_frsize, f_flags; };
struct lx_dirent { uint64_t d_ino; int64_t d_off; uint16_t d_reclen; uint8_t d_type; char d_name[768]; };   // 255 UTF-16 units
struct lx_DIR;
struct lx_flock { short l_type, l_whence; int64_t l_start, l_len; int l_pid; };
struct lx_iovec { void* iov_base; size_t iov_len; };
struct lx_pollfd { int fd; short events, revents; };
union lx_epoll_data { void* ptr; int fd; uint32_t u32; uint64_t u64; };
struct __attribute__((packed)) lx_epoll_event { uint32_t events; union lx_epoll_data data; };
struct lx_inotify_event { int wd; uint32_t mask, cookie, len; char name[]; };
struct lx_sockaddr { uint16_t sa_family; char sa_data[14]; };
struct lx_sockaddr_storage { uint16_t ss_family; char pad[118]; uint64_t align; };
struct lx_sockaddr_un { uint16_t sun_family; char sun_path[108]; };
struct lx_in_addr { uint32_t s_addr; };
struct lx_in6_addr { union { uint8_t s6_addr[16]; uint16_t s6_addr16[8]; uint32_t s6_addr32[4]; }; };
struct lx_sockaddr_in { uint16_t sin_family, sin_port; struct lx_in_addr sin_addr; uint8_t sin_zero[8]; };
struct lx_sockaddr_in6 { uint16_t sin6_family, sin6_port; uint32_t sin6_flowinfo; struct lx_in6_addr sin6_addr; uint32_t sin6_scope_id; };
struct lx_ip_mreq { struct lx_in_addr imr_multiaddr, imr_interface; };
struct lx_ipv6_mreq { struct lx_in6_addr ipv6mr_multiaddr; unsigned ipv6mr_interface; };
struct lx_in_pktinfo { int ipi_ifindex; struct lx_in_addr ipi_spec_dst, ipi_addr; };
struct lx_in6_pktinfo { struct lx_in6_addr ipi6_addr; unsigned ipi6_ifindex; };
struct lx_sockaddr_nl { uint16_t nl_family, nl_pad; uint32_t nl_pid, nl_groups; };
struct lx_linger { int l_onoff, l_linger; };
struct lx_msghdr { void* msg_name; uint32_t msg_namelen; struct lx_iovec* msg_iov; size_t msg_iovlen; void* msg_control; size_t msg_controllen; int msg_flags; };
struct lx_cmsghdr { size_t cmsg_len; int cmsg_level, cmsg_type; };
struct lx_ucred { int pid; uint32_t uid, gid; };
struct lx_tcp_info { uint8_t tcpi_state, tcpi_options, tcpi_snd_wscale, tcpi_rcv_wscale, pad[4]; uint32_t tcpi_rto, tcpi_rcv_mss, tcpi_unacked, tcpi_rtt, tcpi_rttvar, tcpi_snd_cwnd, tcpi_snd_mss, tcpi_total_retrans, tcpi_rcv_space; };
struct lx_sock_filter { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct lx_sock_fprog { unsigned short len; struct lx_sock_filter* filter; };
struct lx_ifaddrs { struct lx_ifaddrs* ifa_next; char* ifa_name; unsigned ifa_flags; struct lx_sockaddr *ifa_addr, *ifa_netmask, *ifa_broadaddr; void* ifa_data; };
struct lx_winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
struct lx_termios { unsigned c_iflag, c_oflag, c_cflag, c_lflag; unsigned char c_line, c_cc[32]; unsigned c_ispeed, c_ospeed; };
struct lx_rlimit { uint64_t rlim_cur, rlim_max; };
struct lx_rusage { struct timeval ru_utime, ru_stime; int64_t ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt, ru_nswap, ru_inblock, ru_oublock, ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw; };
struct lx_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65]; };
struct lx_dl_info { const char* dli_fname; void* dli_fbase; const char* dli_sname; void* dli_saddr; };
struct lx_utimbuf { time_t actime, modtime; };
typedef uint64_t lx_sigset_t;
struct lx_siginfo { int si_signo, si_errno, si_code; void* si_addr; int si_pid, si_status; };
struct lx_sigaction { union { void (*sa_handler)(int); void (*sa_sigaction)(int, struct lx_siginfo*, void*); }; lx_sigset_t sa_mask; int sa_flags; };

#ifndef LX_IMPL
#define stat lx_stat
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec
#define statx lx_statx
#define statvfs lx_statvfs
#define statfs lx_statfs
#define dirent lx_dirent
#define flock lx_flock
typedef struct lx_DIR DIR;
#define iovec lx_iovec
#define pollfd lx_pollfd
#define epoll_event lx_epoll_event
typedef union lx_epoll_data epoll_data_t;
#define inotify_event lx_inotify_event
#define sockaddr lx_sockaddr
#define sockaddr_storage lx_sockaddr_storage
#define sockaddr_un lx_sockaddr_un
#define in_addr lx_in_addr
#define in6_addr lx_in6_addr
#define sockaddr_in lx_sockaddr_in
#define sockaddr_in6 lx_sockaddr_in6
#define ip_mreq lx_ip_mreq
#define ipv6_mreq lx_ipv6_mreq
#define in_pktinfo lx_in_pktinfo
#define in6_pktinfo lx_in6_pktinfo
#define sockaddr_nl lx_sockaddr_nl
#define linger lx_linger
#define msghdr lx_msghdr
#define cmsghdr lx_cmsghdr
#define ucred lx_ucred
#define tcp_info lx_tcp_info
#define sock_filter lx_sock_filter
#define sock_fprog lx_sock_fprog
#define ifaddrs lx_ifaddrs
#define winsize lx_winsize
#define termios lx_termios
#define rlimit lx_rlimit
#define rusage lx_rusage
#define utsname lx_utsname
typedef struct lx_dl_info Dl_info;
#define utimbuf lx_utimbuf
typedef lx_sigset_t sigset_t;
typedef struct lx_siginfo siginfo_t;
#define sigaction lx_sigaction
#define CMSG_ALIGN(n) (((n) + 7) & ~(size_t)7)
#define CMSG_LEN(n) (CMSG_ALIGN(sizeof(struct lx_cmsghdr)) + (n))
#define CMSG_SPACE(n) (CMSG_ALIGN(sizeof(struct lx_cmsghdr)) + CMSG_ALIGN(n))
#define CMSG_DATA(c) ((unsigned char*)((struct lx_cmsghdr*)(c) + 1))
#define CMSG_FIRSTHDR(m) ((m)->msg_controllen >= sizeof(struct lx_cmsghdr) ? (struct lx_cmsghdr*)(m)->msg_control : (struct lx_cmsghdr*)0)
#define CMSG_NXTHDR(m, c) lx_cmsg_next(m, c)
static inline struct lx_cmsghdr* lx_cmsg_next(const struct lx_msghdr* m, struct lx_cmsghdr* c) {
    char* end = (char*)m->msg_control + m->msg_controllen;
    char* n = (char*)c + CMSG_ALIGN(c->cmsg_len);
    if (c->cmsg_len < sizeof *c || n + sizeof *c > end || n + CMSG_ALIGN(((struct lx_cmsghdr*)n)->cmsg_len) > end + 7) return 0;
    return (struct lx_cmsghdr*)n;
}
#undef major
#undef minor
#undef makedev
static inline unsigned major(uint64_t d) { return (unsigned)(d >> 8) & 0xfff; }
static inline unsigned minor(uint64_t d) { return (unsigned)(d & 0xff) | ((unsigned)(d >> 12) & 0xfff00); }
static inline uint64_t makedev(unsigned a, unsigned b) { return ((uint64_t)(a & 0xfff) << 8) | (b & 0xff) | ((uint64_t)(b & 0xfff00) << 12); }
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---- descriptors ----
LXFN(int, open, (const char* path, int flags, ...));
LXFN(int, openat, (int dir, const char* path, int flags, ...));
LXFN(int, creat, (const char* path, uint32_t mode));
LXFN(int, close, (int fd));
LXFN(ssize_t, read, (int fd, void* b, size_t n));
LXFN(ssize_t, write, (int fd, const void* b, size_t n));
LXFN(ssize_t, pread, (int fd, void* b, size_t n, lx_off_t off));
LXFN(ssize_t, pwrite, (int fd, const void* b, size_t n, lx_off_t off));
LXFN(ssize_t, readv, (int fd, const struct lx_iovec* v, int n));
LXFN(ssize_t, writev, (int fd, const struct lx_iovec* v, int n));
LXFN(ssize_t, preadv, (int fd, const struct lx_iovec* v, int n, lx_off_t off));
LXFN(ssize_t, pwritev, (int fd, const struct lx_iovec* v, int n, lx_off_t off));
LXFN(lx_off_t, lseek, (int fd, lx_off_t off, int whence));
LXFN(int, dup, (int fd));
LXFN(int, dup2, (int from, int to));
LXFN(int, dup3, (int from, int to, int flags));
LXFN(int, pipe, (int fd[2]));
LXFN(int, pipe2, (int fd[2], int flags));
LXFN(int, fcntl, (int fd, int cmd, ...));
LXFN(int, ioctl, (int fd, unsigned long req, ...));
LXFN(int, fsync, (int fd));
LXFN(int, fdatasync, (int fd));
LXFN(void, sync, (void));
LXFN(int, ftruncate, (int fd, lx_off_t len));
LXFN(int, fallocate, (int fd, int mode, lx_off_t off, lx_off_t len));
LXFN(int, posix_fallocate, (int fd, lx_off_t off, lx_off_t len));
LXFN(int, posix_fadvise, (int fd, lx_off_t off, lx_off_t len, int advice));
LXFN(ssize_t, sendfile, (int out, int in, lx_off_t* off, size_t n));
LXFN(ssize_t, copy_file_range, (int in, lx_off_t* ioff, int out, lx_off_t* ooff, size_t n, unsigned flags));
LXFN(int, isatty, (int fd));
LXFN(int, memfd_create, (const char* name, unsigned flags));
// ---- files by name ----
int lx_flock(int fd, int op);
int lx_stat(const char* path, struct lx_stat* st);
int lx_statx(int dir, const char* path, int flags, unsigned mask, struct lx_statx* st);
int lx_statvfs(const char* path, struct lx_statvfs* st);
int lx_statfs(const char* path, struct lx_statfs* st);
LXFN(int, lstat, (const char* path, struct lx_stat* st));
LXFN(int, fstat, (int fd, struct lx_stat* st));
LXFN(int, fstatat, (int dir, const char* path, struct lx_stat* st, int flags));
LXFN(int, fstatvfs, (int fd, struct lx_statvfs* st));
LXFN(int, fstatfs, (int fd, struct lx_statfs* st));
LXFN(int, chmod, (const char* path, uint32_t mode));
LXFN(int, fchmod, (int fd, uint32_t mode));
LXFN(int, fchmodat, (int dir, const char* path, uint32_t mode, int flags));
LXFN(int, chown, (const char* path, uint32_t uid, uint32_t gid));
LXFN(int, lchown, (const char* path, uint32_t uid, uint32_t gid));
LXFN(int, fchown, (int fd, uint32_t uid, uint32_t gid));
LXFN(int, fchownat, (int dir, const char* path, uint32_t uid, uint32_t gid, int flags));
LXFN(int, mkdir, (const char* path, uint32_t mode));
LXFN(int, mkdirat, (int dir, const char* path, uint32_t mode));
LXFN(int, mkfifo, (const char* path, uint32_t mode));
LXFN(int, mknod, (const char* path, uint32_t mode, uint64_t dev));
LXFN(int, rmdir, (const char* path));
LXFN(int, unlink, (const char* path));
LXFN(int, unlinkat, (int dir, const char* path, int flags));
LXFN(int, link, (const char* from, const char* to));
LXFN(int, linkat, (int fd, const char* from, int td, const char* to, int flags));
LXFN(int, symlink, (const char* target, const char* path));
LXFN(int, symlinkat, (const char* target, int dir, const char* path));
LXFN(ssize_t, readlink, (const char* path, char* out, size_t n));
LXFN(ssize_t, readlinkat, (int dir, const char* path, char* out, size_t n));
LXFN(int, renameat, (int fd, const char* from, int td, const char* to));
LXFN(int, renameat2, (int fd, const char* from, int td, const char* to, unsigned flags));
LXFN(int, truncate, (const char* path, lx_off_t len));
LXFN(int, access, (const char* path, int mode));
LXFN(int, faccessat, (int dir, const char* path, int mode, int flags));
LXFN(int, utimensat, (int dir, const char* path, const struct timespec ts[2], int flags));
LXFN(int, futimens, (int fd, const struct timespec ts[2]));
LXFN(int, utimes, (const char* path, const struct timeval tv[2]));
LXFN(int, lutimes, (const char* path, const struct timeval tv[2]));
LXFN(int, futimes, (int fd, const struct timeval tv[2]));
LXFN(int, utime, (const char* path, const struct lx_utimbuf* t));
LXFN(uint32_t, umask, (uint32_t m));
LXFN(char*, realpath, (const char* path, char* out));
LXFN(char*, getcwd, (char* out, size_t n));
LXFN(int, chdir, (const char* path));
LXFN(int, mkstemp, (char* tmpl));
LXFN(int, mkostemp, (char* tmpl, int flags));
LXFN(char*, mkdtemp, (char* tmpl));
LXFN(struct lx_DIR*, opendir, (const char* path));
LXFN(struct lx_DIR*, fdopendir, (int fd));
LXFN(struct lx_dirent*, readdir, (struct lx_DIR* d));
LXFN(int, closedir, (struct lx_DIR* d));
LXFN(void, rewinddir, (struct lx_DIR* d));
LXFN(int, dirfd, (struct lx_DIR* d));
LXFN(ssize_t, getxattr, (const char* p, const char* name, void* v, size_t n));
LXFN(ssize_t, lgetxattr, (const char* p, const char* name, void* v, size_t n));
LXFN(ssize_t, fgetxattr, (int fd, const char* name, void* v, size_t n));
LXFN(int, setxattr, (const char* p, const char* name, const void* v, size_t n, int fl));
LXFN(int, lsetxattr, (const char* p, const char* name, const void* v, size_t n, int fl));
LXFN(int, fsetxattr, (int fd, const char* name, const void* v, size_t n, int fl));
LXFN(ssize_t, listxattr, (const char* p, char* l, size_t n));
LXFN(ssize_t, llistxattr, (const char* p, char* l, size_t n));
LXFN(ssize_t, flistxattr, (int fd, char* l, size_t n));
LXFN(int, removexattr, (const char* p, const char* name));
LXFN(int, lremovexattr, (const char* p, const char* name));
LXFN(int, fremovexattr, (int fd, const char* name));
// The Windows name ("C:\...", UTF-8) of a path of this layer, links followed: for DLLs that open files themselves.
int lx_native_path(const char* path, char* out, size_t n);
// ---- memory ----
LXFN(void*, mmap, (void* at, size_t n, int prot, int flags, int fd, lx_off_t off));
LXFN(int, munmap, (void* p, size_t n));
LXFN(int, mprotect, (void* p, size_t n, int prot));
LXFN(int, madvise, (void* p, size_t n, int advice));
LXFN(int, msync, (void* p, size_t n, int flags));
LXFN(int, mincore, (void* p, size_t n, unsigned char* vec));
LXFN(int, mlock, (const void* p, size_t n));
LXFN(int, munlock, (const void* p, size_t n));
// ---- waiting ----
LXFN(int, poll, (struct lx_pollfd* p, unsigned long n, int ms));
LXFN(int, epoll_create1, (int flags));
LXFN(int, epoll_ctl, (int ep, int op, int fd, struct lx_epoll_event* ev));
LXFN(int, epoll_wait, (int ep, struct lx_epoll_event* ev, int n, int ms));
LXFN(int, epoll_pwait, (int ep, struct lx_epoll_event* ev, int n, int ms, const lx_sigset_t* mask));
LXFN(int, eventfd, (unsigned v, int flags));
LXFN(int, timerfd_create, (int clock, int flags));
LXFN(int, timerfd_settime, (int fd, int flags, const struct itimerspec* v, struct itimerspec* old));
LXFN(int, timerfd_gettime, (int fd, struct itimerspec* v));
LXFN(int, inotify_init1, (int flags));
LXFN(int, inotify_add_watch, (int fd, const char* path, uint32_t mask));
LXFN(int, inotify_rm_watch, (int fd, int wd));
// ---- sockets ----
LXFN(int, socket, (int dom, int type, int proto));
LXFN(int, socketpair, (int dom, int type, int proto, int sv[2]));
LXFN(int, bind, (int fd, const struct lx_sockaddr* a, uint32_t l));
LXFN(int, connect, (int fd, const struct lx_sockaddr* a, uint32_t l));
LXFN(int, listen, (int fd, int backlog));
LXFN(int, accept, (int fd, struct lx_sockaddr* a, uint32_t* l));
LXFN(int, accept4, (int fd, struct lx_sockaddr* a, uint32_t* l, int flags));
LXFN(int, shutdown, (int fd, int how));
LXFN(int, setsockopt, (int fd, int lvl, int name, const void* v, uint32_t l));
LXFN(int, getsockopt, (int fd, int lvl, int name, void* v, uint32_t* l));
LXFN(int, getpeername, (int fd, struct lx_sockaddr* a, uint32_t* l));
LXFN(int, getsockname, (int fd, struct lx_sockaddr* a, uint32_t* l));
LXFN(ssize_t, send, (int fd, const void* b, size_t n, int fl));
LXFN(ssize_t, recv, (int fd, void* b, size_t n, int fl));
LXFN(ssize_t, sendto, (int fd, const void* b, size_t n, int fl, const struct lx_sockaddr* a, uint32_t l));
LXFN(ssize_t, recvfrom, (int fd, void* b, size_t n, int fl, struct lx_sockaddr* a, uint32_t* l));
LXFN(ssize_t, sendmsg, (int fd, const struct lx_msghdr* m, int fl));
LXFN(ssize_t, recvmsg, (int fd, struct lx_msghdr* m, int fl));
LXFN(uint16_t, htons, (uint16_t v));
LXFN(uint16_t, ntohs, (uint16_t v));
LXFN(uint32_t, htonl, (uint32_t v));
LXFN(uint32_t, ntohl, (uint32_t v));
LXFN(int, inet_pton, (int af, const char* s, void* out));
LXFN(const char*, inet_ntop, (int af, const void* a, char* out, uint32_t n));
LXFN(uint32_t, inet_addr, (const char* s));
LXFN(unsigned, if_nametoindex, (const char* name));
LXFN(char*, if_indextoname, (unsigned ix, char* name));
LXFN(int, getifaddrs, (struct lx_ifaddrs** out));
LXFN(void, freeifaddrs, (struct lx_ifaddrs* p));
// ---- threads, signals, processes ----
int lx_sigaction(int sig, const struct lx_sigaction* sa, struct lx_sigaction* old);
LXFN(int, kill, (int pid, int sig));
int lx_pthread_kill(uintptr_t th, int sig);
int lx_thread_times(uintptr_t th, uint64_t* user_us, uint64_t* sys_us);   // CPU time of a live thread
int lx_pthread_sigmask(int how, const lx_sigset_t* set, lx_sigset_t* old);
LXFN(int, gettid, (void));
LXFN(int, getpid, (void));
LXFN(int, getppid, (void));
LXFN(uint32_t, getuid, (void));
LXFN(uint32_t, geteuid, (void));
LXFN(uint32_t, getgid, (void));
LXFN(uint32_t, getegid, (void));
LXFN(int, setpgid, (int pid, int pg));
LXFN(int, setsid, (void));
LXFN(int, setpriority, (int which, uint32_t who, int prio));
LXFN(int, getpriority, (int which, uint32_t who));
LXFN(int, prctl, (int op, ...));
LXFN(int, waitpid, (int pid, int* st, int flags));
LXFN(int, execv, (const char* path, char* const argv[]));
LXFN(int, getrlimit, (int what, struct lx_rlimit* r));
LXFN(int, setrlimit, (int what, const struct lx_rlimit* r));
LXFN(int, getrusage, (int who, struct lx_rusage* r));
LXFN(int, uname, (struct lx_utsname* u));
LXFN(int, gethostname, (char* out, size_t n));
LXFN(int64_t, sysconf, (int name));
LXFN(int, getpagesize, (void));
LXFN(int, usleep, (unsigned us));
LXFN(unsigned, sleep, (unsigned s));
LXFN(int, tcgetattr, (int fd, struct lx_termios* t));
LXFN(int, tcsetattr, (int fd, int when, const struct lx_termios* t));
LXFN(int, openpty, (int* m, int* s, char* name, const struct lx_termios* t, const struct lx_winsize* w));
LXFN(void*, dlopen, (const char* name, int flags));
LXFN(void*, dlsym, (void* h, const char* name));
LXFN(int, dlclose, (void* h));
LXFN(char*, dlerror, (void));
LXFN(int, dladdr, (const void* p, struct lx_dl_info* out));
LXFN(int, getentropy, (void* b, size_t n));
LXFN(ssize_t, getrandom, (void* b, size_t n, unsigned fl));
LXFN(int, setenv, (const char* k, const char* v, int over));
LXFN(int, unsetenv, (const char* k));
LXFN(void*, memmem, (const void* h, size_t hn, const void* n, size_t nn));
LXFN(char*, strcasestr, (const char* h, const char* n));
LXFN(char*, strsep, (char** s, const char* delim));
LXFN(char*, strndup, (const char* s, size_t n));
LXFN(time_t, timegm, (struct tm* t));
LXFN(size_t, strlcpy, (char* to, const char* from, size_t n));
LXFN(size_t, strlcat, (char* to, const char* from, size_t n));
LXFN(void, arc4random_buf, (void* b, size_t n));
LXFN(uint32_t, arc4random, (void));
LXFN(uint32_t, arc4random_uniform, (uint32_t n));
LXFN(int64_t, syscall, (int nr, ...));   // SYS_gettid and SYS_renameat2 only
size_t lx_heap_bytes(void);
#ifndef __cplusplus
struct _iobuf;
#endif
#ifdef __cplusplus
}
#endif

#ifndef LX_IMPL
#define SYS_gettid 186
#define SYS_renameat2 316
#define NETLINK_ROUTE 0   // socket(AF_NETLINK) fails here: the core then re-reads network settings at queries
#define RTMGRP_LINK 1
#define RTMGRP_IPV4_IFADDR 0x10
#define RTMGRP_IPV4_ROUTE 0x40
typedef void* locale_t;   // the program never leaves the "C" locale
#define LC_ALL_MASK 0
#define newlocale(mask, name, base) ((locale_t)0)
#define uselocale(l) ((locale_t)0)
#define environ _environ
#define sigemptyset(s) (*(s) = 0, 0)
#define sigfillset(s) (*(s) = ~0ull, 0)
#define sigaddset(s, n) (*(s) |= 1ull << ((n) - 1), 0)
#define sigdelset(s, n) (*(s) &= ~(1ull << ((n) - 1)), 0)
#define sigismember(s, n) ((int)(*(s) >> ((n) - 1) & 1))
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define MAXPATHLEN 4096
#define IOV_MAX 1024
#define NAME_MAX 255
#define IN6_IS_ADDR_UNSPECIFIED(a) ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == 0 && (a)->s6_addr32[3] == 0)
#define IN6_IS_ADDR_LOOPBACK(a) ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == 0 && (a)->s6_addr32[3] == 0x01000000u)
#define IN6_IS_ADDR_V4MAPPED(a) ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == 0xffff0000u)
#define IN6_IS_ADDR_LINKLOCAL(a) ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0x80)
#define IN6_IS_ADDR_MULTICAST(a) ((a)->s6_addr[0] == 0xff)
#define IN_MULTICAST(a) (((uint32_t)(a) & 0xf0000000u) == 0xe0000000u)
#define IN6ADDR_ANY_INIT {{{0}}}
#define IN6ADDR_LOOPBACK_INIT {{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}}
static const struct lx_in6_addr in6addr_any __attribute__((unused)) = IN6ADDR_ANY_INIT;
static const struct lx_in6_addr in6addr_loopback __attribute__((unused)) = IN6ADDR_LOOPBACK_INIT;
#define timersub(a, b, r) do { (r)->tv_sec = (a)->tv_sec - (b)->tv_sec; (r)->tv_usec = (a)->tv_usec - (b)->tv_usec; if ((r)->tv_usec < 0) { (r)->tv_sec--; (r)->tv_usec += 1000000; } } while (0)
#ifndef timeradd
#define timeradd(a, b, r) do { (r)->tv_sec = (a)->tv_sec + (b)->tv_sec; (r)->tv_usec = (a)->tv_usec + (b)->tv_usec; if ((r)->tv_usec >= 1000000) { (r)->tv_sec++; (r)->tv_usec -= 1000000; } } while (0)
#endif
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW CLOCK_MONOTONIC
#define CLOCK_BOOTTIME CLOCK_MONOTONIC
#define CLOCK_MONOTONIC_COARSE CLOCK_MONOTONIC
#endif
#endif

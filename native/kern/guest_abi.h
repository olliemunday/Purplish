// Guest (Darwin / iOS) ABI: every number and layout the kernel layer compares with, or passes
// through from, guest code. Never take a guest-facing value from a host macro: use these.
// Names are the Darwin ones plus a trailing underscore, so they never collide with host macros.
// On Apple, kern/guest_abi_check.h proves them against the SDK with static_assert.
// Owner: T03, then the lead. Header only, thread safe, no errors.
#pragma once
#include <cstdint>

namespace kern::gabi {

// open flags
constexpr int O_RDONLY_ = 0, O_WRONLY_ = 1, O_RDWR_ = 2, O_ACCMODE_ = 3, O_NONBLOCK_ = 4, O_APPEND_ = 8;
constexpr int O_SHLOCK_ = 0x10, O_EXLOCK_ = 0x20, O_ASYNC_ = 0x40, O_SYNC_ = 0x80, O_NOFOLLOW_ = 0x100;
constexpr int O_CREAT_ = 0x200, O_TRUNC_ = 0x400, O_EXCL_ = 0x800, O_EVTONLY_ = 0x8000, O_NOCTTY_ = 0x20000;
constexpr int O_DIRECTORY_ = 0x100000, O_SYMLINK_ = 0x200000, O_DSYNC_ = 0x400000, O_CLOEXEC_ = 0x1000000;

// *at() flags
constexpr int AT_FDCWD_ = -2, AT_EACCESS_ = 0x10, AT_SYMLINK_NOFOLLOW_ = 0x20, AT_SYMLINK_FOLLOW_ = 0x40;
constexpr int AT_REMOVEDIR_ = 0x80;

// fcntl commands
constexpr int F_DUPFD_ = 0, F_GETFD_ = 1, F_SETFD_ = 2, F_GETFL_ = 3, F_SETFL_ = 4, F_GETOWN_ = 5, F_SETOWN_ = 6;
constexpr int F_GETLK_ = 7, F_SETLK_ = 8, F_SETLKW_ = 9, F_SETLKWTIMEOUT_ = 10, F_FLUSH_DATA_ = 0x28;
constexpr int F_CHKCLEAN_ = 0x29, F_PREALLOCATE_ = 0x2a, F_SETSIZE_ = 0x2b, F_RDADVISE_ = 0x2c, F_RDAHEAD_ = 0x2d;
constexpr int F_NOCACHE_ = 0x30, F_LOG2PHYS_ = 0x31, F_GETPATH_ = 0x32, F_FULLFSYNC_ = 0x33, F_PATHPKG_CHECK_ = 0x34;
constexpr int F_FREEZE_FS_ = 0x35, F_THAW_FS_ = 0x36, F_GLOBAL_NOCACHE_ = 0x37, F_ADDSIGS_ = 0x3b;
constexpr int F_MARKDEPENDENCY_ = 0x3c, F_ADDFILESIGS_ = 0x3d, F_NODIRECT_ = 0x3e, F_GETPROTECTIONCLASS_ = 0x3f;
constexpr int F_SETPROTECTIONCLASS_ = 0x40, F_LOG2PHYS_EXT_ = 0x41, F_GETLKPID_ = 0x42, F_DUPFD_CLOEXEC_ = 0x43;
constexpr int F_SETNOSIGPIPE_ = 0x49, F_GETNOSIGPIPE_ = 0x4a, F_SINGLE_WRITER_ = 0x4c, F_GETPROTECTIONLEVEL_ = 0x4d;
constexpr int F_BARRIERFSYNC_ = 0x55, F_ADDFILESIGS_RETURN_ = 0x61, F_OFD_SETLK_ = 0x5a, F_OFD_SETLKW_ = 0x5b;
constexpr int F_OFD_GETLK_ = 0x5c, F_OFD_SETLKWTIMEOUT_ = 0x5d, F_OFD_GETLKPID_ = 0x5e, F_SETCONFINED_ = 0x5f;
constexpr int F_GETCONFINED_ = 0x60, F_RDLCK_ = 1, F_UNLCK_ = 2, F_WRLCK_ = 3, FD_CLOEXEC_ = 1;

// flock() and access()
constexpr int LOCK_SH_ = 1, LOCK_EX_ = 2, LOCK_NB_ = 4, LOCK_UN_ = 8, F_OK_ = 0, R_OK_ = 4, W_OK_ = 2, X_OK_ = 1;

// lseek whence (SEEK_HOLE/DATA are swapped on Linux)
constexpr int SEEK_SET_ = 0, SEEK_CUR_ = 1, SEEK_END_ = 2, SEEK_HOLE_ = 3, SEEK_DATA_ = 4;

// file flags and xattr options
constexpr uint32_t UF_NODUMP_ = 0x1, UF_IMMUTABLE_ = 0x2, UF_APPEND_ = 0x4, UF_OPAQUE_ = 0x8, UF_COMPRESSED_ = 0x20;
constexpr uint32_t UF_HIDDEN_ = 0x8000, SF_ARCHIVED_ = 0x10000, SF_IMMUTABLE_ = 0x20000, SF_APPEND_ = 0x40000;
constexpr int XATTR_NOFOLLOW_ = 1, XATTR_CREATE_ = 2, XATTR_REPLACE_ = 4, XATTR_NOSECURITY_ = 8;
constexpr int XATTR_NODEFAULT_ = 0x10, XATTR_SHOWCOMPRESSION_ = 0x20, XATTR_MAXNAMELEN_ = 0x7f;

// statfs mount flags
constexpr int MNT_RDONLY_ = 1, MNT_SYNCHRONOUS_ = 2, MNT_NOEXEC_ = 4, MNT_NOSUID_ = 8, MNT_NODEV_ = 0x10;
constexpr int MNT_UNION_ = 0x20, MNT_ASYNC_ = 0x40, MNT_LOCAL_ = 0x1000, MNT_QUOTA_ = 0x2000, MNT_ROOTFS_ = 0x4000;
constexpr int MNT_DONTBROWSE_ = 0x100000, MNT_JOURNALED_ = 0x800000, MNT_NOUSERXATTR_ = 0x1000000;
constexpr int MNT_MULTILABEL_ = 0x4000000, MNT_NOATIME_ = 0x10000000, MNT_WAIT_ = 1, MNT_NOWAIT_ = 2;

// socket families and types
constexpr int AF_UNSPEC_ = 0, AF_UNIX_ = 1, AF_LOCAL_ = 1, AF_INET_ = 2, AF_ROUTE_ = 0x11, AF_LINK_ = 0x12;
constexpr int AF_NDRV_ = 0x1b, AF_INET6_ = 0x1e, AF_SYSTEM_ = 0x20, PF_UNSPEC_ = 0, PF_LOCAL_ = 1, PF_INET_ = 2;
constexpr int PF_ROUTE_ = 0x11, PF_NDRV_ = 0x1b, PF_INET6_ = 0x1e, PF_SYSTEM_ = 0x20, SOCK_STREAM_ = 1;
constexpr int SOCK_DGRAM_ = 2, SOCK_RAW_ = 3, SOCK_RDM_ = 4, SOCK_SEQPACKET_ = 5, SOCK_MAXADDRLEN_ = 0xff;
constexpr int SHUT_RD_ = 0, SHUT_WR_ = 1, SHUT_RDWR_ = 2, SOMAXCONN_ = 0x80, AF_SYS_CONTROL_ = 2;
constexpr int SYSPROTO_EVENT_ = 1, SYSPROTO_CONTROL_ = 2;

// socket levels and options
constexpr int SOL_SOCKET_ = 0xffff, SOL_LOCAL_ = 0, SO_DEBUG_ = 1, SO_ACCEPTCONN_ = 2, SO_REUSEADDR_ = 4;
constexpr int SO_KEEPALIVE_ = 8, SO_DONTROUTE_ = 0x10, SO_BROADCAST_ = 0x20, SO_USELOOPBACK_ = 0x40;
constexpr int SO_LINGER_ = 0x80, SO_OOBINLINE_ = 0x100, SO_REUSEPORT_ = 0x200, SO_TIMESTAMP_ = 0x400;
constexpr int SO_TIMESTAMP_MONOTONIC_ = 0x800, SO_DONTTRUNC_ = 0x2000, SO_WANTMORE_ = 0x4000;
constexpr int SO_NOWAKEFROMSLEEP_ = 0x10000;
constexpr int SO_WANTOOBFLAG_ = 0x8000, SO_SNDBUF_ = 0x1001, SO_RCVBUF_ = 0x1002, SO_SNDLOWAT_ = 0x1003;
constexpr int SO_RCVLOWAT_ = 0x1004, SO_SNDTIMEO_ = 0x1005, SO_RCVTIMEO_ = 0x1006, SO_ERROR_ = 0x1007;
constexpr int SO_TYPE_ = 0x1008, SO_LABEL_ = 0x1010, SO_PEERLABEL_ = 0x1011, SO_NREAD_ = 0x1020, SO_NKE_ = 0x1021;
constexpr int SO_NOSIGPIPE_ = 0x1022, SO_NOADDRERR_ = 0x1023, SO_NWRITE_ = 0x1024, SO_REUSESHAREUID_ = 0x1025;
constexpr int SO_NOTIFYCONFLICT_ = 0x1026, SO_UPCALLCLOSEWAIT_ = 0x1027, SO_LINGER_SEC_ = 0x1080;
constexpr int SO_RANDOMPORT_ = 0x1082, SO_NP_EXTENSIONS_ = 0x1083, SO_NUMRCVPKT_ = 0x1112;
constexpr int SO_NET_SERVICE_TYPE_ = 0x1116, SO_ISDEFUNCT_ = 0x1101, SO_DELEGATED_ = 0x1107;
constexpr int SO_DELEGATED_UUID_ = 0x1108, SO_NECP_ATTRIBUTES_ = 0x1109, LOCAL_PEERCRED_ = 1, LOCAL_PEERPID_ = 2;
constexpr int SO_TRAFFIC_CLASS_ = 0x1086;   // also a control message type
constexpr int LOCAL_PEEREPID_ = 3, LOCAL_PEERUUID_ = 4, LOCAL_PEEREUUID_ = 5;

// send/recv flags
constexpr int MSG_OOB_ = 1, MSG_PEEK_ = 2, MSG_DONTROUTE_ = 4, MSG_EOR_ = 8, MSG_TRUNC_ = 0x10, MSG_CTRUNC_ = 0x20;
constexpr int MSG_WAITALL_ = 0x40, MSG_DONTWAIT_ = 0x80, MSG_EOF_ = 0x100, MSG_WAITSTREAM_ = 0x200;
constexpr int MSG_FLUSH_ = 0x400, MSG_HOLD_ = 0x800, MSG_SEND_ = 0x1000, MSG_HAVEMORE_ = 0x2000;
constexpr int MSG_RCVMORE_ = 0x4000, MSG_NEEDSA_ = 0x10000, MSG_NOSIGNAL_ = 0x80000;

// control messages
constexpr int SCM_RIGHTS_ = 1, SCM_TIMESTAMP_ = 2, SCM_CREDS_ = 3, SCM_TIMESTAMP_MONOTONIC_ = 4;

// IP, IPv6 and TCP
constexpr int IPPROTO_IP_ = 0, IPPROTO_ICMP_ = 1, IPPROTO_IGMP_ = 2, IPPROTO_TCP_ = 6, IPPROTO_UDP_ = 0x11;
constexpr int IPPROTO_IPV6_ = 0x29, IPPROTO_ICMPV6_ = 0x3a, IPPROTO_RAW_ = 0xff, IP_OPTIONS_ = 1, IP_HDRINCL_ = 2;
constexpr int IP_TOS_ = 3, IP_TTL_ = 4, IP_RECVOPTS_ = 5, IP_RECVDSTADDR_ = 7, IP_MULTICAST_IF_ = 9;
constexpr int IP_MULTICAST_TTL_ = 10, IP_MULTICAST_LOOP_ = 11, IP_ADD_MEMBERSHIP_ = 12, IP_DROP_MEMBERSHIP_ = 13;
constexpr int IP_PORTRANGE_ = 0x13, IP_RECVIF_ = 0x14, IP_RECVTTL_ = 0x18, IP_BOUND_IF_ = 0x19, IP_PKTINFO_ = 0x1a;
constexpr int IP_RECVPKTINFO_ = 0x1a, IPV6_UNICAST_HOPS_ = 4, IPV6_MULTICAST_IF_ = 9, IPV6_MULTICAST_HOPS_ = 10;
constexpr int IPV6_MULTICAST_LOOP_ = 11, IPV6_JOIN_GROUP_ = 12, IPV6_LEAVE_GROUP_ = 13, IPV6_V6ONLY_ = 0x1b;
constexpr int IPV6_BOUND_IF_ = 0x7d, IPV6_TCLASS_ = 0x24, IPV6_RECVTCLASS_ = 0x23, IPV6_PKTINFO_ = 0x2e;
constexpr int IPV6_RECVPKTINFO_ = 0x3d, IPV6_HOPLIMIT_ = 0x2f, IPV6_RECVHOPLIMIT_ = 0x25, TCP_NODELAY_ = 1;
// RFC 2292 forms: what a binary built without __APPLE_USE_RFC_3542 uses
constexpr int IPV6_2292PKTINFO_ = 19, IPV6_2292HOPLIMIT_ = 20;
constexpr int TCP_MAXSEG_ = 2, TCP_NOPUSH_ = 4, TCP_NOOPT_ = 8, TCP_KEEPALIVE_ = 0x10, TCP_CONNECTIONTIMEOUT_ = 0x20;
constexpr int TCP_INFO_ = 0x200, TCP_KEEPINTVL_ = 0x101, TCP_KEEPCNT_ = 0x102, TCP_FASTOPEN_ = 0x105;

// kqueue filters
constexpr int EVFILT_READ_ = -1, EVFILT_WRITE_ = -2, EVFILT_AIO_ = -3, EVFILT_VNODE_ = -4, EVFILT_PROC_ = -5;
constexpr int EVFILT_SIGNAL_ = -6, EVFILT_TIMER_ = -7, EVFILT_MACHPORT_ = -8, EVFILT_FS_ = -9, EVFILT_USER_ = -10;
constexpr int EVFILT_VM_ = -12, EVFILT_SOCK_ = -13, EVFILT_MEMORYSTATUS_ = -14, EVFILT_EXCEPT_ = -15;
constexpr int EVFILT_SYSCOUNT_ = 0x13;

// kevent flags
constexpr int EV_ADD_ = 1, EV_DELETE_ = 2, EV_ENABLE_ = 4, EV_DISABLE_ = 8, EV_ONESHOT_ = 0x10, EV_CLEAR_ = 0x20;
constexpr int EV_RECEIPT_ = 0x40, EV_DISPATCH_ = 0x80, EV_UDATA_SPECIFIC_ = 0x100, EV_DISPATCH2_ = 0x180;
constexpr int EV_VANISHED_ = 0x200, EV_SYSFLAGS_ = 0xf000, EV_FLAG0_ = 0x1000, EV_FLAG1_ = 0x2000, EV_EOF_ = 0x8000;
constexpr int EV_ERROR_ = 0x4000;

// fflags: user, read/write, vnode, proc, timer, vm
constexpr uint32_t NOTE_TRIGGER_ = 0x1000000, NOTE_FFNOP_ = 0x0, NOTE_FFAND_ = 0x40000000, NOTE_FFOR_ = 0x80000000;
constexpr uint32_t NOTE_FFCOPY_ = 0xc0000000, NOTE_FFCTRLMASK_ = 0xc0000000, NOTE_FFLAGSMASK_ = 0xffffff;
constexpr uint32_t NOTE_LOWAT_ = 0x1, NOTE_OOB_ = 0x2, NOTE_DELETE_ = 0x1, NOTE_WRITE_ = 0x2, NOTE_EXTEND_ = 0x4;
constexpr uint32_t NOTE_ATTRIB_ = 0x8, NOTE_LINK_ = 0x10, NOTE_RENAME_ = 0x20, NOTE_REVOKE_ = 0x40;
constexpr uint32_t NOTE_NONE_ = 0x80, NOTE_FUNLOCK_ = 0x100, NOTE_EXIT_ = 0x80000000, NOTE_FORK_ = 0x40000000;
constexpr uint32_t NOTE_EXEC_ = 0x20000000, NOTE_REAP_ = 0x10000000, NOTE_SIGNAL_ = 0x8000000;
constexpr uint32_t NOTE_EXITSTATUS_ = 0x4000000, NOTE_EXIT_DETAIL_ = 0x2000000, NOTE_PDATAMASK_ = 0xfffff;
constexpr uint32_t NOTE_PCTRLMASK_ = -1048576, NOTE_TRACK_ = 0x1, NOTE_TRACKERR_ = 0x2, NOTE_CHILD_ = 0x4;
constexpr uint32_t NOTE_SECONDS_ = 0x1, NOTE_USECONDS_ = 0x2, NOTE_NSECONDS_ = 0x4, NOTE_ABSOLUTE_ = 0x8;
constexpr uint32_t NOTE_LEEWAY_ = 0x10, NOTE_CRITICAL_ = 0x20, NOTE_BACKGROUND_ = 0x40;
constexpr uint32_t NOTE_MACH_CONTINUOUS_TIME_ = 0x80, NOTE_MACHTIME_ = 0x100, NOTE_VM_PRESSURE_ = 0x80000000;
constexpr uint32_t NOTE_VM_PRESSURE_TERMINATE_ = 0x40000000, NOTE_VM_PRESSURE_SUDDEN_TERMINATE_ = 0x20000000;
constexpr uint32_t NOTE_VM_ERROR_ = 0x10000000, NOTE_CONNRESET_ = 0x1, NOTE_READCLOSED_ = 0x2;
constexpr uint32_t NOTE_WRITECLOSED_ = 0x4;

// poll bits
constexpr short POLLIN_ = 1, POLLPRI_ = 2, POLLOUT_ = 4, POLLERR_ = 8, POLLHUP_ = 0x10, POLLNVAL_ = 0x20;
constexpr short POLLRDNORM_ = 0x40, POLLRDBAND_ = 0x80, POLLWRNORM_ = 4, POLLWRBAND_ = 0x100;

// errno
constexpr int EPERM_ = 1, ENOENT_ = 2, ESRCH_ = 3, EINTR_ = 4, EIO_ = 5, ENXIO_ = 6, E2BIG_ = 7, ENOEXEC_ = 8;
constexpr int EBADF_ = 9, ECHILD_ = 10, EDEADLK_ = 11, ENOMEM_ = 12, EACCES_ = 13, EFAULT_ = 14, ENOTBLK_ = 15;
constexpr int EBUSY_ = 0x10, EEXIST_ = 0x11, EXDEV_ = 0x12, ENODEV_ = 0x13, ENOTDIR_ = 0x14, EISDIR_ = 0x15;
constexpr int EINVAL_ = 0x16, ENFILE_ = 0x17, EMFILE_ = 0x18, ENOTTY_ = 0x19, ETXTBSY_ = 0x1a, EFBIG_ = 0x1b;
constexpr int ENOSPC_ = 0x1c, ESPIPE_ = 0x1d, EROFS_ = 0x1e, EMLINK_ = 0x1f, EPIPE_ = 0x20, EDOM_ = 0x21;
constexpr int ERANGE_ = 0x22, EAGAIN_ = 0x23, EWOULDBLOCK_ = 0x23, EINPROGRESS_ = 0x24, EALREADY_ = 0x25;
constexpr int ENOTSOCK_ = 0x26, EDESTADDRREQ_ = 0x27, EMSGSIZE_ = 0x28, EPROTOTYPE_ = 0x29, ENOPROTOOPT_ = 0x2a;
constexpr int EPROTONOSUPPORT_ = 0x2b, ESOCKTNOSUPPORT_ = 0x2c, ENOTSUP_ = 0x2d, EPFNOSUPPORT_ = 0x2e;
constexpr int EAFNOSUPPORT_ = 0x2f, EADDRINUSE_ = 0x30, EADDRNOTAVAIL_ = 0x31, ENETDOWN_ = 0x32, ENETUNREACH_ = 0x33;
constexpr int ENETRESET_ = 0x34, ECONNABORTED_ = 0x35, ECONNRESET_ = 0x36, ENOBUFS_ = 0x37, EISCONN_ = 0x38;
constexpr int ENOTCONN_ = 0x39, ESHUTDOWN_ = 0x3a, ETOOMANYREFS_ = 0x3b, ETIMEDOUT_ = 0x3c, ECONNREFUSED_ = 0x3d;
constexpr int ELOOP_ = 0x3e, ENAMETOOLONG_ = 0x3f, EHOSTDOWN_ = 0x40, EHOSTUNREACH_ = 0x41, ENOTEMPTY_ = 0x42;
constexpr int EPROCLIM_ = 0x43, EUSERS_ = 0x44, EDQUOT_ = 0x45, ESTALE_ = 0x46, EREMOTE_ = 0x47, EBADRPC_ = 0x48;
constexpr int ERPCMISMATCH_ = 0x49, EPROGUNAVAIL_ = 0x4a, EPROGMISMATCH_ = 0x4b, EPROCUNAVAIL_ = 0x4c;
constexpr int ENOLCK_ = 0x4d, ENOSYS_ = 0x4e, EFTYPE_ = 0x4f, EAUTH_ = 0x50, ENEEDAUTH_ = 0x51, EPWROFF_ = 0x52;
constexpr int EDEVERR_ = 0x53, EOVERFLOW_ = 0x54, EBADEXEC_ = 0x55, EBADARCH_ = 0x56, ESHLIBVERS_ = 0x57;
constexpr int EBADMACHO_ = 0x58, ECANCELED_ = 0x59, EIDRM_ = 0x5a, ENOMSG_ = 0x5b, EILSEQ_ = 0x5c, ENOATTR_ = 0x5d;
constexpr int EBADMSG_ = 0x5e, EMULTIHOP_ = 0x5f, ENODATA_ = 0x60, ENOLINK_ = 0x61, ENOSR_ = 0x62, ENOSTR_ = 0x63;
constexpr int EPROTO_ = 0x64, ETIME_ = 0x65, EOPNOTSUPP_ = 0x66, ENOPOLICY_ = 0x67, ENOTRECOVERABLE_ = 0x68;
constexpr int EOWNERDEAD_ = 0x69, EQFULL_ = 0x6a;

// signals
constexpr int SIGHUP_ = 1, SIGINT_ = 2, SIGQUIT_ = 3, SIGILL_ = 4, SIGTRAP_ = 5, SIGABRT_ = 6, SIGEMT_ = 7;
constexpr int SIGFPE_ = 8, SIGKILL_ = 9, SIGBUS_ = 10, SIGSEGV_ = 11, SIGSYS_ = 12, SIGPIPE_ = 13, SIGALRM_ = 14;
constexpr int SIGTERM_ = 15, SIGURG_ = 0x10, SIGSTOP_ = 0x11, SIGTSTP_ = 0x12, SIGCONT_ = 0x13, SIGCHLD_ = 0x14;
constexpr int SIGTTIN_ = 0x15, SIGTTOU_ = 0x16, SIGIO_ = 0x17, SIGXCPU_ = 0x18, SIGXFSZ_ = 0x19, SIGVTALRM_ = 0x1a;
constexpr int SIGPROF_ = 0x1b, SIGWINCH_ = 0x1c, SIGINFO_ = 0x1d, SIGUSR1_ = 0x1e, SIGUSR2_ = 0x1f, NSIG_ = 0x20;
constexpr int SIG_BLOCK_ = 1, SIG_UNBLOCK_ = 2, SIG_SETMASK_ = 3, SA_ONSTACK_ = 1, SA_RESTART_ = 2;
constexpr int SA_RESETHAND_ = 4, SA_NOCLDSTOP_ = 8, SA_NODEFER_ = 0x10, SA_NOCLDWAIT_ = 0x20, SA_SIGINFO_ = 0x40;

// wait, rlimit, rusage, itimer
constexpr int WNOHANG_ = 1, WUNTRACED_ = 2, WEXITED_ = 4, WSTOPPED_ = 8, WCONTINUED_ = 0x10, WNOWAIT_ = 0x20;
constexpr int RLIMIT_CPU_ = 0, RLIMIT_FSIZE_ = 1, RLIMIT_DATA_ = 2, RLIMIT_STACK_ = 3, RLIMIT_CORE_ = 4;
constexpr int RLIMIT_AS_ = 5, RLIMIT_RSS_ = 5, RLIMIT_MEMLOCK_ = 6, RLIMIT_NPROC_ = 7, RLIMIT_NOFILE_ = 8;
constexpr int RLIM_NLIMITS_ = 9, RUSAGE_SELF_ = 0, RUSAGE_CHILDREN_ = -1, ITIMER_REAL_ = 0, ITIMER_VIRTUAL_ = 1;
constexpr int ITIMER_PROF_ = 2;

// mmap, msync, madvise
constexpr int PROT_NONE_ = 0, PROT_READ_ = 1, PROT_WRITE_ = 2, PROT_EXEC_ = 4, MAP_SHARED_ = 1, MAP_PRIVATE_ = 2;
constexpr int MAP_FIXED_ = 0x10, MAP_RENAME_ = 0x20, MAP_NORESERVE_ = 0x40, MAP_NOEXTEND_ = 0x100;
constexpr int MAP_HASSEMAPHORE_ = 0x200, MAP_NOCACHE_ = 0x400, MAP_JIT_ = 0x800, MAP_ANON_ = 0x1000, MS_ASYNC_ = 1;
constexpr int MS_INVALIDATE_ = 2, MS_SYNC_ = 0x10, MADV_NORMAL_ = 0, MADV_RANDOM_ = 1, MADV_SEQUENTIAL_ = 2;
constexpr int MADV_WILLNEED_ = 3, MADV_DONTNEED_ = 4, MADV_FREE_ = 5, MADV_ZERO_WIRED_PAGES_ = 6;
constexpr int MADV_FREE_REUSABLE_ = 7, MADV_FREE_REUSE_ = 8, MADV_CAN_REUSE_ = 9, MADV_PAGEOUT_ = 10;
constexpr int MADV_ZERO_ = 11;

// ioctl: files and sockets
constexpr unsigned long FIONREAD_ = 0x4004667f, FIONBIO_ = 0x8004667e, FIOASYNC_ = 0x8004667d, FIOCLEX_ = 0x20006601;
constexpr unsigned long FIONCLEX_ = 0x20006602, FIOSETOWN_ = 0x8004667c, FIOGETOWN_ = 0x4004667b;
constexpr unsigned long FIODTYPE_ = 0x4004667a;

// ioctl: ttys (same value for 32- and 64-bit guests)
constexpr unsigned long TIOCEXCL_ = 0x2000740d, TIOCNXCL_ = 0x2000740e, TIOCFLUSH_ = 0x80047410;
constexpr unsigned long TIOCGETD_ = 0x4004741a, TIOCSETD_ = 0x8004741b, TIOCGPGRP_ = 0x40047477;
constexpr unsigned long TIOCSPGRP_ = 0x80047476, TIOCOUTQ_ = 0x40047473, TIOCSTI_ = 0x80017472;
constexpr unsigned long TIOCNOTTY_ = 0x20007471, TIOCPKT_ = 0x80047470, TIOCSTOP_ = 0x2000746f;
constexpr unsigned long TIOCSTART_ = 0x2000746e, TIOCMSET_ = 0x8004746d, TIOCMBIS_ = 0x8004746c;
constexpr unsigned long TIOCMBIC_ = 0x8004746b, TIOCMGET_ = 0x4004746a, TIOCGWINSZ_ = 0x40087468;
constexpr unsigned long TIOCSWINSZ_ = 0x80087467, TIOCSCTTY_ = 0x20007461, TIOCSBRK_ = 0x2000747b;
constexpr unsigned long TIOCCBRK_ = 0x2000747a, TIOCSDTR_ = 0x20007479, TIOCCDTR_ = 0x20007478;
constexpr unsigned long TIOCDRAIN_ = 0x2000745e, TIOCPTYGRANT_ = 0x20007454, TIOCPTYGNAME_ = 0x40807453;
constexpr unsigned long TIOCPTYUNLK_ = 0x20007452, TIOCGSID_ = 0x40047463;

// ioctl: disks
constexpr unsigned long DKIOCGETBLOCKSIZE_ = 0x40046418, DKIOCGETBLOCKCOUNT_ = 0x40086419;
constexpr unsigned long DKIOCISFORMATTED_ = 0x40046417, DKIOCISWRITABLE_ = 0x4004641d, DKIOCISVIRTUAL_ = 0x40046448;
constexpr unsigned long DKIOCGETPHYSICALBLOCKSIZE_ = 0x4004644d, DKIOCSYNCHRONIZECACHE_ = 0x20006416;

// ioctl: interfaces (pointer-free requests only)
constexpr unsigned long SIOCGIFFLAGS_ = 0xc0206911, SIOCSIFFLAGS_ = 0x80206910, SIOCGIFADDR_ = 0xc0206921;
constexpr unsigned long SIOCGIFDSTADDR_ = 0xc0206922, SIOCGIFBRDADDR_ = 0xc0206923, SIOCGIFNETMASK_ = 0xc0206925;
constexpr unsigned long SIOCGIFMETRIC_ = 0xc0206917, SIOCGIFMTU_ = 0xc0206933, SIOCSIFMTU_ = 0x80206934;
constexpr unsigned long SIOCGIFPHYS_ = 0xc0206935, SIOCDIFADDR_ = 0x80206919, SIOCAIFADDR_ = 0x8040691a;

// ---- layouts ----
// Same for 32- and 64-bit guests unless the name says 32 / 64. All fields little-endian.
struct sockaddr_ { uint8_t sa_len, sa_family; char sa_data[14]; };
struct sockaddr_in_ { uint8_t sin_len, sin_family; uint16_t sin_port; uint32_t sin_addr; uint8_t sin_zero[8]; };
struct sockaddr_in6_ { uint8_t sin6_len, sin6_family; uint16_t sin6_port; uint32_t sin6_flowinfo; uint8_t sin6_addr[16]; uint32_t sin6_scope_id; };
struct sockaddr_un_ { uint8_t sun_len, sun_family; char sun_path[104]; };
struct sockaddr_dl_ { uint8_t sdl_len, sdl_family; uint16_t sdl_index; uint8_t sdl_type, sdl_nlen, sdl_alen, sdl_slen; char sdl_data[12]; };
struct sockaddr_storage_ { uint8_t ss_len, ss_family; char pad1[6]; int64_t align; char pad2[112]; };
struct cmsghdr_ { uint32_t cmsg_len; int32_t cmsg_level, cmsg_type; };   // data follows; entries are 4-byte aligned
struct linger_ { int32_t l_onoff, l_linger; };
struct xucred_ { uint32_t cr_version, cr_uid; int16_t cr_ngroups; uint32_t cr_groups[16]; };   // LOCAL_PEERCRED
struct pollfd_ { int32_t fd; int16_t events, revents; };
struct winsize_ { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; };
struct flock_ { int64_t l_start, l_len; int32_t l_pid; int16_t l_type, l_whence; };
struct rlimit_ { uint64_t rlim_cur, rlim_max; };
struct statfs64_ {
    uint32_t f_bsize; int32_t f_iosize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    uint32_t f_owner, f_type, f_flags, f_fssubtype;
    char f_fstypename[16], f_mntonname[1024], f_mntfromname[1024];
    uint32_t f_reserved[8];   // [0] is f_flags_ext from xnu-6000
};
// ILP32 (armv7) forms: the SDK cannot prove these, only their sizes are checked.
struct timeval32_ { int32_t tv_sec, tv_usec; };
struct timespec32_ { int32_t tv_sec, tv_nsec; };
struct iovec32_ { uint32_t iov_base, iov_len; };
struct msghdr32_ { uint32_t msg_name, msg_namelen, msg_iov; int32_t msg_iovlen; uint32_t msg_control, msg_controllen; int32_t msg_flags; };
struct termios32_ { uint32_t c_iflag, c_oflag, c_cflag, c_lflag; uint8_t c_cc[20]; uint32_t c_ispeed, c_ospeed; };
// LP64 (arm64) forms.
struct timeval64_ { int64_t tv_sec; int32_t tv_usec; int32_t pad; };
struct timespec64_ { int64_t tv_sec, tv_nsec; };
struct iovec64_ { uint64_t iov_base, iov_len; };
struct msghdr64_ { uint64_t msg_name; uint32_t msg_namelen, pad1; uint64_t msg_iov; int32_t msg_iovlen, pad2; uint64_t msg_control; uint32_t msg_controllen; int32_t msg_flags; };
struct termios64_ { uint64_t c_iflag, c_oflag, c_cflag, c_lflag; uint8_t c_cc[20]; uint32_t pad; uint64_t c_ispeed, c_ospeed; };
static_assert(sizeof(sockaddr_) == 16 && sizeof(sockaddr_in_) == 16 && sizeof(sockaddr_in6_) == 28 && sizeof(sockaddr_un_) == 106);
static_assert(sizeof(sockaddr_dl_) == 20 && sizeof(sockaddr_storage_) == 128 && sizeof(cmsghdr_) == 12 && sizeof(statfs64_) == 2168);
static_assert(sizeof(timeval32_) == 8 && sizeof(iovec32_) == 8 && sizeof(msghdr32_) == 28 && sizeof(termios32_) == 44);
static_assert(sizeof(timeval64_) == 16 && sizeof(iovec64_) == 16 && sizeof(msghdr64_) == 48 && sizeof(termios64_) == 72);

// ioctls whose number carries a struct size that differs between 32- and 64-bit guests (struct termios).
constexpr unsigned long TIOCGETA32_ = 0x402c7413, TIOCSETA32_ = 0x802c7414, TIOCSETAW32_ = 0x802c7415, TIOCSETAF32_ = 0x802c7416;
constexpr unsigned long TIOCGETA64_ = 0x40487413, TIOCSETA64_ = 0x80487414, TIOCSETAW64_ = 0x80487415, TIOCSETAF64_ = 0x80487416;

}  // namespace kern::gabi

// struct stat st_flags (UF_*): Apple only; musl has none.
#ifdef __APPLE__
#define IOS_USER_ST_FLAGS(s) ((s).st_flags)
#else
#define IOS_USER_ST_FLAGS(s) 0u
#endif

#ifdef __APPLE__
#include "kern/guest_abi_check.h"
#endif

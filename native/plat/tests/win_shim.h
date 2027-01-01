// Included before every plat/tests program on Windows: what those use and the core does not.
#pragma once
#include <cerrno>
#include <cstdlib>
#include <csignal>
#include <pthread.h>
#include <sys/types.h>
#include <ifaddrs.h>
#include <termios.h>
#include "kern/hostio.h"
#include "plat/thread.h"

extern "C" uintptr_t lx_pthread_of(void* handle);
namespace kern::hostio { inline void interrupt(void* h) { interrupt((pthread_t)lx_pthread_of(h)); } }
namespace plat { inline bool thread_cpu_times(void* h, uint64_t* u, uint64_t* s) { return thread_cpu_times((pthread_t)lx_pthread_of(h), u, s); } }

inline int rand_r(unsigned* s) { *s = *s * 1103515245u + 12345u; return (int)((*s >> 16) & 0x7fff); }
inline void* aligned_alloc(size_t a, size_t n) { return _aligned_malloc(n, a); }
inline pid_t fork() { errno = ENOSYS; return -1; }   // those parts fail or are skipped
inline unsigned alarm(unsigned) { return 0; }
#ifndef SIGXFSZ
#define SIGXFSZ 25
#endif
inline int posix_openpt(int) { errno = ENOSYS; return -1; }   // no terminals: kqueue_test skips them
inline int grantpt(int) { return -1; }
inline int unlockpt(int) { return -1; }
inline char* ptsname(int) { return nullptr; }
inline void cfmakeraw(struct termios*) {}
inline int getifaddrs(struct ifaddrs** p) { *p = nullptr; return -1; }
inline void freeifaddrs(struct ifaddrs*) {}

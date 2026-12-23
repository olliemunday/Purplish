// Host facts every file may need. Implemented here (T03); T05 moves call sites to PURPLISH_PHONE_HOST.
// Header only, thread safe, no errors.
#pragma once
#include <unistd.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

// 1 = phone-like host (no MAP_JIT, small stacks, tight memory): iOS, Linux, Android. 0 = macOS.
// Use it where code means "behave as on a phone", not "is iOS" (that stays TARGET_OS_IPHONE).
#ifndef PURPLISH_PHONE_HOST
#if defined(__APPLE__) && !TARGET_OS_IPHONE
#define PURPLISH_PHONE_HOST 0
#else
#define PURPLISH_PHONE_HOST 1
#endif
#endif

namespace plat {
// Host page size: 4 KB or 16 KB, only known at run time.
inline size_t page_size() { static const size_t v = (size_t)sysconf(_SC_PAGESIZE); return v; }
}

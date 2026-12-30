// Stand-in: Linux has no sysctl by name. Every query fails, which callers already handle; the
// owner of a file that needs the value uses plat/ instead. The guest's sysctl tree is kern/sysctl.cpp.
#pragma once
#include <errno.h>
#include <stddef.h>
static inline int sysctlbyname(const char* name, void* oldp, size_t* oldlenp, void* newp, size_t newlen) {
    (void)name; (void)oldp; (void)oldlenp; (void)newp; (void)newlen;
    errno = ENOENT;
    return -1;
}

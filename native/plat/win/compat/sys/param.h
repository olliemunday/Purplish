#pragma once
#include "plat/win/lx.h"
#include_next <sys/param.h>
#undef PATH_MAX
#define PATH_MAX 4096
#undef MAXPATHLEN
#define MAXPATHLEN PATH_MAX
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

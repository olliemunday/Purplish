#pragma once
#include_next <malloc.h>
#include "plat/win/lx.h"
struct mallinfo { size_t uordblks, hblkhd; };   // as bionic's: both size_t
static inline struct mallinfo mallinfo(void) { struct mallinfo m; m.uordblks = lx_heap_bytes(); m.hblkhd = 0; return m; }

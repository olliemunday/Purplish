// Stand-in: only the pressure-relief call. Zone statistics have no equivalent (plat/meminfo.h).
#pragma once
#include <malloc.h>
#include <stddef.h>
typedef struct _malloc_zone_t malloc_zone_t;
static inline size_t malloc_zone_pressure_relief(malloc_zone_t* zone, size_t goal) { (void)zone; (void)goal; return 0; }

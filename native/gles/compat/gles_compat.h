/*
 * ios-user: the small slice of QEMU that the vendored gles-host.c touches, with no QEMU underneath.
 *
 * Every QEMU header that gles-host.c includes is a one-line stand-in in this directory that includes
 * this file. The model:
 *
 *   - CPUState is the per-call guest-memory handle. gles::Host (src/host.cpp) fills one in for each
 *     trap with the calling task's callbacks, so several guest tasks (separate address spaces) can
 *     share one renderer.
 *   - ram_addr_t is a HOST address. QEMU's renderer keeps a surface's pages as RAM offsets so it can
 *     reach them while another process's page tables are live; ios-user's guest memory is ordinary
 *     host memory, so the host pointer of each guest page serves the same purpose and
 *     qemu_map_ram_ptr(NULL, ram) is the identity.
 *   - No dirty log: physical_memory_test_and_clear_dirty reports every page dirty (see README).
 *   - Tracing is fprintf behind IOS_USER_GLES_TRACE; migration and the machine object are gone.
 */
#ifndef IOS_USER_GLES_COMPAT_H
#define IOS_USER_GLES_COMPAT_H

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <glib.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif
#ifndef QEMU_BUILD_BUG_ON
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), "build bug: " #x)
#endif
#ifndef QEMU_ALIGN_UP
#define QEMU_ALIGN_UP(n, m) (((n) + (m) - 1) / (m) * (m))
#endif
#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif
#define G_NORETURN_COMPAT __attribute__((noreturn))

typedef uint64_t hwaddr;
typedef uint64_t vaddr;
typedef uintptr_t ram_addr_t; /* a host address in ios-user, see above */

#define TARGET_PAGE_BITS 12
#define TARGET_PAGE_SIZE (1u << TARGET_PAGE_BITS)
#define TARGET_PAGE_MASK ((vaddr) ~(vaddr)(TARGET_PAGE_SIZE - 1))

/* ---- guest memory: the per-call handle ---- */
typedef struct CPUState {
    void *opaque;
    /* Copy len bytes between guest VA va and buf. 0 on success, -1 if any byte is unmapped. */
    int (*rw)(void *opaque, uint32_t va, void *buf, size_t len, bool write);
    /* Host pointer of guest VA va, valid for the rest of va's page, or NULL. */
    void *(*translate)(void *opaque, uint32_t va, bool write);
    /* A reference to IOSurface memory, for a binding that outlives the call (gles_host.h GuestMemory). */
    void *(*hold)(void *opaque, uint32_t id, uint32_t va, uint32_t len, void **host, uint64_t *serial);
    void (*unhold)(void *hold);
} CPUState;

static inline int gles_compat_rw(CPUState *cpu, vaddr va, void *buf, size_t len, bool write)
{
    if (!len) return 0;
    if (!cpu || !cpu->rw || va + len - 1 < va || va + len - 1 > UINT32_MAX) return -1;
    return cpu->rw(cpu->opaque, (uint32_t)va, buf, len, write);
}

/* ---- tracing ---- */
extern int gles_compat_trace;
#define trace_event_get_state_backends(id) (gles_compat_trace)
#define TRACE_PRINTF(ev, ...) do { if (gles_compat_trace) fprintf(stderr, __VA_ARGS__); } while (0)

/* ---- gles_mu contention (src/gles_entry.c), shown as mu= in the [glprof] line: the time callers
 * waited for the renderer lock and how many waits. Kept only while gles_mu_prof (PURPLISH_GL_PROF)
 * is on, and updated with the lock held. */
extern int gles_mu_prof;
extern uint64_t gles_mu_wait_ns, gles_mu_wait_n;

/* ---- atomics ---- */
#define qatomic_read(p) __atomic_load_n(p, __ATOMIC_SEQ_CST)
#define qatomic_set(p, v) __atomic_store_n(p, v, __ATOMIC_SEQ_CST)
#define qatomic_inc(p) ((void)__atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST))
#define qatomic_dec(p) ((void)__atomic_fetch_sub(p, 1, __ATOMIC_SEQ_CST))

/* ---- clocks ---- */
enum { QEMU_CLOCK_REALTIME = 0, QEMU_CLOCK_VIRTUAL = 1, QEMU_CLOCK_HOST = 2 };
static inline int64_t qemu_clock_get_ns(int type)
{
    (void)type;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static inline int64_t qemu_clock_get_ms(int type) { return qemu_clock_get_ns(type) / 1000000; }

/* ---- errors / QOM / migration: inert ---- */
typedef struct Error Error;
typedef struct Object Object;
typedef struct ObjectClass ObjectClass;
static inline void error_free(Error *e) { (void)e; }
#define error_setg(errp, ...) do { (void)(errp); fprintf(stderr, "[gles] " __VA_ARGS__); fputc('\n', stderr); } while (0)
static inline int migrate_add_blocker_internal(Error **reasonp, Error **errp) { (void)reasonp; (void)errp; return 0; }
static inline void migrate_del_blocker(Error **reasonp) { (void)reasonp; }
static inline void object_class_property_add_str(ObjectClass *oc, const char *name, char *(*get)(Object *, Error **),
                                                 void (*set)(Object *, const char *, Error **))
{ (void)oc; (void)name; (void)get; (void)set; }
static inline void object_class_property_set_description(ObjectClass *oc, const char *name, const char *d)
{ (void)oc; (void)name; (void)d; }

/* ---- the machine: no iPod LCD here, so every panel path finds none and stays dead ---- */
typedef struct { uint32_t pw, ph; hwaddr w1_framebuffer_base, scanout_base; } IPodTouchLCDCompat;
typedef struct { IPodTouchLCDCompat *lcd_state; } IPodTouchMachineState;
#define TYPE_IPOD_TOUCH_MACHINE "ipod-touch"
#define OBJECT(x) ((Object *)(x))
static inline Object *qdev_get_machine(void) { return NULL; }
static inline void *object_dynamic_cast(Object *o, const char *type) { (void)o; (void)type; return NULL; }
static inline void cpu_physical_memory_write(hwaddr a, const void *b, size_t n) { (void)a; (void)b; (void)n; }
static inline void cpu_physical_memory_read(hwaddr a, void *b, size_t n) { (void)a; memset(b, 0, n); }

/* ---- guest memory as QEMU spells it ---- */
static inline int cpu_memory_rw_debug(CPUState *cpu, vaddr va, void *buf, size_t len, bool write)
{
    return gles_compat_rw(cpu, va, buf, len, write);
}
static inline void *qemu_map_ram_ptr(void *block, ram_addr_t ram) { (void)block; return (void *)ram; }
#define WITH_RCU_READ_LOCK_GUARD() for (int rcu_once_ = 1; rcu_once_; rcu_once_ = 0)
/* Dirty tracking (src/gles_entry.c): which host pages were written since they were last looked at. */
enum { DIRTY_MEMORY_VGA = 0, DIRTY_CLIENTS_ALL = 7 };
bool gles_compat_page_dirty(ram_addr_t page);
void gles_compat_page_clean(ram_addr_t start, size_t len);
static inline bool physical_memory_get_dirty_flag(ram_addr_t a, unsigned client)
{ (void)client; return gles_compat_page_dirty(a & ~(ram_addr_t)(TARGET_PAGE_SIZE - 1)); }
static inline bool physical_memory_test_and_clear_dirty(ram_addr_t a, ram_addr_t len, unsigned client, void *x)
{ (void)client; (void)x; gles_compat_page_clean(a, len); return true; }
static inline void physical_memory_set_dirty_range(ram_addr_t a, ram_addr_t len, uint8_t mask)
{ (void)a; (void)len; (void)mask; /* our own write-back: the texture already holds it */ }

/* ---- bswap/load/store helpers (bswap.h) ---- */
static inline unsigned lduw_le_p(const void *p) { const uint8_t *b = (const uint8_t *)p; return b[0] | b[1] << 8; }
static inline unsigned lduw_be_p(const void *p) { const uint8_t *b = (const uint8_t *)p; return b[1] | b[0] << 8; }
static inline uint32_t ldl_le_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint32_t ldl_be_p(const void *p) { return __builtin_bswap32(ldl_le_p(p)); }
static inline void stw_le_p(void *p, unsigned v) { uint8_t *b = (uint8_t *)p; b[0] = v; b[1] = v >> 8; }
static inline void stw_be_p(void *p, unsigned v) { uint8_t *b = (uint8_t *)p; b[1] = v; b[0] = v >> 8; }
static inline void stw_he_p(void *p, unsigned v) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); }
static inline void stl_le_p(void *p, uint32_t v) { memcpy(p, &v, 4); }
static inline unsigned lduw_he_p(const void *p) { uint16_t h; memcpy(&h, p, 2); return h; }
static inline uint32_t ldl_he_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void stl_he_p(void *p, uint32_t v) { memcpy(p, &v, 4); }

#ifdef __cplusplus
}
#endif
#endif

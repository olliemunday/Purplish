/*
 * mini-glib: the part of glib that gles/ (vendor/gles-host.c, src/) uses, for hosts without glib (iOS).
 * Selected by the CMake option IOS_USER_GLES_MINIGLIB, which puts this directory first on the include
 * path and builds miniglib.m instead of linking glib. Semantics follow glib's for every call provided;
 * anything else is a compile error, on purpose. GRegex is NSRegularExpression (ICU syntax, which covers
 * the PCRE subset gles-host.c uses); off Apple it is miniglib_regex.cpp, a matcher for that subset only.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#ifndef IOS_USER_MINIGLIB_H
#define IOS_USER_MINIGLIB_H

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef __APPLE__
#include <os/lock.h>
#else
#include <pthread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- types ---- */
typedef void *gpointer;
typedef const void *gconstpointer;
typedef int gboolean;
typedef char gchar;
typedef unsigned char guchar;
typedef int gint;
typedef unsigned int guint;
typedef short gshort;
typedef unsigned short gushort;
typedef long glong;
typedef unsigned long gulong;
typedef int8_t gint8;
typedef uint8_t guint8;
typedef int16_t gint16;
typedef uint16_t guint16;
typedef int32_t gint32;
typedef uint32_t guint32;
typedef int64_t gint64;
typedef uint64_t guint64;
typedef size_t gsize;
typedef ptrdiff_t gssize;
typedef float gfloat;
typedef double gdouble;
typedef uintptr_t guintptr;
typedef intptr_t gintptr;

typedef void (*GDestroyNotify)(gpointer data);
typedef guint (*GHashFunc)(gconstpointer key);
typedef gboolean (*GEqualFunc)(gconstpointer a, gconstpointer b);
typedef gint (*GCompareFunc)(gconstpointer a, gconstpointer b);
typedef gint (*GCompareDataFunc)(gconstpointer a, gconstpointer b, gpointer user_data);
typedef void (*GFunc)(gpointer data, gpointer user_data);
typedef void (*GHFunc)(gpointer key, gpointer value, gpointer user_data);

/* ---- macros ---- */
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif
#undef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#undef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#undef ABS
#define ABS(a) (((a) < 0) ? -(a) : (a))
#undef CLAMP
#define CLAMP(x, lo, hi) (((x) > (hi)) ? (hi) : (((x) < (lo)) ? (lo) : (x)))
#define G_N_ELEMENTS(arr) (sizeof(arr) / sizeof((arr)[0]))
#define G_LIKELY(e) __builtin_expect(!!(e), 1)
#define G_UNLIKELY(e) __builtin_expect(!!(e), 0)
#define G_GNUC_PRINTF(f, a) __attribute__((format(printf, f, a)))
#define G_GNUC_UNUSED __attribute__((unused))
#define G_STRINGIFY_ARG(x) #x
#define G_STRINGIFY(x) G_STRINGIFY_ARG(x)
#define G_USEC_PER_SEC 1000000
#define G_MAXUINT UINT_MAX
#define G_MAXINT INT_MAX
#define G_MAXSIZE SIZE_MAX

#define GINT_TO_POINTER(i) ((gpointer)(intptr_t)(i))
#define GPOINTER_TO_INT(p) ((gint)(intptr_t)(p))
#define GUINT_TO_POINTER(u) ((gpointer)(uintptr_t)(u))
#define GPOINTER_TO_UINT(p) ((guint)(uintptr_t)(p))
#define GSIZE_TO_POINTER(s) ((gpointer)(uintptr_t)(s))
#define GPOINTER_TO_SIZE(p) ((gsize)(uintptr_t)(p))

/* ---- memory ---- */
gpointer g_malloc(gsize n);
gpointer g_malloc0(gsize n);
gpointer g_malloc_n(gsize n, gsize size);
gpointer g_malloc0_n(gsize n, gsize size);
gpointer g_realloc(gpointer p, gsize n);
gpointer g_realloc_n(gpointer p, gsize n, gsize size);
gpointer g_try_malloc(gsize n);
gpointer g_try_malloc0(gsize n);
gpointer g_try_malloc0_n(gsize n, gsize size);
void g_free(gpointer p);
gpointer g_memdup2(gconstpointer p, gsize n);
#define g_new(T, n) ((T *)g_malloc_n((n), sizeof(T)))
#define g_new0(T, n) ((T *)g_malloc0_n((n), sizeof(T)))
#define g_renew(T, p, n) ((T *)g_realloc_n((p), (n), sizeof(T)))

static inline void g_miniglib_autofree_cleanup(void *pp) { g_free(*(void **)pp); }
#define g_autofree __attribute__((cleanup(g_miniglib_autofree_cleanup)))
#define g_autoptr(T) __attribute__((cleanup(g_autoptr_cleanup_##T))) T *
#define g_steal_pointer(pp) ({ __typeof__(*(pp)) g_sp_ = *(pp); *(pp) = NULL; g_sp_; })
#define g_clear_pointer(pp, destroy) \
    do { __typeof__(*(pp)) g_cp_ = *(pp); *(pp) = NULL; if (g_cp_) (destroy)(g_cp_); } while (0)

/* ---- strings ---- */
gchar *g_strdup(const gchar *s);
gchar *g_strdup_printf(const gchar *fmt, ...) G_GNUC_PRINTF(1, 2);
gchar *g_strdup_vprintf(const gchar *fmt, va_list ap);
gboolean g_str_has_prefix(const gchar *s, const gchar *prefix);
gboolean g_str_has_suffix(const gchar *s, const gchar *suffix);
gchar *g_strstr_len(const gchar *haystack, gssize len, const gchar *needle);
#define g_ascii_isalnum(c) ((((c) >= '0') && ((c) <= '9')) || g_ascii_isalpha(c))
#define g_ascii_isalpha(c) ((((c) >= 'a') && ((c) <= 'z')) || (((c) >= 'A') && ((c) <= 'Z')))
#define g_ascii_isspace(c) ((c) == ' ' || (c) == '\t' || (c) == '\n' || (c) == '\r' || (c) == '\f' || (c) == '\v')
#define g_ascii_isdigit(c) (((c) >= '0') && ((c) <= '9'))

/* ---- GString ---- */
typedef struct GString {
    gchar *str;
    gsize len;
    gsize allocated_len;
} GString;
GString *g_string_new(const gchar *init);
GString *g_string_new_len(const gchar *init, gssize len);
GString *g_string_sized_new(gsize size);
gchar *g_string_free(GString *s, gboolean free_segment);
GString *g_string_append(GString *s, const gchar *val);
GString *g_string_append_len(GString *s, const gchar *val, gssize len);
GString *g_string_append_c(GString *s, gchar c);
void g_string_append_printf(GString *s, const gchar *fmt, ...) G_GNUC_PRINTF(2, 3);
void g_string_append_vprintf(GString *s, const gchar *fmt, va_list ap);
GString *g_string_insert(GString *s, gssize pos, const gchar *val);
GString *g_string_insert_len(GString *s, gssize pos, const gchar *val, gssize len);
GString *g_string_truncate(GString *s, gsize len);
GString *g_string_erase(GString *s, gssize pos, gssize len);
guint g_string_replace(GString *s, const gchar *find, const gchar *replace, guint limit);
static inline void g_autoptr_cleanup_GString(GString **p) { if (*p) g_string_free(*p, TRUE); }

/* ---- GList ---- */
typedef struct GList {
    gpointer data;
    struct GList *next;
    struct GList *prev;
} GList;
GList *g_list_prepend(GList *l, gpointer data);
GList *g_list_append(GList *l, gpointer data);
GList *g_list_reverse(GList *l);
guint g_list_length(GList *l);
void g_list_free(GList *l);
void g_list_free_full(GList *l, GDestroyNotify free_func);
GList *g_list_sort(GList *l, GCompareFunc cmp);
GList *g_list_sort_with_data(GList *l, GCompareDataFunc cmp, gpointer user_data);
static inline void g_autoptr_cleanup_GList(GList **p) { if (*p) g_list_free(*p); }

/* ---- GArray ---- */
typedef struct GArray {
    gchar *data;
    guint len;
} GArray;
GArray *g_array_new(gboolean zero_terminated, gboolean clear, guint element_size);
GArray *g_array_sized_new(gboolean zero_terminated, gboolean clear, guint element_size, guint reserved);
GArray *g_array_append_vals(GArray *a, gconstpointer data, guint len);
GArray *g_array_set_size(GArray *a, guint len);
gchar *g_array_free(GArray *a, gboolean free_segment);
#define g_array_append_val(a, v) g_array_append_vals((a), &(v), 1)
#define g_array_index(a, T, i) (((T *)(void *)(a)->data)[(i)])

/* ---- GHashTable ---- */
typedef struct GHashTable GHashTable;
typedef struct GHashTableIter {
    GHashTable *table;
    gsize bucket;
    void *node, *next;
} GHashTableIter;
guint g_direct_hash(gconstpointer v);
gboolean g_direct_equal(gconstpointer a, gconstpointer b);
guint g_str_hash(gconstpointer v);
gboolean g_str_equal(gconstpointer a, gconstpointer b);
guint g_int_hash(gconstpointer v);
gboolean g_int_equal(gconstpointer a, gconstpointer b);
guint g_int64_hash(gconstpointer v);
gboolean g_int64_equal(gconstpointer a, gconstpointer b);
GHashTable *g_hash_table_new(GHashFunc hash, GEqualFunc equal);
GHashTable *g_hash_table_new_full(GHashFunc hash, GEqualFunc equal, GDestroyNotify key_destroy,
                                  GDestroyNotify value_destroy);
gboolean g_hash_table_insert(GHashTable *t, gpointer key, gpointer value);
gboolean g_hash_table_replace(GHashTable *t, gpointer key, gpointer value);
gboolean g_hash_table_add(GHashTable *t, gpointer key);
gboolean g_hash_table_contains(GHashTable *t, gconstpointer key);
gpointer g_hash_table_lookup(GHashTable *t, gconstpointer key);
gboolean g_hash_table_lookup_extended(GHashTable *t, gconstpointer key, gpointer *orig_key, gpointer *value);
gboolean g_hash_table_remove(GHashTable *t, gconstpointer key);
gboolean g_hash_table_steal(GHashTable *t, gconstpointer key);
void g_hash_table_remove_all(GHashTable *t);
void g_hash_table_steal_all(GHashTable *t);
guint g_hash_table_size(GHashTable *t);
void g_hash_table_destroy(GHashTable *t);
GHashTable *g_hash_table_ref(GHashTable *t);
void g_hash_table_unref(GHashTable *t);
GList *g_hash_table_get_keys(GHashTable *t);
GList *g_hash_table_get_values(GHashTable *t);
void g_hash_table_foreach(GHashTable *t, GHFunc func, gpointer user_data);
void g_hash_table_iter_init(GHashTableIter *it, GHashTable *t);
gboolean g_hash_table_iter_next(GHashTableIter *it, gpointer *key, gpointer *value);
void g_hash_table_iter_remove(GHashTableIter *it);
void g_hash_table_iter_steal(GHashTableIter *it);
static inline void g_autoptr_cleanup_GHashTable(GHashTable **p) { if (*p) g_hash_table_unref(*p); }

/* ---- GMutex (zero-initialised is unlocked, as in glib) ---- */
#ifdef __APPLE__
typedef struct GMutex {
    os_unfair_lock lock;
} GMutex;
static inline void g_mutex_init(GMutex *m) { m->lock = OS_UNFAIR_LOCK_INIT; }
static inline void g_mutex_clear(GMutex *m) { (void)m; }
static inline void g_mutex_lock(GMutex *m) { os_unfair_lock_lock(&m->lock); }
static inline void g_mutex_unlock(GMutex *m) { os_unfair_lock_unlock(&m->lock); }
static inline gboolean g_mutex_trylock(GMutex *m) { return os_unfair_lock_trylock(&m->lock); }
#else /* a zero-filled pthread mutex is an unlocked one, in glibc and bionic */
typedef struct GMutex {
    pthread_mutex_t lock;
} GMutex;
static inline void g_mutex_init(GMutex *m) { pthread_mutex_init(&m->lock, NULL); }
static inline void g_mutex_clear(GMutex *m) { (void)m; }
static inline void g_mutex_lock(GMutex *m) { pthread_mutex_lock(&m->lock); }
static inline void g_mutex_unlock(GMutex *m) { pthread_mutex_unlock(&m->lock); }
static inline gboolean g_mutex_trylock(GMutex *m) { return pthread_mutex_trylock(&m->lock) == 0; }
#endif

/* ---- time ---- */
gint64 g_get_monotonic_time(void);
gint64 g_get_real_time(void);

/* ---- GError (only ever NULL here: every caller passes NULL) ---- */
typedef struct GError {
    guint32 domain;
    gint code;
    gchar *message;
} GError;
void g_error_free(GError *e);
void g_clear_error(GError **e);

/* ---- GRegex (NSRegularExpression) ---- */
typedef struct GRegex GRegex;
typedef enum { G_REGEX_DEFAULT = 0, G_REGEX_CASELESS = 1 << 0, G_REGEX_MULTILINE = 1 << 1,
               G_REGEX_DOTALL = 1 << 2, G_REGEX_OPTIMIZE = 1 << 13 } GRegexCompileFlags;
typedef enum { G_REGEX_MATCH_DEFAULT = 0 } GRegexMatchFlags;
GRegex *g_regex_new(const gchar *pattern, gint compile_options, gint match_options, GError **error);
void g_regex_unref(GRegex *r);
gchar *g_regex_replace_literal(const GRegex *r, const gchar *string, gssize string_len, gint start_position,
                               const gchar *replacement, gint match_options, GError **error);
gboolean g_regex_match_simple(const gchar *pattern, const gchar *string, gint compile_options, gint match_options);

/* ---- messages ---- */
#define g_assert(e) do { if (!(e)) g_miniglib_assert_fail(#e, __FILE__, __LINE__); } while (0)
#define g_assert_not_reached() g_miniglib_assert_fail("not reached", __FILE__, __LINE__)
#define g_return_if_fail(e) do { if (!(e)) return; } while (0)
#define g_return_val_if_fail(e, v) do { if (!(e)) return (v); } while (0)
__attribute__((noreturn)) void g_miniglib_assert_fail(const char *what, const char *file, int line);
void g_warning(const gchar *fmt, ...) G_GNUC_PRINTF(1, 2);
void g_printerr(const gchar *fmt, ...) G_GNUC_PRINTF(1, 2);

#ifdef __cplusplus
}
#endif
#endif

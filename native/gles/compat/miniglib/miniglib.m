/*
 * mini-glib implementation (see glib.h beside it). Objective-C only for GRegex (NSRegularExpression).
 * Off Apple miniglib_portable.c compiles the rest of this file as C, and miniglib_regex.cpp is GRegex.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#ifdef __OBJC__
#import <Foundation/Foundation.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "glib.h"

/* ---------------------------------------------------------------- memory */

static void oom(gsize n)
{
    fprintf(stderr, "[miniglib] out of memory (%zu bytes)\n", (size_t)n);
    abort();
}
static gsize mul_or_die(gsize n, gsize size)
{
    gsize r;
    if (__builtin_mul_overflow(n, size, &r)) oom(SIZE_MAX);
    return r;
}
gpointer g_malloc(gsize n)
{
    if (!n) return NULL;
    void *p = malloc(n);
    if (!p) oom(n);
    return p;
}
gpointer g_malloc0(gsize n)
{
    if (!n) return NULL;
    void *p = calloc(1, n);
    if (!p) oom(n);
    return p;
}
gpointer g_malloc_n(gsize n, gsize size) { return g_malloc(mul_or_die(n, size)); }
gpointer g_malloc0_n(gsize n, gsize size) { return g_malloc0(mul_or_die(n, size)); }
gpointer g_realloc(gpointer p, gsize n)
{
    if (!n) {
        free(p);
        return NULL;
    }
    void *q = realloc(p, n);
    if (!q) oom(n);
    return q;
}
gpointer g_realloc_n(gpointer p, gsize n, gsize size) { return g_realloc(p, mul_or_die(n, size)); }
gpointer g_try_malloc(gsize n) { return n ? malloc(n) : NULL; }
gpointer g_try_malloc0(gsize n) { return n ? calloc(1, n) : NULL; }
gpointer g_try_malloc0_n(gsize n, gsize size)
{
    gsize r;
    if (__builtin_mul_overflow(n, size, &r)) return NULL;
    return g_try_malloc0(r);
}
void g_free(gpointer p) { free(p); }
gpointer g_memdup2(gconstpointer p, gsize n)
{
    if (!p || !n) return NULL;
    void *q = g_malloc(n);
    memcpy(q, p, n);
    return q;
}

/* ---------------------------------------------------------------- strings */

gchar *g_strdup(const gchar *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    gchar *d = g_malloc(n);
    memcpy(d, s, n);
    return d;
}
gchar *g_strdup_vprintf(const gchar *fmt, va_list ap)
{
    char *s = NULL;
    if (vasprintf(&s, fmt, ap) < 0 || !s) oom(0);
    return s;   /* malloc'd: g_free is free */
}
gchar *g_strdup_printf(const gchar *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    gchar *s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    return s;
}
gboolean g_str_has_prefix(const gchar *s, const gchar *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }
gboolean g_str_has_suffix(const gchar *s, const gchar *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}
gchar *g_strstr_len(const gchar *haystack, gssize len, const gchar *needle)
{
    if (len < 0) return strstr(haystack, needle);
    size_t nl = strlen(needle);
    if (!nl) return (gchar *)haystack;
    size_t hl = strnlen(haystack, (size_t)len);
    for (size_t i = 0; i + nl <= hl; i++) {
        if (!memcmp(haystack + i, needle, nl)) return (gchar *)haystack + i;
    }
    return NULL;
}

/* ---------------------------------------------------------------- GString */

static void gs_reserve(GString *s, gsize extra)
{
    gsize need = s->len + extra + 1;
    if (need <= s->allocated_len) return;
    gsize a = s->allocated_len ? s->allocated_len : 16;
    while (a < need) a *= 2;
    s->str = g_realloc(s->str, a);
    s->allocated_len = a;
}
GString *g_string_sized_new(gsize size)
{
    GString *s = g_new0(GString, 1);
    gs_reserve(s, size);
    s->str[0] = 0;
    return s;
}
GString *g_string_new_len(const gchar *init, gssize len)
{
    if (len < 0) return g_string_new(init);
    GString *s = g_string_sized_new((gsize)len);
    return g_string_append_len(s, init, len);
}
GString *g_string_new(const gchar *init)
{
    GString *s = g_string_sized_new(init ? strlen(init) : 0);
    if (init) g_string_append(s, init);
    return s;
}
gchar *g_string_free(GString *s, gboolean free_segment)
{
    gchar *r = NULL;
    if (!s) return NULL;
    if (free_segment) g_free(s->str);
    else r = s->str;
    g_free(s);
    return r;
}
GString *g_string_insert_len(GString *s, gssize pos, const gchar *val, gssize len)
{
    if (len < 0) len = (gssize)strlen(val);
    if (pos < 0 || (gsize)pos > s->len) pos = (gssize)s->len;
    /* val may point into s->str */
    gchar *tmp = NULL;
    if (val >= s->str && val < s->str + s->allocated_len) val = tmp = g_memdup2(val, (gsize)len);
    gs_reserve(s, (gsize)len);
    memmove(s->str + pos + len, s->str + pos, s->len - (gsize)pos);
    if (len) memcpy(s->str + pos, val, (size_t)len);
    s->len += (gsize)len;
    s->str[s->len] = 0;
    g_free(tmp);
    return s;
}
GString *g_string_append_len(GString *s, const gchar *val, gssize len) { return g_string_insert_len(s, -1, val, len); }
GString *g_string_append(GString *s, const gchar *val) { return g_string_insert_len(s, -1, val, -1); }
GString *g_string_insert(GString *s, gssize pos, const gchar *val) { return g_string_insert_len(s, pos, val, -1); }
GString *g_string_append_c(GString *s, gchar c)
{
    gs_reserve(s, 1);
    s->str[s->len++] = c;
    s->str[s->len] = 0;
    return s;
}
void g_string_append_vprintf(GString *s, const gchar *fmt, va_list ap)
{
    gchar *t = g_strdup_vprintf(fmt, ap);
    g_string_append(s, t);
    g_free(t);
}
void g_string_append_printf(GString *s, const gchar *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_string_append_vprintf(s, fmt, ap);
    va_end(ap);
}
GString *g_string_truncate(GString *s, gsize len)
{
    if (len < s->len) {
        s->len = len;
        s->str[len] = 0;
    }
    return s;
}
GString *g_string_erase(GString *s, gssize pos, gssize len)
{
    if (pos < 0 || (gsize)pos > s->len) return s;
    if (len < 0 || (gsize)(pos + len) > s->len) len = (gssize)(s->len - (gsize)pos);
    memmove(s->str + pos, s->str + pos + len, s->len - (gsize)(pos + len) + 1);
    s->len -= (gsize)len;
    return s;
}
guint g_string_replace(GString *s, const gchar *find, const gchar *replace, guint limit)
{
    size_t fl = strlen(find), rl = strlen(replace);
    guint n = 0;
    gsize pos = 0;
    while (limit == 0 || n < limit) {
        gchar *hit;
        if (fl) {
            hit = strstr(s->str + pos, find);
            if (!hit) break;
        } else {
            if (pos > s->len) break;
            hit = s->str + pos;
        }
        gsize at = (gsize)(hit - s->str);
        g_string_erase(s, (gssize)at, (gssize)fl);
        g_string_insert_len(s, (gssize)at, replace, (gssize)rl);
        pos = at + rl + (fl ? 0 : 1);
        n++;
    }
    return n;
}

/* ---------------------------------------------------------------- GList */

GList *g_list_prepend(GList *l, gpointer data)
{
    GList *n = g_new0(GList, 1);
    n->data = data;
    n->next = l;
    if (l) l->prev = n;
    return n;
}
GList *g_list_append(GList *l, gpointer data)
{
    GList *n = g_new0(GList, 1), *t = l;
    n->data = data;
    if (!l) return n;
    while (t->next) t = t->next;
    t->next = n;
    n->prev = t;
    return l;
}
GList *g_list_reverse(GList *l)
{
    GList *last = NULL;
    while (l) {
        last = l;
        l = l->next;
        last->next = last->prev;
        last->prev = l;
    }
    return last;
}
guint g_list_length(GList *l)
{
    guint n = 0;
    for (; l; l = l->next) n++;
    return n;
}
void g_list_free(GList *l)
{
    while (l) {
        GList *n = l->next;
        g_free(l);
        l = n;
    }
}
void g_list_free_full(GList *l, GDestroyNotify free_func)
{
    for (GList *i = l; i; i = i->next) free_func(i->data);
    g_list_free(l);
}
static GList *list_merge(GList *a, GList *b, GCompareDataFunc cmp, gpointer ud)
{
    GList head = {0}, *t = &head;
    while (a && b) {
        if (cmp(a->data, b->data, ud) <= 0) { t->next = a; a = a->next; }
        else { t->next = b; b = b->next; }
        t = t->next;
    }
    t->next = a ? a : b;
    return head.next;
}
static GList *list_sort(GList *l, GCompareDataFunc cmp, gpointer ud)
{
    if (!l || !l->next) return l;
    GList *slow = l, *fast = l->next;
    while (fast && fast->next) { slow = slow->next; fast = fast->next->next; }
    GList *b = slow->next;
    slow->next = NULL;
    return list_merge(list_sort(l, cmp, ud), list_sort(b, cmp, ud), cmp, ud);
}
GList *g_list_sort_with_data(GList *l, GCompareDataFunc cmp, gpointer user_data)
{
    l = list_sort(l, cmp, user_data);
    GList *prev = NULL;
    for (GList *i = l; i; i = i->next) { i->prev = prev; prev = i; }
    return l;
}
static gint cmp_nodata(gconstpointer a, gconstpointer b, gpointer f) { return ((GCompareFunc)f)(a, b); }
GList *g_list_sort(GList *l, GCompareFunc cmp) { return g_list_sort_with_data(l, cmp_nodata, (gpointer)cmp); }

/* ---------------------------------------------------------------- GArray */

typedef struct {
    GArray pub;
    guint elt, alloc;
    gboolean zero_term, clear;
} RealArray;
static void ga_reserve(RealArray *a, guint len)
{
    guint need = len + (a->zero_term ? 1 : 0);
    if (need <= a->alloc) return;
    guint n = a->alloc ? a->alloc : 8;
    while (n < need) n *= 2;
    a->pub.data = g_realloc(a->pub.data, mul_or_die(n, a->elt));
    if (a->clear || a->zero_term) memset(a->pub.data + (size_t)a->alloc * a->elt, 0, (size_t)(n - a->alloc) * a->elt);
    a->alloc = n;
}
GArray *g_array_sized_new(gboolean zero_terminated, gboolean clear, guint element_size, guint reserved)
{
    RealArray *a = g_new0(RealArray, 1);
    a->elt = element_size;
    a->zero_term = zero_terminated;
    a->clear = clear;
    ga_reserve(a, reserved);
    return &a->pub;
}
GArray *g_array_new(gboolean zero_terminated, gboolean clear, guint element_size)
{
    return g_array_sized_new(zero_terminated, clear, element_size, 0);
}
GArray *g_array_append_vals(GArray *ga, gconstpointer data, guint len)
{
    RealArray *a = (RealArray *)ga;
    ga_reserve(a, a->pub.len + len);
    memcpy(a->pub.data + (size_t)a->pub.len * a->elt, data, (size_t)len * a->elt);
    a->pub.len += len;
    if (a->zero_term) memset(a->pub.data + (size_t)a->pub.len * a->elt, 0, a->elt);
    return ga;
}
GArray *g_array_set_size(GArray *ga, guint len)
{
    RealArray *a = (RealArray *)ga;
    ga_reserve(a, len);
    if (len > a->pub.len && (a->clear || a->zero_term))
        memset(a->pub.data + (size_t)a->pub.len * a->elt, 0, (size_t)(len - a->pub.len) * a->elt);
    a->pub.len = len;
    if (a->zero_term) memset(a->pub.data + (size_t)len * a->elt, 0, a->elt);
    return ga;
}
gchar *g_array_free(GArray *ga, gboolean free_segment)
{
    RealArray *a = (RealArray *)ga;
    gchar *d = a->pub.data;
    if (free_segment) {
        g_free(d);
        d = NULL;
    }
    g_free(a);
    return d;
}

/* ---------------------------------------------------------------- GHashTable */

typedef struct HNode {
    gpointer key, value;
    guint hash;
    struct HNode *next;
} HNode;
struct GHashTable {
    HNode **buckets;
    gsize nbuckets;     /* power of two */
    guint size;
    int refs;
    GHashFunc hash;
    GEqualFunc equal;
    GDestroyNotify kdestroy, vdestroy;
};

guint g_direct_hash(gconstpointer v)
{
    uint64_t x = (uint64_t)(uintptr_t)v;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (guint)x;
}
gboolean g_direct_equal(gconstpointer a, gconstpointer b) { return a == b; }
guint g_str_hash(gconstpointer v)
{
    guint h = 5381;
    for (const unsigned char *p = v; *p; p++) h = (h << 5) + h + *p;
    return h;
}
gboolean g_str_equal(gconstpointer a, gconstpointer b) { return strcmp(a, b) == 0; }
guint g_int_hash(gconstpointer v) { return (guint) * (const gint *)v; }
gboolean g_int_equal(gconstpointer a, gconstpointer b) { return *(const gint *)a == *(const gint *)b; }
guint g_int64_hash(gconstpointer v)
{
    uint64_t x = *(const uint64_t *)v;
    return (guint)(x ^ (x >> 32));
}
gboolean g_int64_equal(gconstpointer a, gconstpointer b) { return *(const gint64 *)a == *(const gint64 *)b; }

GHashTable *g_hash_table_new_full(GHashFunc hash, GEqualFunc equal, GDestroyNotify key_destroy,
                                  GDestroyNotify value_destroy)
{
    GHashTable *t = g_new0(GHashTable, 1);
    t->nbuckets = 8;
    t->buckets = g_new0(HNode *, t->nbuckets);
    t->refs = 1;
    t->hash = hash ? hash : g_direct_hash;
    t->equal = equal;
    t->kdestroy = key_destroy;
    t->vdestroy = value_destroy;
    return t;
}
GHashTable *g_hash_table_new(GHashFunc hash, GEqualFunc equal) { return g_hash_table_new_full(hash, equal, NULL, NULL); }

static HNode **ht_find(GHashTable *t, gconstpointer key, guint h)
{
    HNode **pp = &t->buckets[h & (t->nbuckets - 1)];
    for (; *pp; pp = &(*pp)->next) {
        if ((*pp)->hash == h && (t->equal ? t->equal((*pp)->key, key) : (*pp)->key == key)) return pp;
    }
    return pp;
}
static void ht_grow(GHashTable *t)
{
    gsize n = t->nbuckets * 2;
    HNode **b = g_new0(HNode *, n);
    for (gsize i = 0; i < t->nbuckets; i++) {
        for (HNode *e = t->buckets[i], *next; e; e = next) {
            next = e->next;
            e->next = b[e->hash & (n - 1)];
            b[e->hash & (n - 1)] = e;
        }
    }
    g_free(t->buckets);
    t->buckets = b;
    t->nbuckets = n;
}
/* glib's g_hash_table_insert_node: replace swaps the key, insert keeps the old one (freeing the new one). */
static gboolean ht_insert(GHashTable *t, gpointer key, gpointer value, gboolean keep_new_key)
{
    guint h = t->hash(key);
    HNode **pp = ht_find(t, key, h);
    if (*pp) {
        HNode *e = *pp;
        if (keep_new_key) {
            if (t->kdestroy && e->key != key) t->kdestroy(e->key);
            e->key = key;
        } else if (t->kdestroy && e->key != key) {
            t->kdestroy(key);
        }
        if (t->vdestroy && e->value != value) t->vdestroy(e->value);
        e->value = value;
        return FALSE;
    }
    HNode *e = g_new(HNode, 1);
    e->key = key;
    e->value = value;
    e->hash = h;
    e->next = NULL;
    *pp = e;
    if (++t->size > t->nbuckets) ht_grow(t);
    return TRUE;
}
gboolean g_hash_table_insert(GHashTable *t, gpointer key, gpointer value) { return ht_insert(t, key, value, FALSE); }
gboolean g_hash_table_replace(GHashTable *t, gpointer key, gpointer value) { return ht_insert(t, key, value, TRUE); }
gboolean g_hash_table_add(GHashTable *t, gpointer key) { return ht_insert(t, key, key, TRUE); }
gboolean g_hash_table_contains(GHashTable *t, gconstpointer key) { return *ht_find(t, key, t->hash(key)) != NULL; }
gpointer g_hash_table_lookup(GHashTable *t, gconstpointer key)
{
    HNode *e = *ht_find(t, key, t->hash(key));
    return e ? e->value : NULL;
}
gboolean g_hash_table_lookup_extended(GHashTable *t, gconstpointer key, gpointer *orig_key, gpointer *value)
{
    HNode *e = *ht_find(t, key, t->hash(key));
    if (!e) return FALSE;
    if (orig_key) *orig_key = e->key;
    if (value) *value = e->value;
    return TRUE;
}
static void ht_free_node(GHashTable *t, HNode *e, gboolean notify)
{
    gpointer k = e->key, v = e->value;
    g_free(e);
    if (notify) {
        if (t->kdestroy) t->kdestroy(k);
        if (t->vdestroy) t->vdestroy(v);
    }
}
static gboolean ht_remove(GHashTable *t, gconstpointer key, gboolean notify)
{
    HNode **pp = ht_find(t, key, t->hash(key));
    HNode *e = *pp;
    if (!e) return FALSE;
    *pp = e->next;
    t->size--;
    ht_free_node(t, e, notify);
    return TRUE;
}
gboolean g_hash_table_remove(GHashTable *t, gconstpointer key) { return ht_remove(t, key, TRUE); }
gboolean g_hash_table_steal(GHashTable *t, gconstpointer key) { return ht_remove(t, key, FALSE); }
static void ht_clear(GHashTable *t, gboolean notify)
{
    /* Detach every node first: a destroy notifier may look at the table. */
    HNode **b = t->buckets;
    gsize n = t->nbuckets;
    t->buckets = g_new0(HNode *, n);
    t->size = 0;
    for (gsize i = 0; i < n; i++) {
        for (HNode *e = b[i], *next; e; e = next) {
            next = e->next;
            ht_free_node(t, e, notify);
        }
    }
    g_free(b);
}
void g_hash_table_remove_all(GHashTable *t) { ht_clear(t, TRUE); }
void g_hash_table_steal_all(GHashTable *t) { ht_clear(t, FALSE); }
guint g_hash_table_size(GHashTable *t) { return t->size; }
GHashTable *g_hash_table_ref(GHashTable *t)
{
    __atomic_fetch_add(&t->refs, 1, __ATOMIC_RELAXED);
    return t;
}
void g_hash_table_unref(GHashTable *t)
{
    if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL)) return;
    ht_clear(t, TRUE);
    g_free(t->buckets);
    g_free(t);
}
void g_hash_table_destroy(GHashTable *t)
{
    g_hash_table_remove_all(t);
    g_hash_table_unref(t);
}
GList *g_hash_table_get_keys(GHashTable *t)
{
    GList *l = NULL;
    for (gsize i = 0; i < t->nbuckets; i++)
        for (HNode *e = t->buckets[i]; e; e = e->next) l = g_list_prepend(l, e->key);
    return l;
}
GList *g_hash_table_get_values(GHashTable *t)
{
    GList *l = NULL;
    for (gsize i = 0; i < t->nbuckets; i++)
        for (HNode *e = t->buckets[i]; e; e = e->next) l = g_list_prepend(l, e->value);
    return l;
}
void g_hash_table_foreach(GHashTable *t, GHFunc func, gpointer user_data)
{
    for (gsize i = 0; i < t->nbuckets; i++)
        for (HNode *e = t->buckets[i]; e; e = e->next) func(e->key, e->value, user_data);
}
void g_hash_table_iter_init(GHashTableIter *it, GHashTable *t)
{
    it->table = t;
    it->bucket = 0;
    it->node = NULL;
    it->next = t->nbuckets ? t->buckets[0] : NULL;
}
gboolean g_hash_table_iter_next(GHashTableIter *it, gpointer *key, gpointer *value)
{
    GHashTable *t = it->table;
    HNode *e = it->next;
    while (!e) {
        if (++it->bucket >= t->nbuckets) {
            it->node = NULL;
            return FALSE;
        }
        e = t->buckets[it->bucket];
    }
    it->node = e;
    it->next = e->next;     /* taken now, so iter_remove of this node is safe */
    if (key) *key = e->key;
    if (value) *value = e->value;
    return TRUE;
}
static void iter_drop(GHashTableIter *it, gboolean notify)
{
    GHashTable *t = it->table;
    HNode *e = it->node;
    if (!e) return;
    HNode **pp = &t->buckets[it->bucket];
    while (*pp && *pp != e) pp = &(*pp)->next;
    if (!*pp) return;
    *pp = e->next;
    t->size--;
    it->node = NULL;
    ht_free_node(t, e, notify);
}
void g_hash_table_iter_remove(GHashTableIter *it) { iter_drop(it, TRUE); }
void g_hash_table_iter_steal(GHashTableIter *it) { iter_drop(it, FALSE); }

/* ---------------------------------------------------------------- time, errors, messages */

gint64 g_get_monotonic_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (gint64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
gint64 g_get_real_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (gint64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
void g_error_free(GError *e)
{
    if (!e) return;
    g_free(e->message);
    g_free(e);
}
void g_clear_error(GError **e)
{
    if (e && *e) {
        g_error_free(*e);
        *e = NULL;
    }
}
void g_miniglib_assert_fail(const char *what, const char *file, int line)
{
    fprintf(stderr, "[miniglib] %s:%d: assertion failed: %s\n", file, line, what);
    abort();
}
void g_warning(const gchar *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("** WARNING: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
void g_printerr(const gchar *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* ---------------------------------------------------------------- GRegex */

#ifdef __OBJC__
struct GRegex {
    void *re;   /* retained NSRegularExpression */
};
static void set_error(GError **error, NSError *err, const char *what)
{
    if (!error) return;
    GError *e = g_new0(GError, 1);
    e->code = (gint)err.code;
    e->message = g_strdup_printf("%s: %s", what, err.localizedDescription.UTF8String);
    *error = e;
}
GRegex *g_regex_new(const gchar *pattern, gint compile_options, gint match_options, GError **error)
{
    (void)match_options;
    @autoreleasepool {
        NSRegularExpressionOptions o = 0;
        if (compile_options & G_REGEX_CASELESS) o |= NSRegularExpressionCaseInsensitive;
        if (compile_options & G_REGEX_MULTILINE) o |= NSRegularExpressionAnchorsMatchLines;
        if (compile_options & G_REGEX_DOTALL) o |= NSRegularExpressionDotMatchesLineSeparators;
        NSError *err = nil;
        NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@(pattern) options:o error:&err];
        if (!re) {
            fprintf(stderr, "[miniglib] bad regex '%s': %s\n", pattern, err.localizedDescription.UTF8String);
            set_error(error, err, "g_regex_new");
            return NULL;
        }
        GRegex *r = g_new0(GRegex, 1);
        r->re = (void *)CFBridgingRetain(re);
        return r;
    }
}
void g_regex_unref(GRegex *r)
{
    if (!r) return;
    CFRelease(r->re);
    g_free(r);
}
gchar *g_regex_replace_literal(const GRegex *r, const gchar *string, gssize string_len, gint start_position,
                               const gchar *replacement, gint match_options, GError **error)
{
    (void)match_options;
    (void)error;
    @autoreleasepool {
        NSString *s = string_len < 0 ? [NSString stringWithUTF8String:string]
                                     : [[NSString alloc] initWithBytes:string length:(NSUInteger)string_len
                                                              encoding:NSUTF8StringEncoding];
        if (!s) return g_strdup(string);
        /* start_position is a byte offset; gles-host.c only ever passes 0. */
        NSUInteger start = start_position > 0 ? [[[NSString alloc] initWithBytes:string length:(NSUInteger)start_position
                                                                         encoding:NSUTF8StringEncoding] length] : 0;
        NSRegularExpression *re = (__bridge NSRegularExpression *)r->re;
        NSString *out = [re stringByReplacingMatchesInString:s options:0 range:NSMakeRange(start, s.length - start)
                                                withTemplate:[NSRegularExpression escapedTemplateForString:@(replacement)]];
        return g_strdup(out.UTF8String);
    }
}
gboolean g_regex_match_simple(const gchar *pattern, const gchar *string, gint compile_options, gint match_options)
{
    GRegex *r = g_regex_new(pattern, compile_options, match_options, NULL);
    if (!r) return FALSE;
    gboolean hit;
    @autoreleasepool {
        NSString *s = @(string);
        hit = [(__bridge NSRegularExpression *)r->re firstMatchInString:s options:0 range:NSMakeRange(0, s.length)] != nil;
    }
    g_regex_unref(r);
    return hit;
}
#endif /* __OBJC__ */

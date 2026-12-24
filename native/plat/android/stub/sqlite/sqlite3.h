// Stand-in until the Android build has SQLite (PURPLISH_SQLITE_DIR): what apprt/shared/store_server.cpp uses.
// Every database fails to open.
#pragma once
#include <stdio.h>

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef long long sqlite3_int64;
#define SQLITE_OK 0
#define SQLITE_ERROR 1
#define SQLITE_ROW 100
#define SQLITE_DONE 101
#define SQLITE_NULL 5
#define SQLITE_OPEN_READONLY 0x00000001
#define SQLITE_OPEN_FULLMUTEX 0x00010000
#define SQLITE_TRANSIENT ((void (*)(void*))(-1))

static inline int sqlite3_open_v2(const char* path, sqlite3** db, int flags, const char* vfs) {
    static int said;
    (void)path; (void)flags; (void)vfs;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[android] stub: built without SQLite: no database can be opened\n");
    *db = 0;
    return SQLITE_ERROR;
}
static inline const char* sqlite3_errmsg(sqlite3* db) { (void)db; return "built without SQLite"; }
static inline int sqlite3_close(sqlite3* db) { (void)db; return SQLITE_OK; }
static inline int sqlite3_prepare_v2(sqlite3* db, const char* sql, int n, sqlite3_stmt** st, const char** tail) {
    (void)db; (void)sql; (void)n; (void)tail;
    *st = 0;
    return SQLITE_ERROR;
}
static inline int sqlite3_step(sqlite3_stmt* s) { (void)s; return SQLITE_ERROR; }
static inline int sqlite3_finalize(sqlite3_stmt* s) { (void)s; return SQLITE_OK; }
static inline int sqlite3_bind_int(sqlite3_stmt* s, int i, int v) { (void)s; (void)i; (void)v; return SQLITE_ERROR; }
static inline int sqlite3_bind_int64(sqlite3_stmt* s, int i, sqlite3_int64 v) { (void)s; (void)i; (void)v; return SQLITE_ERROR; }
static inline int sqlite3_bind_text(sqlite3_stmt* s, int i, const char* v, int n, void (*d)(void*)) {
    (void)s; (void)i; (void)v; (void)n; (void)d;
    return SQLITE_ERROR;
}
static inline int sqlite3_column_type(sqlite3_stmt* s, int c) { (void)s; (void)c; return SQLITE_NULL; }
static inline int sqlite3_column_int(sqlite3_stmt* s, int c) { (void)s; (void)c; return 0; }
static inline sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* s, int c) { (void)s; (void)c; return 0; }
static inline double sqlite3_column_double(sqlite3_stmt* s, int c) { (void)s; (void)c; return 0; }
static inline const unsigned char* sqlite3_column_text(sqlite3_stmt* s, int c) { (void)s; (void)c; return 0; }

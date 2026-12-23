// See store_server.h. Page and purchase formats are the ones iOS 6's iTunesStoreUI / AppStoreUI / StoreServices parse
// (SUStructuredPage, SUItem, SSItemImageCollection, SULoadNetworkSectionsOperation, itunesstored's buyProduct reply).
#include "store_server.h"
#include "ipa_server.h"
#include "ipsw.h"
#include <sqlite3.h>
#include <zlib.h>
// Apple hosts read plists with CoreFoundation and draw with CoreGraphics; elsewhere plat/plist.h and
// store_server.art.inc. PURPLISH_SERVERS_PORTABLE builds the second form on the Mac, to compare the two.
#if defined(__APPLE__) && !defined(PURPLISH_SERVERS_PORTABLE)
#define SERVERS_CF 1
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#else
#include "plat/plist.h"
#endif
#include <ctype.h>
#include <limits.h>
#include <memory>
#include <stdlib.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::mutex g_mu;
std::string g_ipa_dir;

// ---- small helpers ----
std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '"') o += "&quot;";
        else o += c;
    }
    return o;
}
std::string num(long long v) { return std::to_string(v); }
std::string kv(const char* k, const std::string& v) { return "<key>" + std::string(k) + "</key><string>" + esc(v) + "</string>"; }
std::string ki(const char* k, long long v) { return "<key>" + std::string(k) + "</key><integer>" + num(v) + "</integer>"; }
std::string kb(const char* k, bool v) { return "<key>" + std::string(k) + "</key>" + (v ? "<true/>" : "<false/>"); }
std::string kr(const char* k, double v) { char b[32]; snprintf(b, sizeof b, "%.2f", v); return "<key>" + std::string(k) + "</key><real>" + b + "</real>"; }
const char* kPlistHead =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">";
std::string plist(const std::string& dict_body) { return std::string(kPlistHead) + "<dict>" + dict_body + "</dict></plist>\n"; }
void ok(StoreReply* r, const std::string& type, const std::string& body) { r->code = 200; r->type = type; r->body = body; }
void ok_plist(StoreReply* r, const std::string& body) { ok(r, "application/x-apple-plist", body); }
void ok_html(StoreReply* r, const std::string& body) { ok(r, "text/html; charset=utf-8", body); }

std::string query_get(const std::string& q, const std::string& key) {
    size_t p = 0;
    while (p <= q.size()) {
        size_t e = q.find('&', p);
        if (e == std::string::npos) e = q.size();
        std::string part = q.substr(p, e - p);
        size_t eq = part.find('=');
        if (part.substr(0, eq) == key) {
            std::string v = eq == std::string::npos ? "" : part.substr(eq + 1), o;
            for (size_t i = 0; i < v.size(); i++) {
                if (v[i] == '+') o += ' ';
                else if (v[i] == '%' && i + 2 < v.size()) { o += (char)strtol(v.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
                else o += v[i];
            }
            return o;
        }
        p = e + 1;
    }
    return "";
}
std::string url_enc(const std::string& s) {
    std::string o;
    char b[4];
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
        else if (c == ' ') o += '+';
        else { snprintf(b, sizeof b, "%%%02X", c); o += b; }
    }
    return o;
}
std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// The catalogue is a file from elsewhere: its ids name cache files only if they stay in the folder, and its URLs are
// fetched only if they are web URLs.
bool safe_name(const std::string& s) {
    return !s.empty() && s[0] != '.' && s.size() < 200 && s.find('/') == std::string::npos && s.find('\0') == std::string::npos;
}
bool web_url(const std::string& u) { return u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0; }

// ---- catalog ----
// Two sources: the IPAs in the Store folder (installable as they are), and the AppArchive catalog (catalog.db in the
// same folder, built by tools/store/prepdb.py from AppArchive's apps.db): ~24k bundles whose IPAs live on the
// Internet Archive. Their icons come from GitHub (AppArchiveIcons, 57 px); the IPA is proxied through /s/ipa/ on install.
struct Ver { std::string row, version, minv, size; };   // a catalog version (apps row)
struct App {
    long long id = 0;
    std::string title, artist, genre, bundle, version = "1.0", price = "Free", desc, whatsnew;
    double rating = 0.8;     // 0..1 (5 stars = 1)
    int ratings = 100;
    unsigned c1 = 0x3a7bd5, c2 = 0x00d2ff;   // generated icon colors
    std::string glyph;       // generated icon letter(s)
    std::string ipa;         // Store folder: installable file
    std::string url;         // catalog: IPA download URL (Internet Archive)
    std::string app_row;     // catalog: apps.id of the version offered (cache key)
    std::string icon_id;     // catalog: GitHub icon name
    std::string size_text, min_os;
    bool db = false;
    std::vector<Ver> versions;   // catalog: every version that runs on this iOS, newest first
    std::string released = "2026-11-20";
};

unsigned long long fnv(const std::string& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
    return h;
}
const unsigned kPal[][2] = {{0x2193b0, 0x6dd5ed}, {0xcc2b5e, 0x753a88}, {0x42275a, 0x734b6d}, {0xde6262, 0xffb88c},
                            {0x06beb6, 0x48b1bf}, {0xeb3349, 0xf45c43}, {0x1f4037, 0x99f2c8}, {0x4568dc, 0xb06ab3}};
void paint(App& a) {
    auto& p = kPal[fnv(a.bundle) % 8];
    a.c1 = p[0]; a.c2 = p[1];
    for (char c : a.title) if (isalnum((unsigned char)c)) { a.glyph = std::string(1, (char)toupper((unsigned char)c)); break; }
    if (a.glyph.empty()) a.glyph = "?";
}

struct IpaCache { time_t mtime = 0; off_t size = 0; bool okay = false; std::string bundle, version, title; std::vector<uint8_t> icon; };
std::map<std::string, IpaCache> g_ipas;   // path -> metadata (under g_mu)

// Installable apps: every .ipa in the store folder.
std::vector<App> ipa_apps(std::map<long long, std::vector<uint8_t>>* icons) {
    std::string dir;
    { std::lock_guard<std::mutex> lk(g_mu); dir = g_ipa_dir; }
    std::vector<App> v;
    if (dir.empty()) return v;
    DIR* dp = opendir(dir.c_str());
    if (!dp) return v;
    std::vector<std::string> files;
    while (dirent* e = readdir(dp)) {
        std::string n = e->d_name;
        if (n.size() > 4 && lower(n.substr(n.size() - 4)) == ".ipa" && n[0] != '.') files.push_back(dir + "/" + n);
    }
    closedir(dp);
    std::sort(files.begin(), files.end());
    for (auto& f : files) {
        struct stat st;
        if (stat(f.c_str(), &st) != 0) continue;
        IpaCache c;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_ipas.find(f);
            if (it != g_ipas.end() && it->second.mtime == st.st_mtime && it->second.size == st.st_size) c = it->second;
            else c.mtime = 0;
        }
        if (c.mtime == 0) {
            c.mtime = st.st_mtime;
            c.size = st.st_size;
            c.okay = ipa_read_info(f, &c.bundle, &c.version, &c.title, &c.icon);
            std::lock_guard<std::mutex> lk(g_mu);
            g_ipas[f] = c;
        }
        if (!c.okay) continue;
        App a;
        a.id = 500000000 + (long long)(fnv(c.bundle) % 400000000ULL);
        a.bundle = c.bundle;
        a.version = c.version;
        a.title = c.title.empty() ? c.bundle : c.title;
        a.artist = "Purplish Store";
        a.genre = "Utilities";
        a.ratings = 12;
        a.ipa = f;
        paint(a);
        a.glyph = a.title.substr(0, 1);
        a.desc = a.title + " is installable: it comes from the Store folder of the Purplish app (Files > Purplish > Store).";
        a.whatsnew = "Version " + a.version + ".";
        char d[16];
        struct tm tm;
        strftime(d, sizeof d, "%Y-%m-%d", gmtime_r(&st.st_mtime, &tm));
        a.released = d;
        if (icons && !c.icon.empty()) (*icons)[a.id] = c.icon;
        v.push_back(a);
    }
    return v;
}

// -- AppArchive catalog (sqlite) --
const long long kDbBase = 1000000000LL;   // adam id = kDbBase + store_bundles.id (IPA folder ids stay below 900M)
std::string g_db_path, g_cache_dir, g_bundled_db;       // under g_mu
int g_os = 999999;                        // guest iOS as a version key (6.1.4 -> 60104); set by store_set_os

int vkey(const std::string& s) {
    int a = 0, b = 0, c = 0;
    sscanf(s.c_str(), "%d.%d.%d", &a, &b, &c);
    return a * 10000 + b * 100 + c;
}
std::string vname(int k) {
    char b[24];
    if (k % 100) snprintf(b, sizeof b, "%d.%d.%d", k / 10000, k / 100 % 100, k % 100);
    else snprintf(b, sizeof b, "%d.%d", k / 10000, k / 100 % 100);
    return b;
}
const char* genre_name(int g) {
    switch (g) {
    case 6000: return "Business";  case 6001: return "Weather";      case 6002: return "Utilities";     case 6003: return "Travel";
    case 6004: return "Sports";    case 6005: return "Social Networking"; case 6006: return "Reference"; case 6007: return "Productivity";
    case 6008: return "Photo & Video"; case 6009: return "News";      case 6010: return "Navigation";    case 6011: return "Music";
    case 6012: return "Lifestyle"; case 6013: return "Health & Fitness"; case 6014: return "Games";     case 6015: return "Finance";
    case 6016: return "Entertainment"; case 6017: return "Education"; case 6018: return "Books";       case 6020: return "Medical";
    case 6021: return "Newsstand"; case 6022: return "Catalogs";     case 6023: return "Food & Drink";  case 6024: return "Shopping";
    }
    return "Other";
}
int genre_id(const std::string& name) {
    for (int g = 6000; g <= 6024; g++) if (name == genre_name(g)) return g;
    return 0;
}

sqlite3* catalog_db() {
    static std::mutex m;
    static sqlite3* db = nullptr;
    static std::string opened;
    std::string path;
    std::string bundled;
    { std::lock_guard<std::mutex> lk(g_mu); path = g_db_path; bundled = g_bundled_db; }
    // The catalog the app ships with, unless the Store folder holds a newer one (PURPLISH_STORE_DB always wins).
    if (!bundled.empty() && !getenv("PURPLISH_STORE_DB")) {
        struct stat own, b;
        if (stat(bundled.c_str(), &b) == 0 && (stat(path.c_str(), &own) != 0 || own.st_mtime < b.st_mtime)) path = bundled;
    }
    std::lock_guard<std::mutex> lk(m);
    if (db && opened == path) return db;
    struct stat st;
    if (path.empty() || stat(path.c_str(), &st) != 0) return nullptr;
    sqlite3* d = nullptr;
    if (sqlite3_open_v2(path.c_str(), &d, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        fprintf(stderr, "[store] catalog %s: %s\n", path.c_str(), d ? sqlite3_errmsg(d) : "open failed");
        if (d) sqlite3_close(d);
        return nullptr;
    }
    if (db) sqlite3_close(db);
    db = d;
    opened = path;
    fprintf(stderr, "[store] catalog %s (iOS %s)\n", path.c_str(), vname(g_os).c_str());
    return db;
}

struct Stmt {
    sqlite3_stmt* st = nullptr;
    Stmt(sqlite3* db, const char* sql) {
        if (db && sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
            fprintf(stderr, "[store] sql: %s\n", sqlite3_errmsg(db));
            st = nullptr;
        }
    }
    ~Stmt() { if (st) sqlite3_finalize(st); }
    std::string text(int c) { auto t = sqlite3_column_text(st, c); return t ? (const char*)t : ""; }
};

// store_bundles columns every list query selects, and the App they make (no version: lists do not need one).
#define BCOLS "b.id, b.bundleid, b.name, b.short, b.publisher, b.genreid, b.max_key, b.icon_id"
#define BFILTER "b.min_key <= ?1 AND (b.dev & 1) != 0"
App bundle_app(Stmt& s) {
    App a;
    a.db = true;
    a.id = kDbBase + sqlite3_column_int64(s.st, 0);
    a.bundle = s.text(1);
    a.title = s.text(2);
    std::string sh = s.text(3);
    if (a.title.empty()) a.title = sh.empty() ? a.bundle : sh;
    a.artist = s.text(4);
    if (a.artist.empty() || a.artist == "Unknown") a.artist = "Unknown Developer";
    a.genre = genre_name(sqlite3_column_int(s.st, 5));
    a.min_os = vname(sqlite3_column_int(s.st, 6));
    a.icon_id = s.text(7);
    a.version = "";
    a.rating = 0;
    a.ratings = 0;
    paint(a);
    return a;
}
// 2012 charts (tools/store/charts2012.py: store_charts, store_chart_score) when the catalog has them: chart apps
// show their 2012 name and an iOS 5/6-era icon.
bool has_charts() {
    sqlite3* db = catalog_db();
    if (!db) return false;
    Stmt s(db, "SELECT 1 FROM sqlite_master WHERE name = 'store_chart_score'");
    return s.st && sqlite3_step(s.st) == SQLITE_ROW;
}
std::string bcols(bool ch) {
    return ch ? "b.id, b.bundleid, COALESCE(s.name, b.name), b.short, b.publisher, b.genreid, b.max_key, COALESCE(s.icon, b.icon_id)" : BCOLS;
}
// store_popularity (tools/store/prepdb.py): versions the archive holds per bundle, a popularity proxy for apps
// outside the 2012 charts (best_rank is only coarse buckets of 100).
bool has_pop() {
    static int known = -1;
    if (known < 0) {
        sqlite3* db = catalog_db();
        if (!db) return false;
        Stmt s(db, "SELECT 1 FROM sqlite_master WHERE name = 'store_popularity'");
        known = s.st && sqlite3_step(s.st) == SQLITE_ROW;
    }
    return known == 1;
}
std::string bjoin(bool ch) {
    return std::string(ch ? " LEFT JOIN store_chart_score s ON s.bundle = b.id" : "") +
           (has_pop() ? " LEFT JOIN store_popularity p ON p.bundle = b.id" : "");
}
// Best known first: 2012 chart standing, then archive versions, then the catalog's rank bucket.
std::string rank_order() {
    return std::string(has_charts() ? "s.score IS NULL, s.score DESC, " : "") + (has_pop() ? "p.versions DESC, " : "") +
           "b.best_rank IS NULL, b.best_rank";
}

std::vector<App> db_list(const std::string& where_order, const std::function<void(sqlite3_stmt*)>& bind = nullptr) {
    std::vector<App> v;
    sqlite3* db = catalog_db();
    if (!db) return v;
    bool ch = has_charts();
    if (!ch && where_order.find("s.") != std::string::npos) return v;   // a chart query on a catalog without charts
    std::string sql = "SELECT " + bcols(ch) + " FROM store_bundles b" + bjoin(ch) + " WHERE " BFILTER + where_order;
    Stmt s(db, sql.c_str());
    if (!s.st) return v;
    sqlite3_bind_int(s.st, 1, g_os);
    if (bind) bind(s.st);
    while (sqlite3_step(s.st) == SQLITE_ROW) v.push_back(bundle_app(s));
    return v;
}
std::vector<App> db_top(bool games, int limit) {
    return db_list(std::string(" AND b.best_rank IS NOT NULL AND b.genreid ") + (games ? "= 6014" : "!= 6014") +
                   " ORDER BY b.best_rank LIMIT " + num(limit));
}
std::vector<App> db_made_for_os(int limit) {   // apps whose newest version needs this iOS major
    return db_list(" AND b.max_key >= " + num(g_os / 10000 * 10000) + " ORDER BY b.best_rank IS NULL, b.best_rank LIMIT " + num(limit));
}
std::vector<App> db_newest(int limit) {
    return db_list(" ORDER BY b.max_key DESC, b.best_rank IS NULL, b.best_rank LIMIT " + num(limit));
}
std::vector<App> db_genre(int g, int limit) {
    return db_list(" AND b.genreid = " + num(g) + " ORDER BY " + rank_order() + " LIMIT " + num(limit));
}
// From the 2012 charts (late Sep - Dec 2012). first: snapshot an app first charted in; the first is iOS 6's week.
std::vector<App> db_chart(const char* chart, int limit) {   // paid / free, by points over all snapshots
    return db_list(std::string(" AND b.id IN (SELECT bundle FROM store_charts WHERE chart = '") + chart + "') AND s.bundle IS NOT NULL"
                   " ORDER BY (SELECT SUM(101 - rank) FROM store_charts c WHERE c.bundle = b.id AND c.chart = '" + chart + "') DESC LIMIT " + num(limit));
}
std::vector<App> db_2012_new(int limit) {     // charted after iOS 6's launch week: the season's new releases
    return db_list(" AND s.first > (SELECT MIN(snapshot) FROM store_charts) ORDER BY s.score DESC LIMIT " + num(limit));
}
std::vector<App> db_2012_hot(int limit) { return db_list(" AND s.bundle IS NOT NULL ORDER BY s.score DESC LIMIT " + num(limit)); }
std::vector<App> db_2012_dated(int limit) { return db_list(" AND s.bundle IS NOT NULL ORDER BY s.first DESC, s.best LIMIT " + num(limit)); }
std::vector<App> db_2012_genre(bool games, int limit) {
    return db_list(std::string(" AND s.bundle IS NOT NULL AND b.genreid ") + (games ? "= 6014" : "!= 6014") + " ORDER BY s.score DESC LIMIT " + num(limit));
}
std::vector<App> db_featured() {   // the AppArchive staff picks for the newest list at or below this iOS
    return db_list(" AND b.id IN (SELECT bundle FROM store_featured WHERE os_key = (SELECT MAX(os_key) FROM store_featured WHERE os_key <= ?1))");
}
std::vector<App> db_search(const std::string& term) {
    std::string q, tok;
    auto flush = [&] { if (!tok.empty()) { q += (q.empty() ? "\"" : " AND \"") + tok + "\"*"; tok.clear(); } };
    for (unsigned char c : term) { if (isalnum(c) || c >= 0x80) tok += (char)c; else flush(); }
    flush();
    if (q.empty()) return {};
    std::vector<App> v;
    sqlite3* db = catalog_db();
    if (!db) return v;
    bool ch = has_charts();
    std::string sql = "SELECT " + bcols(ch) + " FROM search_fts f JOIN store_bundles b ON b.id = f.rowid" + bjoin(ch) +
                      " WHERE search_fts MATCH ?2 AND " BFILTER " ORDER BY " + std::string(ch ? "s.score IS NULL, s.score DESC, " : "") +
                      "b.best_rank IS NULL, b.best_rank, bm25(search_fts) LIMIT 50";   // best known first, like the hints
    Stmt s(db, sql.c_str());
    if (!s.st) return v;
    sqlite3_bind_int(s.st, 1, g_os);
    sqlite3_bind_text(s.st, 2, q.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(s.st) == SQLITE_ROW) v.push_back(bundle_app(s));
    return v;
}

// Typing suggestions: names that start with (or have a word starting with) what was typed, ranked: 2012 chart
// apps by chart points, then the catalog's rank. Prefix of the whole name first.
std::vector<App> db_hints(const std::string& term, int limit) {
    std::string t = lower(term);
    while (!t.empty() && t.back() == ' ') t.pop_back();
    if (t.empty()) return {};
    std::string q, tok;
    auto flush = [&] { if (!tok.empty()) { q += (q.empty() ? "\"" : " AND \"") + tok + "\"*"; tok.clear(); } };
    for (unsigned char c : t) { if (isalnum(c) || c >= 0x80) tok += (char)c; else flush(); }
    flush();
    if (q.empty()) return {};
    std::vector<App> v;
    sqlite3* db = catalog_db();
    if (!db) return v;
    bool ch = has_charts();
    std::string sql = "SELECT " + bcols(ch) + " FROM search_fts f JOIN store_bundles b ON b.id = f.rowid" + bjoin(ch) +
                      " WHERE search_fts MATCH ?2 AND " BFILTER " ORDER BY LOWER(" + std::string(ch ? "COALESCE(s.name, b.name)" : "b.name") +
                      ") LIKE ?3 DESC, " + (ch ? "s.score IS NULL, s.score DESC, " : "") + "b.best_rank IS NULL, b.best_rank LIMIT " + num(limit);
    Stmt s(db, sql.c_str());
    if (!s.st) return v;
    std::string like = t + "%";
    sqlite3_bind_int(s.st, 1, g_os);
    sqlite3_bind_text(s.st, 2, q.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s.st, 3, like.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(s.st) == SQLITE_ROW) v.push_back(bundle_app(s));
    return v;
}

bool version_less(const std::string& x, const std::string& y) {   // dotted, numeric parts
    size_t i = 0, j = 0;
    while (i < x.size() || j < y.size()) {
        long a = strtol(x.c_str() + i, nullptr, 10), b = strtol(y.c_str() + j, nullptr, 10);
        if (a != b) return a < b;
        i = x.find('.', i); j = y.find('.', j);
        i = i == std::string::npos ? x.size() : i + 1;
        j = j == std::string::npos ? y.size() : j + 1;
    }
    return false;
}

// One catalog app, with the newest version this iOS can run (version, size, download URL) and its version list.
bool db_app(long long id, App* out, const std::string& want_row = "") {
    sqlite3* db = catalog_db();
    if (!db || id <= kDbBase) return false;
    std::vector<App> v = db_list(" AND b.id = ?2", [&](sqlite3_stmt* st) { sqlite3_bind_int64(st, 2, id - kDbBase); });
    if (v.empty()) return false;
    App a = v[0];
    Stmt s(db, "SELECT id, version, minimumversion, size, download, min_key FROM apps "
               "WHERE LOWER(COALESCE(\"bundleid\",'')) = LOWER(?1) AND min_key <= ?2");
    if (!s.st) return false;
    sqlite3_bind_text(s.st, 1, a.bundle.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(s.st, 2, g_os);
    struct V { std::string row, version, minv, size, url; };
    std::vector<V> vs;   // only versions whose minimum iOS is this one or older
    while (sqlite3_step(s.st) == SQLITE_ROW) vs.push_back({s.text(0), s.text(1), s.text(2), s.text(3), s.text(4)});
    std::sort(vs.begin(), vs.end(), [](const V& x, const V& y) { return version_less(y.version, x.version); });
    size_t pick = 0;
    for (size_t i = 0; i < vs.size(); i++) if (!want_row.empty() && vs[i].row == want_row) pick = i;
    if (!vs.empty()) {
        a.app_row = vs[pick].row; a.version = vs[pick].version; a.min_os = vs[pick].minv; a.size_text = vs[pick].size; a.url = vs[pick].url;
    }
    for (auto& x : vs) a.versions.push_back({x.row, x.version, x.minv, x.size});
    a.desc = a.title + " by " + a.artist + ", from the AppArchive collection on the Internet Archive.";
    if (!vs.empty()) {
        a.desc += "\n\nRequires iOS " + a.min_os + " or later. Size " + a.size_text + ".\n\nVersions for iOS " + vname(g_os) + ":";
        size_t n = 0;
        for (auto& x : vs) {
            if (++n > 12) { a.desc += "\n…and " + num((long long)(vs.size() - 12)) + " more"; break; }
            a.desc += "\n" + x.version + " (iOS " + x.minv + ", " + x.size + ")";
        }
    }
    a.whatsnew = "Version " + a.version + ".";
    *out = a;
    return true;
}

// Any app by adam id: catalog range, else the Store folder.
bool find_app(long long id, App* out, std::map<long long, std::vector<uint8_t>>* icons = nullptr, const std::string& row = "") {
    if (id > kDbBase) return db_app(id, out, row);
    for (auto& a : ipa_apps(icons)) if (a.id == id) { *out = a; return true; }
    return false;
}

// -- host downloads (icons from GitHub, IPAs from the Internet Archive) --
bool http_get(const std::string& url, std::string* out) {
    std::string err;
    ipsw::DevPtr d = ipsw::open_http(url, &err);
    if (!d || d->size() > (64u << 20)) return false;
    out->resize((size_t)d->size());
    return out->empty() || d->read(0, &(*out)[0], out->size());
}
std::string cache_dir(const char* sub) {
    std::string d;
    { std::lock_guard<std::mutex> lk(g_mu); d = g_cache_dir; }
    if (d.empty()) return d;
    mkdir(d.c_str(), 0755);
    d += std::string("/") + sub;
    mkdir(d.c_str(), 0755);
    return d;
}
bool read_file(const std::string& p, std::string* out) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    char b[65536];
    size_t n;
    out->clear();
    while ((n = fread(b, 1, sizeof b, f)) > 0) out->append(b, n);
    fclose(f);
    return true;
}
// The app's 57 px icon from AppArchiveIcons (disk cache; empty = none).
std::string db_icon(const App& a) {
    if (!safe_name(a.icon_id)) return "";
    static std::mutex m;
    static std::map<std::string, time_t> failed;
    std::string dir = cache_dir("icons"), p = dir + "/" + a.icon_id + ".png", png;
    if (!dir.empty() && read_file(p, &png) && png.size() > 8) return png;
    {
        std::lock_guard<std::mutex> lk(m);
        auto it = failed.find(a.icon_id);
        if (it != failed.end() && time(nullptr) - it->second < 600) return "";
    }
    if (!http_get("https://raw.githubusercontent.com/olliemunday/AppArchiveIcons/main/icon57/" + a.icon_id + ".png", &png) ||
        png.size() < 8 || memcmp(png.data(), "\x89PNG", 4) != 0) {
        std::lock_guard<std::mutex> lk(m);
        failed[a.icon_id] = time(nullptr);
        return "";
    }
    if (!dir.empty()) {
        std::string tmp = p + ".part";
        if (FILE* f = fopen(tmp.c_str(), "wb")) { fwrite(png.data(), 1, png.size(), f); fclose(f); rename(tmp.c_str(), p.c_str()); }
    }
    return png;
}

// ---- generated artwork (PNG via CoreGraphics; cached) ----
std::map<std::string, std::string> g_png;   // url path -> PNG bytes (under g_mu)
#ifdef SERVERS_CF

CGColorRef rgb(CGColorSpaceRef cs, unsigned c, double a = 1) {
    CGFloat v[4] = {((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a};
    return CGColorCreate(cs, v);
}
struct Canvas {
    int w, h;
    CGColorSpaceRef cs;
    CGContextRef cg;
    Canvas(int w_, int h_) : w(w_), h(h_) {
        cs = CGColorSpaceCreateDeviceRGB();
        cg = CGBitmapContextCreate(nullptr, w, h, 8, 0, cs, kCGImageAlphaPremultipliedLast);
        CGContextSetShouldAntialias(cg, true);
    }
    ~Canvas() { CGContextRelease(cg); CGColorSpaceRelease(cs); }
    void gradient(unsigned top, unsigned bottom, CGRect r) {
        CGColorRef a = rgb(cs, top), b = rgb(cs, bottom);
        const void* cols[2] = {a, b};
        CFArrayRef arr = CFArrayCreate(nullptr, cols, 2, &kCFTypeArrayCallBacks);
        CGGradientRef g = CGGradientCreateWithColors(cs, arr, nullptr);
        CGContextDrawLinearGradient(cg, g, CGPointMake(0, CGRectGetMaxY(r)), CGPointMake(0, CGRectGetMinY(r)), 0);
        CGGradientRelease(g); CFRelease(arr); CGColorRelease(a); CGColorRelease(b);
    }
    void fill(unsigned c, double alpha = 1) { CGColorRef k = rgb(cs, c, alpha); CGContextSetFillColorWithColor(cg, k); CGColorRelease(k); }
    // Text centered on (cx, cy) (y from the top).
    void text(const std::string& s, double size, unsigned color, double cx, double cy, bool bold = true, double alpha = 1, bool left = false) {
        CFStringRef str = CFStringCreateWithCString(nullptr, s.c_str(), kCFStringEncodingUTF8);
        if (!str) return;
        CTFontRef font = CTFontCreateWithName(bold ? CFSTR("Helvetica-Bold") : CFSTR("Helvetica"), size, nullptr);
        CGColorRef col = rgb(cs, color, alpha);
        CFStringRef keys[2] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
        CFTypeRef vals[2] = {font, col};
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, (const void**)keys, (const void**)vals, 2, &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
        CFAttributedStringRef as = CFAttributedStringCreate(nullptr, str, attrs);
        CTLineRef line = CTLineCreateWithAttributedString(as);
        CGFloat asc, desc;
        double tw = CTLineGetTypographicBounds(line, &asc, &desc, nullptr);
        double x = left ? cx : cx - tw / 2;
        CGContextSetTextPosition(cg, x, h - cy - (asc - desc) / 2);
        CTLineDraw(line, cg);
        CFRelease(line); CFRelease(as); CFRelease(attrs); CGColorRelease(col); CFRelease(font); CFRelease(str);
    }
    std::string png() {
        CGImageRef img = CGBitmapContextCreateImage(cg);
        CFMutableDataRef d = CFDataCreateMutable(nullptr, 0);
        CGImageDestinationRef dst = CGImageDestinationCreateWithData(d, CFSTR("public.png"), 1, nullptr);
        std::string out;
        if (dst) {
            CGImageDestinationAddImage(dst, img, nullptr);
            if (CGImageDestinationFinalize(dst)) out.assign((const char*)CFDataGetBytePtr(d), (size_t)CFDataGetLength(d));
            CFRelease(dst);
        }
        CFRelease(d);
        CGImageRelease(img);
        return out;
    }
};
CGPathRef rounded(CGRect r, double rad) { return CGPathCreateWithRoundedRect(r, rad, rad, nullptr); }

// An app icon as iOS shows it: scaled to size and clipped to the rounded-square mask (corner radius 10/57 of the
// side, as SpringBoard's iOS 6 mask). The store shows server icons as they come, so they are masked here.
std::string mask_icon(const std::string& png_in, int size) {
    CFDataRef data = CFDataCreate(nullptr, (const UInt8*)png_in.data(), (CFIndex)png_in.size());
    CGImageSourceRef src = CGImageSourceCreateWithData(data, nullptr);
    CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, nullptr) : nullptr;
    std::string out;
    if (img) {
        Canvas c(size, size);
        CGContextSetInterpolationQuality(c.cg, kCGInterpolationHigh);
        CGPathRef p = rounded(CGRectMake(0, 0, size, size), size * 10.0 / 57.0);
        CGContextAddPath(c.cg, p);
        CGContextClip(c.cg);
        CGPathRelease(p);
        CGContextDrawImage(c.cg, CGRectMake(0, 0, size, size), img);
        out = c.png();
        CGImageRelease(img);
    }
    if (src) CFRelease(src);
    CFRelease(data);
    return out.empty() ? png_in : out;
}

std::string icon_png(const App& a, int size) {
    Canvas c(size, size);
    CGRect r = CGRectMake(0, 0, size, size);
    CGPathRef clip = rounded(r, size * 0.175);   // iOS 6 icon corner radius
    CGContextAddPath(c.cg, clip);
    CGContextClip(c.cg);
    CGPathRelease(clip);
    c.gradient(a.c2, a.c1, r);
    // iOS 6-era gloss: a soft light band over the top half.
    CGContextSaveGState(c.cg);
    CGContextAddEllipseInRect(c.cg, CGRectMake(-size * 0.5, size * 0.5, size * 2, size * 1.1));
    CGContextClip(c.cg);
    c.fill(0xffffff, 0.18);
    CGContextFillRect(c.cg, r);
    CGContextRestoreGState(c.cg);
    CGContextSetShadowWithColor(c.cg, CGSizeMake(0, -size * 0.02), size * 0.03, nullptr);
    c.text(a.glyph, size * 0.55, 0xffffff, size / 2.0, size / 2.0);
    return c.png();
}
#endif   // SERVERS_CF
// -- Period App Store listings: description and screenshot links from Apple's own App Store pages as the Wayback
// Machine saved them (tools/store/meta2012.py: store_meta, store_shots). Screenshots are fetched from the Wayback
// Machine when first shown and kept on disk.
struct Shot { std::string url; };
struct Review { std::string title, author, body; double stars = 0; };
struct Period {
    std::string desc, updated, size, seller, copyright, rated, requirements;
    double rating = -1;   // 0..5, -1 = unknown
    long long ratings = 0;
    std::vector<Shot> shots;
    std::vector<Review> reviews;
};

Period period_meta(const App& a) {
    Period L;
    sqlite3* db = catalog_db();
    if (!db || !a.db || a.id <= kDbBase) return L;
    {
        Stmt s(db, "SELECT description, rating, ratings, updated, size, seller, copyright, rated, requirements FROM store_meta WHERE bundle = ?1");
        if (s.st) {
            sqlite3_bind_int64(s.st, 1, a.id - kDbBase);
            if (sqlite3_step(s.st) == SQLITE_ROW) {
                L.desc = s.text(0);
                if (sqlite3_column_type(s.st, 1) != SQLITE_NULL) L.rating = sqlite3_column_double(s.st, 1);
                L.ratings = sqlite3_column_int64(s.st, 2);
                L.updated = s.text(3); L.size = s.text(4); L.seller = s.text(5); L.copyright = s.text(6);
                L.rated = s.text(7); L.requirements = s.text(8);
            }
        } else {   // catalog from before the info columns
            Stmt d(db, "SELECT description FROM store_meta WHERE bundle = ?1");
            if (!d.st) return L;   // no store_meta at all
            sqlite3_bind_int64(d.st, 1, a.id - kDbBase);
            if (sqlite3_step(d.st) == SQLITE_ROW) L.desc = d.text(0);
        }
    }
    {
        Stmt r(db, "SELECT title, stars, author, body FROM store_reviews WHERE bundle = ?1 ORDER BY pos");
        if (r.st) {
            sqlite3_bind_int64(r.st, 1, a.id - kDbBase);
            while (sqlite3_step(r.st) == SQLITE_ROW)
                L.reviews.push_back({r.text(0), r.text(2), r.text(3), sqlite3_column_double(r.st, 1)});
        }
    }
    Stmt s(db, "SELECT url FROM store_shots WHERE bundle = ?1 ORDER BY pos");
    if (!s.st) return L;
    sqlite3_bind_int64(s.st, 1, a.id - kDbBase);
    while (sqlite3_step(s.st) == SQLITE_ROW) L.shots.push_back({s.text(0)});
    return L;
}

#ifdef SERVERS_CF
// A period screenshot as the store shows it: portrait (landscape shots turned), at most 640 wide.
std::string period_shot_png(const Shot& sh) {
    std::string raw;
    if (!web_url(sh.url) || ipsw::http_fetch(sh.url, &raw, "PurplishStore/1.0") != 200 || raw.empty()) return "";
    CFDataRef data = CFDataCreate(nullptr, (const UInt8*)raw.data(), (CFIndex)raw.size());
    CGImageSourceRef src = CGImageSourceCreateWithData(data, nullptr);
    CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, nullptr) : nullptr;
    std::string out;
    if (img) {
        double iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
        bool land = iw > ih;
        double pw = land ? ih : iw, ph = land ? iw : ih, k = pw > 640 ? 640 / pw : 1;
        Canvas c((int)lround(pw * k), (int)lround(ph * k));
        CGContextSetInterpolationQuality(c.cg, kCGInterpolationHigh);
        if (land) {   // turned a quarter anticlockwise: the image's top faces left, as the store shows landscape shots
            CGContextTranslateCTM(c.cg, 0, c.h);
            CGContextRotateCTM(c.cg, -M_PI / 2);
            CGContextDrawImage(c.cg, CGRectMake(0, 0, c.h, c.w), img);
        } else CGContextDrawImage(c.cg, CGRectMake(0, 0, c.w, c.h), img);
        out = c.png();
        CGImageRelease(img);
    }
    if (src) CFRelease(src);
    CFRelease(data);
    return out;
}

std::string shot_png(const App& a, int n) {
    int w = 640, h = 920;
    Canvas c(w, h);
    c.gradient(a.c1, a.c2, CGRectMake(0, 0, w, h));
    c.fill(0xffffff, 0.12);
    for (int i = 0; i < 4; i++) {   // a few content cards
        CGPathRef p = rounded(CGRectMake(40, h - 260 - i * 160, w - 80, 130), 16);
        CGContextAddPath(c.cg, p); CGContextFillPath(c.cg); CGPathRelease(p);
    }
    static const char* cap[] = {"Simple.", "Beautiful.", "Yours."};
    c.text(a.title, 52, 0xffffff, w / 2.0, 120);
    c.text(cap[n % 3], 36, 0xffffff, w / 2.0, 190, false, 0.85);
    return c.png();
}
std::string banner_png(const App& a, int n, const std::vector<uint8_t>* own_icon) {
    int w = 640, h = 270;
    Canvas c(w, h);
    c.gradient(a.c1, a.c2, CGRectMake(0, 0, w, h));
    for (int i = 0; i < 5; i++) {   // light rays
        c.fill(0xffffff, 0.05 + 0.02 * i);
        CGContextFillEllipseInRect(c.cg, CGRectMake(w - 320 + i * 30 - n * 15, -120 + i * 20, 360, 360));
    }
    std::string ic = own_icon ? std::string(own_icon->begin(), own_icon->end()) : icon_png(a, 150);
    CFDataRef d = CFDataCreate(nullptr, (const UInt8*)ic.data(), (CFIndex)ic.size());
    CGDataProviderRef dp = CGDataProviderCreateWithCFData(d);
    CGImageRef img = CGImageCreateWithPNGDataProvider(dp, nullptr, true, kCGRenderingIntentDefault);
    if (!img && own_icon) {   // CgBI (Xcode-crushed) icons do not decode on the host: use the generated one
        CGDataProviderRelease(dp); CFRelease(d);
        ic = icon_png(a, 150);
        d = CFDataCreate(nullptr, (const UInt8*)ic.data(), (CFIndex)ic.size());
        dp = CGDataProviderCreateWithCFData(d);
        img = CGImageCreateWithPNGDataProvider(dp, nullptr, true, kCGRenderingIntentDefault);
    }
    CGContextSaveGState(c.cg);
    CGPathRef p = rounded(CGRectMake(w - 200, 60, 150, 150), 26);
    CGContextSetShadowWithColor(c.cg, CGSizeMake(0, -4), 10, nullptr);
    CGContextAddPath(c.cg, p); c.fill(0x000000, 0.3); CGContextFillPath(c.cg);
    CGContextAddPath(c.cg, p); CGContextClip(c.cg);
    CGContextDrawImage(c.cg, CGRectMake(w - 200, 60, 150, 150), img);
    CGContextRestoreGState(c.cg);
    CGPathRelease(p); CGImageRelease(img); CGDataProviderRelease(dp); CFRelease(d);
    c.text(a.title, 46, 0xffffff, 40, 100, true, 1, true);
    c.text(a.genre, 26, 0xffffff, 40, 150, false, 0.85, true);
    c.text(a.price == "Free" ? "FREE" : a.price, 26, 0xffffff, 40, 200, true, 0.95, true);
    return c.png();
}

#endif   // SERVERS_CF
// Tab bar glyphs: alpha masks (the tab bar tints them). 60x60 = 30 pt @2x.
// Apple's own tab art, read at run time from an older firmware on this machine (iOS 2-4 App Stores carry it; from
// iOS 5 it came from Apple's servers, so 6.x has none). Never bundled. These PNGs are Xcode-crushed (CgBI: raw
// deflate, BGRA premultiplied), which ImageIO on the host refuses, so they are decoded here.
#ifdef SERVERS_CF
CGImageRef cgbi_image(const std::string& path, CGRect* ink = nullptr) {
    std::string d;
    if (!read_file(path, &d) || d.size() < 8 || memcmp(d.data(), "\x89PNG", 4) != 0) return nullptr;
    uint32_t w = 0, h = 0;
    std::string idat;
    bool cgbi = false;
    for (size_t i = 8; i + 12 <= d.size();) {
        uint32_t n = ((uint8_t)d[i] << 24) | ((uint8_t)d[i + 1] << 16) | ((uint8_t)d[i + 2] << 8) | (uint8_t)d[i + 3];
        std::string t = d.substr(i + 4, 4);
        if (i + 12 + n > d.size()) break;
        const char* b = d.data() + i + 8;
        if (t == "CgBI") cgbi = true;
        if (t == "IHDR") { w = ((uint8_t)b[0] << 24) | ((uint8_t)b[1] << 16) | ((uint8_t)b[2] << 8) | (uint8_t)b[3];
                           h = ((uint8_t)b[4] << 24) | ((uint8_t)b[5] << 16) | ((uint8_t)b[6] << 8) | (uint8_t)b[7];
                           if (b[8] != 8 || b[9] != 6) return nullptr; }   // 8-bit RGBA only
        if (t == "IDAT") idat.append(b, n);
        i += 12 + n;
    }
    if (!w || !h || w > 512 || h > 512) return nullptr;
    size_t stride = (size_t)w * 4;
    std::vector<uint8_t> raw((stride + 1) * h);
    z_stream z = {};
    if ((cgbi ? inflateInit2(&z, -15) : inflateInit(&z)) != Z_OK) return nullptr;
    z.next_in = (Bytef*)idat.data(); z.avail_in = (uInt)idat.size();
    z.next_out = raw.data(); z.avail_out = (uInt)raw.size();
    int zr = inflate(&z, Z_FINISH);
    inflateEnd(&z);
    if (zr != Z_STREAM_END) return nullptr;
    std::vector<uint8_t> px(stride * h);
    for (uint32_t y = 0; y < h; y++) {   // PNG unfilter, 4 bytes a pixel
        const uint8_t* src = &raw[y * (stride + 1)];
        uint8_t* row = &px[y * stride];
        const uint8_t* up = y ? &px[(y - 1) * stride] : nullptr;
        for (size_t x = 0; x < stride; x++) {
            int a = x >= 4 ? row[x - 4] : 0, b = up ? up[x] : 0, c = (x >= 4 && up) ? up[x - 4] : 0, v = src[1 + x];
            switch (src[0]) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: { int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c);
                      v += (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c; break; }
            }
            row[x] = (uint8_t)v;
        }
    }
    if (cgbi) for (size_t i = 0; i < px.size(); i += 4) std::swap(px[i], px[i + 2]);   // BGRA -> RGBA
    if (ink) {   // bounds of the visible pixels (y up, as CG draws)
        int x0 = (int)w, y0 = (int)h, x1 = -1, y1 = -1;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                if (px[y * stride + x * 4 + 3] > 20) { x0 = std::min(x0, (int)x); x1 = std::max(x1, (int)x); y0 = std::min(y0, (int)y); y1 = std::max(y1, (int)y); }
        *ink = x1 < 0 ? CGRectMake(0, 0, w, h) : CGRectMake(x0, (double)h - 1 - y1, x1 - x0 + 1, y1 - y0 + 1);
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CFDataRef data = CFDataCreate(nullptr, px.data(), (CFIndex)px.size());
    CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
    CGImageRef img = CGImageCreate(w, h, 8, 32, stride, cs,
                                   (CGBitmapInfo)(cgbi ? kCGImageAlphaPremultipliedLast : kCGImageAlphaLast), dp, nullptr, true,
                                   kCGRenderingIntentDefault);
    CGDataProviderRelease(dp); CFRelease(data); CGColorSpaceRelease(cs);
    return img;
}
#endif   // SERVERS_CF
std::string system_tab_dir() {   // first firmware here whose App Store has the art
    static std::mutex m;
    static std::string found, searched_in;
    std::string base;
    { std::lock_guard<std::mutex> lk(g_mu); base = g_ipa_dir; }
    if (const char* e = getenv("PURPLISH_STORE_TABS"); e && *e) return e;
    size_t sl = base.rfind('/');
    if (sl == std::string::npos) return "";
    base = base.substr(0, sl);   // .../Purplish (packages live beside the Store folder)
    std::lock_guard<std::mutex> lk(m);
    if (searched_in == base) return found;
    searched_in = base;
    found.clear();
    std::vector<std::string> pk;
    if (DIR* dp = opendir(base.c_str())) {
        while (dirent* e = readdir(dp)) if (e->d_name[0] != '.') pk.push_back(e->d_name);
        closedir(dp);
    }
    std::sort(pk.rbegin(), pk.rend());   // newest iOS first (ios4.3.5 before ios3)
    for (auto& n : pk) {
        std::string a = base + "/" + n + "/rootfs/Applications/AppStore.app";
        struct stat st;
        if (stat((a + "/TopApps.png").c_str(), &st) == 0 && stat((a + "/Featured.png").c_str(), &st) == 0) { found = a; break; }
    }
    if (!found.empty()) fprintf(stderr, "[store] tab art from %s\n", found.c_str());
    return found;
}
#ifdef SERVERS_CF
// v: d (tab bar), s (selected: blue), m (More list), ms (More list, selected).
std::string system_tab_png(const std::string& name, const std::string& v) {
    const char* f = name == "featured" ? "Featured" : name == "charts" ? "TopApps" : name == "search" ? "Search"
                  : name == "updates" ? "Updates" : nullptr;
    std::string dir = system_tab_dir();
    if (!f || dir.empty()) return "";
    std::string file = (v == "m" || v == "ms" ? "MoreList" : "") + std::string(f) + (v == "s" || v == "ms" ? "Selected" : "");
    CGImageRef img = cgbi_image(dir + "/" + file + ".png");
    if (!img) return "";
    // As it is (1x, the size iOS 4 showed it at and the size the iOS 6 store's own art had), re-encoded as a plain PNG.
    size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    Canvas c((int)w, (int)h);
    CGContextDrawImage(c.cg, CGRectMake(0, 0, w, h), img);
    CGImageRelease(img);
    return c.png();
}

std::string tab_png(const std::string& name, const std::string& v) {
    if (std::string sys = system_tab_png(name, v); !sys.empty()) return sys;
    // Drawn (Genius, or no old firmware here) in a 60 unit box, out at 1x: 30 px in the bar, 24 px in the More list.
    // Coloured like Apple's prerendered art, which the store shows as it is.
    bool more = v == "m" || v == "ms";
    int s = 60, px = more ? 24 : 30;
    Canvas c(px, px);
    CGContextRef g = c.cg;
    CGContextScaleCTM(g, px / 60.0, px / 60.0);
    c.fill(0x000000);
    CGContextSetStrokeColorWithColor(g, CGColorGetConstantColor(kCGColorBlack));
    CGContextTranslateCTM(g, 0, s);
    CGContextScaleCTM(g, 1, -1);   // y down from here
    auto star = [&](double cx, double cy, double ro, double ri) {
        CGMutablePathRef p = CGPathCreateMutable();
        for (int i = 0; i < 10; i++) {
            double ang = -M_PI / 2 + i * M_PI / 5, rad = (i % 2) ? ri : ro;
            double x = cx + rad * cos(ang), y = cy + rad * sin(ang);
            if (i == 0) CGPathMoveToPoint(p, nullptr, x, y); else CGPathAddLineToPoint(p, nullptr, x, y);
        }
        CGPathCloseSubpath(p);
        CGContextAddPath(g, p); CGContextFillPath(g); CGPathRelease(p);
    };
    if (name == "featured") {   // two crossed spotlight beams, each a cone from a point at the bottom to a lit ellipse
        auto beam = [&](double ax, double ay, double cx, double cy, double rx, double ry, double rot, bool cut) {
            CGMutablePathRef p = CGPathCreateMutable();
            CGAffineTransform t = CGAffineTransformRotate(CGAffineTransformMakeTranslation(cx, cy), rot);
            CGPathAddEllipseInRect(p, &t, CGRectMake(-rx, -ry, 2 * rx, 2 * ry));
            // Stylised like Apple's: a narrow cone into the middle of the lit disc.
            CGPoint l = CGPointApplyAffineTransform(CGPointMake(-rx * 0.42, ry * 0.2), t),
                    r = CGPointApplyAffineTransform(CGPointMake(rx * 0.42, ry * 0.2), t);
            CGPathMoveToPoint(p, nullptr, ax, ay); CGPathAddLineToPoint(p, nullptr, l.x, l.y);
            CGPathAddLineToPoint(p, nullptr, r.x, r.y); CGPathCloseSubpath(p);
            if (cut) {   // a thin gap where this beam crosses the other one
                CGContextSetBlendMode(g, kCGBlendModeClear);
                CGContextSetLineWidth(g, 3);
                CGContextAddPath(g, p); CGContextStrokePath(g);
                CGContextSetBlendMode(g, kCGBlendModeNormal);
            }
            CGContextAddPath(g, p); CGContextFillPath(g); CGPathRelease(p);
        };
        beam(26, 55, 44, 22, 13, 6, -0.12, false);   // back beam, to the upper right
        beam(35, 55, 17, 14, 15, 7, -0.18, true);    // front beam, to the upper left
    } else if (name == "charts") {   // star
        star(30, 32, 28, 11.5);
    } else if (name == "genius") {   // atom
        CGContextSetLineWidth(g, 5);
        for (int i = 0; i < 3; i++) {
            CGContextSaveGState(g);
            CGContextTranslateCTM(g, 30, 30);
            CGContextRotateCTM(g, i * M_PI / 3);
            CGContextStrokeEllipseInRect(g, CGRectMake(-27, -10, 54, 20));
            CGContextRestoreGState(g);
        }
        CGContextFillEllipseInRect(g, CGRectMake(23, 23, 14, 14));
    } else if (name == "search") {   // magnifier
        CGContextSetLineWidth(g, 6);
        CGContextStrokeEllipseInRect(g, CGRectMake(8, 6, 32, 32));
        CGContextSetLineWidth(g, 9);
        CGContextSetLineCap(g, kCGLineCapRound);
        CGContextMoveToPoint(g, 37, 36);
        CGContextAddLineToPoint(g, 51, 51);
        CGContextStrokePath(g);
    } else {   // updates: down arrow in a ring
        CGContextSetLineWidth(g, 5);
        CGContextStrokeEllipseInRect(g, CGRectMake(5, 5, 50, 50));
        CGContextFillRect(g, CGRectMake(25, 14, 10, 17));
        CGContextMoveToPoint(g, 15, 29); CGContextAddLineToPoint(g, 45, 29); CGContextAddLineToPoint(g, 30, 46); CGContextClosePath(g);
        CGContextFillPath(g);
    }
    // Colour the shape: source-in keeps its alpha. Stops sampled from Apple's TopApps art.
    CGContextSaveGState(g);
    CGContextSetBlendMode(g, kCGBlendModeSourceIn);
    CGContextSetFillColorWithColor(g, CGColorGetConstantColor(kCGColorBlack));
    struct Stop { double at; unsigned rgb; };
    std::vector<Stop> st;
    if (v == "s") st = {{0, 0xd1e6f4}, {0.25, 0xb7cff2}, {0.45, 0x9dc0ee}, {0.6, 0x84b5ec}, {0.72, 0x57a3e9}, {0.85, 0x329de9}, {1, 0x38aff0}};
    else if (v == "m") st = {{0, 0x343434}, {1, 0x343434}};
    else if (v == "ms") st = {{0, 0xffffff}, {1, 0xffffff}};
    else st = {{0, 0xababab}, {0.5, 0x929292}, {1, 0x6c6c6c}};
    std::vector<CGFloat> comps, locs;
    for (auto& x : st) {
        comps.insert(comps.end(), {((x.rgb >> 16) & 255) / 255.0, ((x.rgb >> 8) & 255) / 255.0, (x.rgb & 255) / 255.0, 1.0});
        locs.push_back(x.at);
    }
    CGGradientRef gr = CGGradientCreateWithColorComponents(c.cs, comps.data(), locs.data(), locs.size());
    CGContextDrawLinearGradient(g, gr, CGPointMake(0, 2), CGPointMake(0, 58), kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGGradientRelease(gr);
    CGContextRestoreGState(g);
    return c.png();
}

#else
#include "store_server.art.inc"
#endif   // SERVERS_CF

std::string cached_png(const std::string& key, const std::function<std::string()>& make) {
    { std::lock_guard<std::mutex> lk(g_mu); auto it = g_png.find(key); if (it != g_png.end()) return it->second; }
    std::string p = make();
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_png.size() > 400) g_png.clear();
    g_png[key] = p;
    return p;
}

// ---- store item dictionaries ----
std::string price_display(const App& a) { return a.price == "Free" ? "FREE" : a.price; }
std::string pretty_date(const std::string& ymd) {
    static const char* m[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int y = 2026, mo = 1, d = 1;
    sscanf(ymd.c_str(), "%d-%d-%d", &y, &mo, &d);
    char b[32];
    snprintf(b, sizeof b, "%s %02d, %d", m[(mo - 1) % 12], d, y);
    return b;
}
long long price_cents(const App& a) { return a.price == "Free" ? 0 : (long long)llround(atof(a.price.c_str() + 1) * 1000); }
long long ext_version(const App& a) { return (long long)(fnv(a.bundle + "/" + a.version) % 900000000ULL) + 1; }
std::string buy_params(const App& a) {
    return "productType=C&salableAdamId=" + num(a.id) + "&pricingParameters=STDQ&price=" + num(price_cents(a)) +
           "&appExtVrsId=" + num(ext_version(a)) + (a.db && !a.app_row.empty() ? "&appRow=" + a.app_row : "");
}

std::string artwork(const std::string& kind, const std::string& variant_dicts) {
    return "<dict>" + kv("image-type", kind) + variant_dicts + "</dict>";
}
std::string variant(const char* name, const std::string& url, int w, int h, bool shine) {
    return "<key>" + std::string(name) + "</key><dict>" + kv("url", url) + ki("box-width", w) + ki("box-height", h) + kb("needs-shine", shine) + "</dict>";
}

std::string item_dict(const App& a, const std::string& base, bool full) {
    std::string id = num(a.id), page = base + "/s/app/" + id;
    std::string s = "<dict>";
    s += kv("type", "software") + ki("item-id", a.id) + kv("title", a.title) + kv("artist-name", a.artist) + kv("company", a.artist);
    s += kv("bundle-id", a.bundle) + kv("version", a.version) + ki("version-external-identifier", ext_version(a));
    s += kv("genre-name", a.genre) + kv("release-date", a.released + " 08:00:00 +0000") + kv("release-date-string", pretty_date(a.released));
    s += kr("average-user-rating", a.rating) + ki("user-rating-count", a.ratings);
    s += kv("copyright", "© 2026 " + a.artist) + kv("url", page) + kv("url-page-type", "software") + kv("software-type", "iphone");
    s += "<key>rating</key><dict>" + kv("label", "4+") + ki("rank", 100) + kv("system", "itunes-games") + "</dict>";
    s += "<key>artwork-urls</key><array>";
    s += artwork("software-icon", variant("default", base + "/s/img/icon/" + id + ".png", 114, 114, false) +
                                      variant("thumbnail", base + "/s/img/icon/" + id + "-57.png", 57, 57, false));
    Period L;
    if (full && a.db) L = period_meta(a);
    for (size_t i = 0; i < L.shots.size(); i++)
        s += artwork("screenshot", variant("default", base + "/s/img/shot/" + id + "-" + num((long long)i) + ".png", 320, 460, false) +
                                       variant("thumbnail", base + "/s/img/shot/" + id + "-" + num((long long)i) + ".png", 160, 230, false));
    if (full && !a.db)
        for (int i = 0; i < 3; i++)
            s += artwork("screenshot", variant("default", base + "/s/img/shot/" + id + "-" + num(i) + ".png", 320, 460, false) +
                                           variant("thumbnail", base + "/s/img/shot/" + id + "-" + num(i) + ".png", 160, 230, false));
    s += "</array>";
    if (full) {
        std::string text = a.desc;
        if (!L.desc.empty()) {   // the period App Store description, then which builds the archive has
            size_t v = a.desc.find("\n\nRequires iOS");
            text = L.desc + (v == std::string::npos ? "" : a.desc.substr(v));
        }
        s += "<key>description</key><dict>" + kv("text", text) + "</dict>" + kv("description-title", "Description");
    }
    std::string bp = buy_params(a);
    s += "<key>store-offers</key><dict><key>STDQ</key><dict>" + ki("price", price_cents(a)) + kv("price-display", price_display(a)) +
         kv("action-display-name", a.price == "Free" ? "FREE" : a.price) + kv("buy-params", bp) + "</dict></dict>";
    s += "</dict>";
    return s;
}

// ---- pages ----
std::string tab(const char* ident, const char* title, const char* canon, const std::string& url, const std::string& base, const std::string& extra = "") {
    // 1x art and no "@2x" in the name: the store shows downloaded tab images at one pixel a point.
    std::string ic = base + "/s/img/tab/" + ident + ".png";
    return "<dict>" + kv("identifier", ident) + kv("title", title) + kv("canonical-name", canon) + kv("url", url) +
           "<key>artwork-urls</key><array>" +
           // One URL per variant: the store keys its downloads by URL, so shared URLs leave only the last variant saved.
           artwork("tab-bar-item", variant("default", ic + "?v=d", 30, 30, false) + variant("selected", ic + "?v=s", 30, 30, false) +
                                       variant("more-list", ic + "?v=m", 30, 30, false) + variant("more-list-selected", ic + "?v=ms", 30, 30, false)) +
           "</array>" + extra + "</dict>";
}
std::string sections(const std::string& base, long long version) {
    std::string search_field = "<key>search-field</key><dict>" + kv("placeholder", "Search") + kv("location", "navigation-bar") + "</dict>";
    return plist(ki("version", version) + "<key>tabs</key><array>" +
                 tab("featured", "Featured", "featured", base + "/s/featured", base) +
                 tab("charts", "Charts", "top-charts", base + "/s/charts", base) +
                 tab("genius", "Genius", "genius", base + "/s/genius", base) +
                 tab("search", "Search", "search", base + "/s/search", base) +
                 tab("updates", "Updates", "updates", base + "/s/updates", base) + "</array>");
}

std::string stars_html(double r) {
    int full = (int)lround(r * 5);
    std::string s = "<span class=stars>";
    for (int i = 0; i < 5; i++) s += i < full ? "&#9733;" : "<i>&#9733;</i>";
    return s + "</span>";
}
const char* kCss = R"CSS(
*{margin:0;padding:0;-webkit-tap-highlight-color:rgba(0,0,0,0);-webkit-touch-callout:none}
html{background:#d4d7dc -webkit-linear-gradient(top,#e9ebee,#d4d7dc 400px) no-repeat;background-size:100% 400px}
body{font-family:Helvetica,Arial,sans-serif;color:#222;-webkit-text-size-adjust:none}
a{color:inherit;text-decoration:none}
.seg{margin:7px 7px 0;display:-webkit-box;border:1px solid #8d95a1;-webkit-border-radius:6px;overflow:hidden;
 box-shadow:0 1px 0 rgba(255,255,255,.7)}
.seg a{-webkit-box-flex:1;display:block;text-align:center;font:bold 13px/29px Helvetica;color:#5b6573;height:29px;
 background:-webkit-linear-gradient(top,#fdfdfd,#e2e4e8);text-shadow:0 1px 0 #fff;border-left:1px solid #a9b0ba}
.seg a:first-child{border-left:0}
.seg a.on{color:#fff;text-shadow:0 -1px 0 rgba(0,0,0,.4);background:-webkit-linear-gradient(top,#8b98ab,#5e6f88);
 box-shadow:inset 0 1px 3px rgba(0,0,0,.35)}
.banner{position:relative;margin:7px 0 0;height:135px;overflow:hidden}
.strip{white-space:nowrap}
.strip img{width:320px;height:135px;display:inline-block}
.dots{position:absolute;bottom:5px;width:100%;text-align:center}
.dots b{display:inline-block;width:6px;height:6px;margin:0 3px;-webkit-border-radius:3px;background:rgba(255,255,255,.45)}
.dots b.on{background:#fff}
.shelf{margin:10px 0 0;padding:0 0 4px;background:-webkit-linear-gradient(top,rgba(255,255,255,.55),rgba(255,255,255,.15));
 border-top:1px solid rgba(255,255,255,.9);border-bottom:1px solid #b9bec6}
.shelf h2{font:bold 16px Helvetica;color:#3d4450;text-shadow:0 1px 0 #fff;padding:8px 10px 2px;position:relative}
.shelf h2 a{position:absolute;right:10px;top:9px;font:13px Helvetica;color:#5b6573}
.row{overflow-x:auto;overflow-y:hidden;-webkit-overflow-scrolling:touch;white-space:nowrap;padding:6px 4px 6px}
.app{display:inline-block;vertical-align:top;width:75px;margin:0 3px;white-space:normal}
.ic{width:57px;height:57px;margin:0 9px;-webkit-border-radius:10px;box-shadow:0 1px 3px rgba(0,0,0,.45);display:block}
.app .t{font:bold 11px Helvetica;margin-top:5px;height:14px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;color:#2b2f36}
.app .g{font:10px Helvetica;color:#6b7280;height:13px;overflow:hidden;white-space:nowrap;text-overflow:ellipsis}
.app .p{font:10px Helvetica;color:#6b7280}
.stars{color:#5a6270;font-size:10px;letter-spacing:-1px}.stars i{font-style:normal;color:#b5bac2}
.links{margin:12px 9px;background:#fff;-webkit-border-radius:9px;border:1px solid #aab1bb;overflow:hidden}
.links a{display:block;padding:0 12px;height:43px;font:bold 15px/43px Helvetica;border-top:1px solid #dfe2e6;position:relative}
.links a:first-child{border-top:0}
.links a:after{content:'';position:absolute;right:14px;top:17px;width:7px;height:7px;border-top:3px solid #7d8590;border-right:3px solid #7d8590;-webkit-transform:rotate(45deg)}
.btns{text-align:center;margin:14px 0 6px}
.btn{display:inline-block;margin:0 4px;padding:0 14px;height:30px;font:bold 13px/30px Helvetica;color:#4b5563;
 -webkit-border-radius:6px;border:1px solid #9aa2ad;background:-webkit-linear-gradient(top,#fff,#dde0e5);text-shadow:0 1px 0 #fff}
.foot{text-align:center;font:11px Helvetica;color:#7a828e;padding:4px 0 18px;text-shadow:0 1px 0 rgba(255,255,255,.7)}
.list{background:#fff;border-top:1px solid #c5cad1;border-bottom:1px solid #c5cad1;margin-top:8px}
.li{display:-webkit-box;padding:8px 10px;border-top:1px solid #e3e6ea;-webkit-box-align:center;position:relative;height:57px;overflow:hidden}
.li .pb{position:absolute;right:10px;top:50%;margin-top:-12px;z-index:3}
.li .g{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.li:first-child{border-top:0}
.li .ic{margin:0 10px 0 0}
.li .info{-webkit-box-flex:1;overflow:hidden;padding-right:62px}
.li .t{font:bold 14px Helvetica;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.li .g{font:12px Helvetica;color:#6b7280}
.pb{cursor:pointer;position:relative;display:inline-block;width:50px;height:24px;margin-left:6px;text-align:center;vertical-align:middle}
.pb .bx{position:absolute;left:0;top:0;right:0;bottom:0;-webkit-border-radius:3px;
 box-shadow:0 1px 0 #fff}
.pb b{position:absolute;left:0;top:0;right:0;bottom:0;-webkit-border-radius:3px;border:1px solid;opacity:0}
.pb b.c{opacity:1;border-color:#a3a3a3 #959595 #858585;background:-webkit-linear-gradient(top,#fefefe,#ececec 50%,#dcdcdc)}
.pb b.g{border-color:#505050 #528e37 #449222;background:-webkit-linear-gradient(top,#648b53,#74a361 5%,#51ab29)}
.pb b.k{border-color:#c4c4c4 #bcbcbc #b2b2b2;background:-webkit-linear-gradient(top,#fbfbfb,#f0f0f0 50%,#e6e6e6)}
.pb i{position:relative;z-index:2;display:block;font:bold 13px/24px Helvetica;font-style:normal;color:#606060;
 text-shadow:0 1px 0 #fff;white-space:nowrap;overflow:hidden}
.pb.armed i{color:#fff;text-shadow:0 -1px 0 rgba(0,0,0,.5)}
.pb.busy i{color:#a9a9a9;text-shadow:0 1px 0 #fff}
.pb:active .bx{opacity:.8}
.empty{text-align:center;padding:90px 30px;font:bold 17px Helvetica;color:#6b7280;text-shadow:0 1px 0 #fff}
.empty small{display:block;font:14px Helvetica;margin-top:8px}
.os{color:#f09a14;font-size:12px;letter-spacing:-1px}.os i{font-style:normal;color:#c9c9c9}
.cnt{font:11px Helvetica;color:#7c7c7c;margin-left:3px}
.vbtn{display:none;position:absolute;right:8px;top:8px;z-index:5;font:bold 12px/24px Helvetica;color:#555;text-shadow:0 1px 0 #fff;padding:0 9px;
 -webkit-border-radius:4px;border:1px solid #a5a5a5;background:-webkit-linear-gradient(top,#fefefe,#dedede)}
#vsheet{position:absolute;left:0;top:0;width:100%;min-height:100%;z-index:50;background:-webkit-linear-gradient(top,#e9ebee,#d4d7dc);padding-bottom:20px}
.vh{font:bold 13px Helvetica;color:#6b7280;text-shadow:0 1px 0 #fff;padding:12px 12px 0}
.vr .info{padding-right:10px}.ck{color:#3a6fc4}
.pp{background:-webkit-linear-gradient(top,#f7f7f7,#e3e3e3)}
.hd{position:relative;padding:12px 10px 0 100px;height:98px}
.hd .bi{position:absolute;left:12px;top:12px;width:76px;height:76px;-webkit-border-radius:13px;box-shadow:0 1px 3px rgba(0,0,0,.55)}
.hd h1{font:bold 18px/21px Helvetica;color:#262626;text-shadow:0 1px 0 #fff;max-height:42px;overflow:hidden;padding-right:4px}
.hd .ar{font:14px/18px Helvetica;color:#5c5c5c;text-shadow:0 1px 0 #fff;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.hd .rt{position:absolute;left:100px;bottom:6px}
.hd .pb{position:absolute;right:10px;bottom:10px;height:26px}.hd .pb i{line-height:26px;font-size:14px}
.tabs{text-align:center;padding:6px 0 9px;border-bottom:1px solid #8f8f8f;box-shadow:0 1px 3px rgba(0,0,0,.4);position:relative;z-index:4;background:-webkit-linear-gradient(top,#efefef,#e4e4e4)}
.tabs a{display:inline-block;font:bold 16px/28px Helvetica;color:#727272;text-shadow:0 1px 0 #fff;padding:0 12px;margin:0 4px;-webkit-border-radius:14px;position:relative}
.tabs a.on{color:#3a3a3a;background:-webkit-linear-gradient(top,#d8d8d8,#f2f2f2);box-shadow:inset 0 1px 3px rgba(0,0,0,.45),0 1px 0 #fff}
.tabs a.on:after{content:'';position:absolute;left:50%;bottom:-10px;margin-left:-9px;border:9px solid transparent;border-top:0;border-bottom-color:#7d7d7d}
.tabs a.on:before{content:'';position:absolute;left:50%;bottom:-10px;margin-left:-8px;border:8px solid transparent;border-top:0;border-bottom-color:#8e9297;z-index:2}
.tabs.lt a.on:before{border-bottom-color:#dedede}.tabs.ld a.on:before{border-bottom-color:#f3f3f3}
.pane{display:none;background:#dedede;box-shadow:inset 0 2px 4px rgba(0,0,0,.2)}.pane.on{display:block}
#pd{background:none;box-shadow:none}
.shots{background:#9da1a6 -webkit-linear-gradient(top,#8e9297,#a9adb2);margin-top:0;white-space:nowrap;overflow-x:auto;overflow-y:hidden;
 -webkit-overflow-scrolling:touch;padding:12px 0 14px;box-shadow:inset 0 2px 4px rgba(0,0,0,.35)}
.shots img{height:340px;margin-left:12px;box-shadow:0 2px 5px rgba(0,0,0,.5);vertical-align:top}
.shots img:last-child{margin-right:12px}
.sec{padding:12px 12px 14px;border-bottom:1px solid #c6c6c6;box-shadow:0 1px 0 #fff}
.sec h3{font:bold 15px Helvetica;color:#3b3b3b;text-shadow:0 1px 0 #fff;margin-bottom:6px}
.sec .tx{font:13px/17px Helvetica;color:#3f3f3f;white-space:pre-wrap;word-wrap:break-word}
.sec .tx.cut{max-height:85px;overflow:hidden}
.sec .more{display:block;text-align:right;font:bold 13px Helvetica;color:#4a6c9b;margin-top:4px}
.info td{font:13px/19px Helvetica;color:#3f3f3f;vertical-align:top}
.info td.k{color:#8a8a8a;text-align:right;padding-right:8px;white-space:nowrap}
.rv{padding:10px 12px;border-bottom:1px solid #d0d0d0;box-shadow:0 1px 0 #fff}
.rv b{display:block;font:bold 14px Helvetica;color:#333}
.rv .by{font:11px Helvetica;color:#8a8a8a;margin:2px 0 4px}
.rv p{font:13px/17px Helvetica;color:#3f3f3f}
.rsum{padding:12px;font:13px Helvetica;color:#555;border-bottom:1px solid #c6c6c6;box-shadow:0 1px 0 #fff}
.rsum .os{font-size:17px}
.sw{overflow:hidden;position:relative}
.cards{white-space:nowrap;padding:14px 0 0}
.card{display:inline-block;vertical-align:top;white-space:normal;width:270px;margin-left:12px;
 background:-webkit-linear-gradient(top,#fff,#f1f1f1);-webkit-border-radius:9px;border:1px solid #bdbdbd;
 box-shadow:0 1px 3px rgba(0,0,0,.25);position:relative;overflow:hidden}
.card .ch{position:relative;height:92px;padding:12px 10px 0 96px}
.card .bi{position:absolute;left:12px;top:14px;width:72px;height:72px;-webkit-border-radius:12px;box-shadow:0 1px 3px rgba(0,0,0,.5)}
.card h1{font:bold 17px/20px Helvetica;color:#262626;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.card .ar{font:13px/16px Helvetica;color:#666;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-right:64px}
.card .rt{position:absolute;left:96px;bottom:6px}
.card .pb{position:absolute;right:10px;top:46px;height:26px}.card .pb i{line-height:26px;font-size:14px}
.card .cs{text-align:center;padding:4px 0 12px;overflow:hidden}
.card .cs img{box-shadow:0 1px 3px rgba(0,0,0,.4)}
.card .cd{font:13px/17px Helvetica;color:#555;padding:4px 14px 14px;overflow:hidden;white-space:pre-wrap}
.pager{text-align:center;font:bold 14px Helvetica;color:#666;text-shadow:0 1px 0 #fff;padding:10px 0 12px}
)CSS";

std::string html_page(const std::string& title, const std::string& body, const std::string& script = "") {
    return "<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content=\"width=320,initial-scale=1,user-scalable=no\">"
           "<title>" + esc(title) + "</title><style>" + kCss + "</style></head><body>" + body +
           // Store links push a new page (with Back) like the real store's; the segmented controls swap in place.
           "<script>"
           "function g(o,k){var v=o&&o[k];return typeof v=='function'?v.call(o):v;}"
           "function storePush(u){var st='';try{var p=iTunes.createStorePage(u);"
           "var n=g(g(iTunes,'viewController'),'navigationController');"
           "if(!n)n=g(g(g(g(iTunes,'sectionsController'),'selectedSection'),'viewController'),'navigationController');"
           "st+=' n:'+n;n.pushViewController(p,true);return true;}catch(e){slog('push failed'+st+' '+e);return false;}}"
           "function slog(m){new Image().src='/s/log?m='+encodeURIComponent(m);}"
           "function catButton(u){try{var nb=g(g(iTunes,'viewController'),'navigationItem');if(!nb)return;"
           "var bt=iTunes.createButton('Categories',function(){var l=document.createElement('a');l.href=u;document.body.appendChild(l);"
           "var ev=document.createEvent('MouseEvents');ev.initMouseEvent('click',true,true,window,1,0,0,0,0,false,false,false,false,0,null);l.dispatchEvent(ev);});"
           "if(typeof nb.setLeftItem=='function')nb.setLeftItem(bt,false);else if(typeof nb.setLeftItems=='function')nb.setLeftItems([bt],false);"
           "}catch(e){slog('categories button '+e);}}"
           "document.addEventListener('click',function(e){var a=e.target;while(a&&a.tagName!='A')a=a.parentNode;"
           "if(!a||!a.href||a.parentNode.className=='seg'||a.href.indexOf('/s/')<0)return;"
           "if(storePush(a.href))e.preventDefault();},false);"
           // Price buttons (capture phase: before the row's link handler).
           // JailbreakMe-style: width jumps to the new text's, the button is squashed back to the old width with
           // its right edge fixed and grows over .2s while the new colour fades in on top; text appears after 270 ms.
           "var armed=null,mz=null;"
           "function tw(t){if(!mz){mz=document.createElement('span');mz.style.cssText='position:absolute;visibility:hidden;font:bold 13px Helvetica;white-space:nowrap';document.body.appendChild(mz);}"
           "mz.innerHTML=t;return Math.max(50,Math.ceil(mz.offsetWidth)+16);}"
           "function parts(b){var bx=b.firstChild;return{bx:bx,c:bx.childNodes[0],g:bx.childNodes[1],k:bx.childNodes[2],i:b.getElementsByTagName('i')[0]};}"
           // Frames are stepped from JS (setTimeout): the store's web view jumps CSS transitions straight to the end.
           "function anim(b,col,t){var p=parts(b),ow=b.offsetWidth,nw=tw(t),gen=(b._gen=(b._gen||0)+1);"
           "p.i.innerHTML='';"
           "var to=p[col],ls=[p.c,p.g,p.k],t0=new Date().getTime();"
           "for(var j=0;j<3;j++)ls[j].style.zIndex=ls[j]==to?1:0;"
           // width steps (no transforms: a scale makes WebKit build a compositing layer per frame); the button's right
           // edge stays put because it sits at the right of its row
           "var inf=null,r=b.parentNode;if(r&&r.className=='li')for(var j=0;j<r.children.length;j++)if(r.children[j].className=='info')inf=r.children[j];"
           // in a list row the text column shrinks with the button (ellipsis), same font sizes
           "function f(x){var w=Math.round(ow+(nw-ow)*x);b.style.width=w+'px';if(inf)inf.style.paddingRight=(w+12)+'px';to.style.opacity=x;}"
           "function done(){if(b._gen!=gen)return;f(1);for(var j=0;j<3;j++)if(ls[j]!=to)ls[j].style.opacity=0;p.i.innerHTML=t;}"
           "f(0);"
           "var el=0,last=t0,nf=0,worst=0;"
           "function step(){if(b._gen!=gen)return;var now=new Date().getTime(),d=now-last;last=now;nf++;if(d>worst)worst=d;"
           "el+=Math.min(d,33);var x=Math.min(1,el/200);"
           "if(x<1){f(x<.5?2*x*x:1-2*(1-x)*(1-x));setTimeout(step,16);}"
           "else{done();slog('anim '+nf+' frames '+(now-t0)+'ms worst '+worst+'ms y '+(window.pageYOffset||0));}}"
           "setTimeout(step,16);}"
           "function cls(b,x){b.className=(b.getAttribute('data-cls')||'pb')+(x?' '+x:'');}"
           "var offT=0;document.addEventListener('touchstart',function(e){if(!armed)return;var t=e.target;while(t&&t!=armed)t=t.parentNode;"
           "if(!t){offT=Date.now();disarm();}},true);"
           "function disarm(){if(!armed)return;var b=armed;armed=null;cls(b,'');anim(b,'c',b.getAttribute('data-price'));}"
           "document.addEventListener('click',function(e){var b=e.target;while(b&&!(b.className&&b.className.indexOf&&b.className.indexOf('pb')==0))b=b.parentNode;"
           "if(!b){if(armed||Date.now()-offT<600){disarm();e.preventDefault();e.stopPropagation();}return;}"
           "e.preventDefault();e.stopPropagation();"
           "if(!b.getAttribute('data-price'))b.setAttribute('data-price',b.getElementsByTagName('i')[0].innerHTML);"
           "if(!b.getAttribute('data-cls'))b.setAttribute('data-cls',b.className);"
           "if(b.className.indexOf('busy')>0)return;"
           "if(armed&&armed!=b)disarm();"
           "if(armed!=b){armed=b;cls(b,'armed');slog('arm '+b.getAttribute('data-id'));anim(b,'g',b.getAttribute('data-free')=='1'?'INSTALL APP':'BUY APP');return;}"
           "armed=null;cls(b,'busy');anim(b,'k','INSTALLING');slog('buy '+b.getAttribute('data-id'));"
           "var o={itemType:'software','software-type':'iphone',actionParams:b.getAttribute('data-bp'),itemId:b.getAttribute('data-id'),"
           "title:b.getAttribute('data-title'),artistName:b.getAttribute('data-artist'),bundleId:b.getAttribute('data-bundle'),"
           "artworkURL:b.getAttribute('data-art')};"
           "if(b.getAttribute('data-dl')!='1')setTimeout(function(){cls(b,'');anim(b,'c',b.getAttribute('data-price'));},1500);"
           "try{iTunes.buyAction(o);}catch(x){try{iTunes.buyAction([o]);}catch(y){slog('buy failed '+x+' / '+y);}}"
           "},true);"
           // Size every price button to its text on load (the static state).
           "function psize(){var a=document.getElementsByTagName('span');for(var j=0;j<a.length;j++)if(a[j].className.indexOf('pb')==0)a[j].style.width=tw(a[j].getElementsByTagName('i')[0].innerHTML)+'px';}psize();"
           "</script>" +
           (script.empty() ? "" : "<script>" + script + "</script>") + "</body></html>";
}
std::string app_link(const App& a, const std::string& base) { return base + "/s/app/" + num(a.id); }
std::string shelf_item(const App& a, const std::string& base) {
    return "<a class=app href=\"" + app_link(a, base) + "\"><img class=ic src=\"" + base + "/s/img/icon/" + num(a.id) + "-57.png\">"
           "<div class=t>" + esc(a.title) + "</div><div class=g>" + esc(a.genre) + "</div><div class=p>" +
           esc(price_display(a)) + "</div></a>";
}
std::string shelf(const std::string& title, const std::vector<const App*>& apps, const std::string& base) {
    if (apps.empty()) return "";
    std::string s = "<div class=shelf><h2>" + esc(title) + "<a href=\"" + base + "/s/charts\">See All &rsaquo;</a></h2><div class=row>";
    for (auto* a : apps) s += shelf_item(*a, base);
    return s + "</div></div>";
}

std::vector<const App*> ptrs(const std::vector<App>& v) {
    std::vector<const App*> o;
    for (auto& a : v) o.push_back(&a);
    return o;
}

std::string featured(const std::string& base, const std::string& mode) {
    auto installable = ipa_apps(nullptr);
    bool y2012 = has_charts();
    std::vector<App> picks, made, games, apps, paid, freev, lead;
    if (y2012) {   // what the store looked like in late 2012
        games = db_2012_genre(true, 25); apps = db_2012_genre(false, 25); paid = db_chart("paid", 25); freev = db_chart("free", 25);
        lead = mode == "date" ? db_2012_dated(25) : mode == "hot" ? db_2012_hot(25) : db_2012_new(25);
    } else {
        picks = db_featured(); made = db_made_for_os(25); games = db_top(true, 25); apps = db_top(false, 25);
        lead = mode == "date" ? db_newest(25) : mode == "hot" ? apps : made;
    }
    // iOS 6's Featured: no bar at all, the showcase banners start right under the status bar.
    std::string s;
    // Banners: up to 4 apps (Store folder IPAs first, then the top of the lead shelf).
    std::vector<const App*> ban = ptrs(installable);
    for (auto& a : lead) if (ban.size() < 4) ban.push_back(&a);
    if (ban.size() > 4) ban.resize(4);
    s += "<div class=banner><div class=strip id=strip>";
    for (size_t i = 0; i < ban.size(); i++)
        s += "<a href=\"" + app_link(*ban[i], base) + "\"><img src=\"" + base + "/s/img/banner/" + num(ban[i]->id) + "-" + num((long long)i) + ".png\"></a>";
    s += "</div><div class=dots id=dots>";
    for (size_t i = 0; i < ban.size(); i++) s += i ? "<b></b>" : "<b class=on></b>";
    s += "</div></div>";
    if (!installable.empty()) s += shelf("Ready to Install", ptrs(installable), base);
    if (y2012) {
        s += shelf(mode == "hot" ? "What's Hot" : mode == "date" ? "Release Date" : "New & Noteworthy", ptrs(lead), base);
        if (mode != "hot") s += shelf("What's Hot", ptrs(db_2012_hot(25)), base);
        s += shelf("Top Paid Apps", ptrs(paid), base);
        s += shelf("Top Free Apps", ptrs(freev), base);
        s += shelf("Great Games", ptrs(games), base);
    } else {
        s += shelf(mode == "hot" ? "What's Hot" : mode == "date" ? "Newest" : "Made for iOS " + vname(g_os / 10000 * 10000), ptrs(lead), base);
        s += shelf("Staff Picks", ptrs(picks), base);
        s += shelf("Top Games", ptrs(games), base);
        s += shelf("Top Apps", ptrs(apps), base);
    }
    s += "<div class=links><a href=\"" + base + "/s/charts\">Top Charts</a><a href=\"" + base + "/s/categories\">Categories</a>"
         "<a href=\"" + base + "/s/category?g=Games\">Games</a><a href=\"" + base + "/s/category?g=Utilities\">Utilities</a></div>";
    s += "<div class=btns><span class=btn>Redeem</span><span class=btn>Apple ID</span></div>"
         "<div class=foot>Purplish Store &middot; AppArchive catalog</div>";
    std::string js =
        "catButton('" + base + "/s/categories');"
        "var n=" + num((long long)ban.size()) + ",i=0,st=document.getElementById('strip'),dt=document.getElementById('dots').children,x0=null;"
        "var cx=0,gg=0;"
        "function go(k){i=(k+n)%n;var a=cx,z=-320*i,t0=new Date().getTime(),me=++gg;"
        "function step(){if(me!=gg)return;var x=Math.min(1,(new Date().getTime()-t0)/350);x=1-(1-x)*(1-x);"
        "cx=a+(z-a)*x;st.style.webkitTransform='translate3d('+cx+'px,0,0)';if(x<1)setTimeout(step,16);}step();"
        "for(var j=0;j<dt.length;j++)dt[j].className=j==i?'on':'';}"
        "var t=setInterval(function(){go(i+1)},5000);"
        "st.addEventListener('touchstart',function(e){x0=e.touches[0].pageX;},false);"
        "st.addEventListener('touchend',function(e){if(x0===null)return;var d=e.changedTouches[0].pageX-x0;x0=null;"
        "if(Math.abs(d)>30){clearInterval(t);go(i+(d<0?1:-1));e.preventDefault();}},false);";
    return html_page("Featured", s, js);
}

// The iOS store price button: blue price -> tap -> grows left into green INSTALL APP / BUY APP -> tap -> buys
// (iTunes.buyAction = addPurchaseWithInfo:, same buy-params as the app page) -> grey INSTALLING. Script in html_page.
std::string price_button(const App& a, const std::string& base, const char* cls = "pb") {
    return std::string("<span onclick=\"\" class=\"") + cls + "\" data-id=\"" + num(a.id) + "\" data-dl=\"" + (a.ipa.empty() && !a.db ? "0" : "1") + "\" data-free=\"" + (a.price == "Free" ? "1" : "0") + "\" data-bp=\"" +
           esc(buy_params(a)) + "\" data-title=\"" + esc(a.title) + "\" data-artist=\"" + esc(a.artist) + "\" data-bundle=\"" +
           esc(a.bundle) + "\" data-art=\"" + esc(base + "/s/img/icon/" + num(a.id) + ".png" + (a.db && !a.app_row.empty() ? "?v=" + a.app_row : "")) + "\"><span class=bx><b class=c></b><b class=g></b><b class=k></b></span><i>" +
           esc(price_display(a)) + "</i></span>";
}

std::string list_html(const std::string& title, const std::vector<const App*>& apps, const std::string& base, bool ranked) {
    std::string s = "<div class=list>";
    int i = 1;
    for (auto* a : apps) {
        s += "<a class=li href=\"" + app_link(*a, base) + "\">";
        if (ranked) s += "<div style=\"width:22px;font:bold 15px Helvetica;color:#6b7280\">" + num(i++) + "</div>";
        s += "<img class=ic src=\"" + base + "/s/img/icon/" + num(a->id) + "-57.png\"><div class=info><div class=t>" + esc(a->title) +
             "</div><div class=g>" + esc(a->genre) + "</div>" +
             (a->db ? "<div class=g style=\"font-size:10px\">" + esc(a->artist) + "</div></div>"
                    : stars_html(a->rating) + " <span class=g style=\"font-size:10px\">(" + num(a->ratings) + ")</span></div>") + price_button(*a, base) + "</a>";
    }
    if (apps.empty()) s += "<div class=empty>No Results</div>";
    return html_page(title, s + "</div>");
}

std::string search_cards_html(const std::vector<App>& hits, const std::string& base);
std::string search_html(const std::string& base, const std::string& term) {
    std::string s;   // the search field is the native one in the navigation bar (tab search-field)
    if (term.empty()) {
        s += "<div class=empty>Search the Store<small>Every app in the AppArchive collection, and the IPAs in the Store folder.</small></div>";
        return html_page("Search", s);
    }
    std::vector<std::string> words;
    for (size_t i = 0, j; i < term.size(); i = j + 1) {
        j = term.find(' ', i);
        if (j == std::string::npos) j = term.size();
        if (j > i) words.push_back(lower(term.substr(i, j - i)));
    }
    std::vector<App> hits;
    for (auto& a : ipa_apps(nullptr)) {
        std::string hay = lower(a.title + " " + a.bundle);
        bool all = true;
        for (auto& w : words) all = all && hay.find(w) != std::string::npos;
        if (all) hits.push_back(a);
    }
    for (auto& a : db_search(term)) hits.push_back(a);
    return search_cards_html(hits, base);
}


// ---- iOS 6 App Store web pages: the app page (Details / Reviews / Related) and search result cards ----
std::string orange_stars(double r) {   // r 0..5
    int full = (int)lround(r < 0 ? 0 : r);
    std::string s = "<span class=os>";
    for (int i = 0; i < 5; i++) s += i < full ? "&#9733;" : "<i>&#9733;</i>";
    return s + "</span>";
}
std::string rating_line(const Period& L) {
    if (L.rating < 0) return orange_stars(0) + "<span class=cnt>No Ratings</span>";
    return orange_stars(L.rating) + "<span class=cnt>(" + num(L.ratings) + ")</span>";
}
std::string icon_url(const App& a, const std::string& base) {   // the chosen version's icon on its page
    return base + "/s/img/icon/" + num(a.id) + ".png" + (a.db && !a.versions.empty() && a.app_row != a.versions[0].row ? "?v=" + a.app_row : "");
}
std::string shot_url(const App& a, const std::string& base, size_t i) { return base + "/s/img/shot/" + num(a.id) + "-" + num((long long)i) + ".png"; }

std::string app_page_html(const App& a, const std::string& base) {
    Period L = period_meta(a);
    std::string s = std::string(a.db && a.versions.size() > 1 ? "<a class=vbtn id=vb href=\"javascript:vsheet()\">Versions</a>" : "") +
                    "<div class=pp><div class=hd><img class=bi src=\"" + icon_url(a, base) + "\"><h1>" + esc(a.title) + "</h1><div class=ar>" +
                    esc(a.artist) + "</div><div class=rt>" + rating_line(L) + "</div>" + price_button(a, base, "pb lt") + "</div>";
    bool strip = !L.shots.empty() || !a.db;
    s += std::string("<div class=\"") + (strip ? "tabs" : "tabs ld") + "\" id=tabs><a class=on href=\"#d\">Details</a><a href=\"#r\">Reviews</a><a href=\"#x\">Related</a></div>";
    // Details
    s += "<div class=\"pane on\" id=pd>";
    if (!L.shots.empty()) {
        s += "<div class=shots>";
        for (size_t i = 0; i < L.shots.size(); i++) s += "<img src=\"" + shot_url(a, base, i) + "\">";
        s += "</div>";
    } else if (!a.db) {
        s += "<div class=shots>";
        for (int i = 0; i < 3; i++) s += "<img src=\"" + shot_url(a, base, i) + "\">";
        s += "</div>";
    }
    std::string desc = L.desc.empty() ? a.desc : L.desc, versions;
    if (size_t v = a.desc.find("\n\nRequires iOS"); v != std::string::npos) {
        versions = a.desc.substr(a.desc.find("Versions for iOS", v));
        if (L.desc.empty()) desc = a.desc.substr(0, v);
    }
    s += "<div class=sec><h3>Description</h3><div class=\"tx cut\" id=dt>" + esc(desc) + "</div><a class=more id=dm href=\"#\">More</a></div>";
    auto row = [](const char* k, const std::string& v) {
        return v.empty() ? std::string() : "<tr><td class=k>" + std::string(k) + "</td><td>" + esc(v) + "</td></tr>";
    };
    s += "<div class=sec><h3>Information</h3><table class=info>" + row("Seller", L.seller.empty() ? a.artist : L.seller) +
         row("Category", a.genre) + row("Updated", L.updated) + row("Version", a.version) + row("Size", a.size_text.empty() ? L.size : a.size_text) +
         row("Rating", L.rated.empty() ? "" : "Rated " + L.rated) +
         row("Requirements", a.min_os.empty() ? "" : "Requires iOS " + a.min_os + " or later.") + "</table>";
    if (!L.copyright.empty()) s += "<div class=tx style=\"margin-top:8px;font-size:11px;color:#8a8a8a\">" + esc(L.copyright) + "</div>";
    s += "</div>";
    if (!versions.empty()) s += "<div class=sec><h3>In the Archive</h3><div class=tx>" + esc(versions) + "</div></div>";
    s += "</div>";
    // Reviews
    s += "<div class=pane id=pr>";
    if (L.rating >= 0)
        s += "<div class=rsum>" + orange_stars(L.rating) + " &nbsp;" + num(L.ratings) + " Ratings for the Current Version</div>";
    for (auto& r : L.reviews)
        s += "<div class=rv><b>" + esc(r.title) + "</b>" + orange_stars(r.stars) + "<div class=by>by " + esc(r.author) + "</div><p>" + esc(r.body) + "</p></div>";
    if (L.reviews.empty()) s += "<div class=empty style=\"padding:50px 30px\">No Reviews</div>";
    s += "</div>";
    // Related
    s += "<div class=pane id=px>";
    if (a.db) {
        bool ch = has_charts();
        std::vector<App> by = db_list(" AND b.publisher = ?2 AND b.id != ?3 ORDER BY " + rank_order() + " LIMIT 15", [&](sqlite3_stmt* st) {
            sqlite3_bind_text(st, 2, a.artist.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, a.id - kDbBase);
        });
        // You Might Also Like: 2012 chart apps only (same category first, then the season's best), never the old catalog rank
        std::vector<App> like;
        if (ch) {
            auto bind = [&](sqlite3_stmt* st) {
                sqlite3_bind_int(st, 2, genre_id(a.genre));
                sqlite3_bind_int64(st, 3, a.id - kDbBase);
            };
            like = db_list(" AND s.score IS NOT NULL AND b.genreid = ?2 AND b.id != ?3 ORDER BY s.score DESC LIMIT 15", bind);
            if (like.size() < 15)
                for (auto& x : db_list(" AND s.score IS NOT NULL AND b.genreid != ?2 AND b.id != ?3 ORDER BY s.score DESC LIMIT 15", bind)) {
                    bool dup = false;
                    for (auto& y : by) dup = dup || y.id == x.id;
                    if (!dup && like.size() < 15) like.push_back(x);
                }
        }
        s += shelf("More by " + a.artist, ptrs(by), base);
        s += shelf("You Might Also Like", ptrs(like), base);
        if (by.empty() && like.empty()) s += "<div class=empty style=\"padding:50px 30px\">No Related Apps</div>";
    }
    s += "</div></div>";
    std::string vurl = base + "/s/versions/" + num(a.id) + "?cur=" + a.app_row;
    // The page lives in #apg; a version picked in Versions is swapped in here (fetched, no navigation: reloading
    // the page in the Search tab's root view turns its nav bar search field back into a plain search bar).
    s = "<div id=apg data-vurl=\"" + esc(vurl) + "\">" + s + "</div>";
    std::string js =
        "var vurl='" + vurl + "';"
        "(function(){if(" + std::string(a.db && a.versions.size() > 1 ? "0" : "1") + ")return;var ok=false;try{var nb=g(g(iTunes,'viewController'),'navigationItem');"
        "if(nb){var bt=iTunes.createButton('Versions',function(){slog('versions tap');vsheet();});"
        "if(typeof nb.setRightItem=='function'){nb.setRightItem(bt,false);ok=true;}"
        "else if(typeof nb.setRightItems=='function'){nb.setRightItems([bt],false);ok=true;}"
        "slog('versions button native '+ok);}}"
        "catch(e){slog('versions button: '+e);}"
        "if(!ok){var v=document.getElementById('vb');if(v)v.style.display='block';}})();"
        // back from Versions with a pick: become that version in place
        "setInterval(function(){var v=null;try{v=localStorage.getItem('pickVersion');}catch(x){}"
        "if(!v||v.split('|')[0]!='" + num(a.id) + "')return;localStorage.removeItem('pickVersion');swapTo(v.substr(v.indexOf('|')+1));},300);"
        "function swapTo(u){var x=new XMLHttpRequest();x.open('GET',u,true);x.onreadystatechange=function(){if(x.readyState!=4)return;"
        "if(x.status!=200){slog('version swap '+x.status);return;}var d=document.createElement('div');d.innerHTML=x.responseText;"
        "var n=d.querySelector('#apg'),o=document.getElementById('apg');if(!n||!o){slog('version swap: no page');return;}"
        "o.innerHTML=n.innerHTML;vurl=n.getAttribute('data-vurl');window.scrollTo(0,0);psize();pinit();};x.send();}"
        // Versions: a sheet over this page (no page push: popping back to the Search tab's root page resets its search field)
        // Slide: one composited layer (translate3d) moved per frame, sized to the screen while moving; list loaded first.
        "var vs=null,vbusy=false;function vslide(v,a,b,end){var W=window.innerWidth,t0=new Date().getTime();vbusy=true;"
        "v.style.height=window.innerHeight+'px';v.style.overflow='hidden';"
        "(function st(){var k=Math.min(1,(new Date().getTime()-t0)/220),e=1-(1-k)*(1-k)*(1-k),x=a+(b-a)*e;"
        "v.style.webkitTransform='translate3d('+Math.round(x*W)+'px,0,0)';if(k<1)setTimeout(st,16);else{vbusy=false;end();}})();}"
        "function vsheet(){if(vbusy)return;if(vs){vclose();return;}"
        "var x=new XMLHttpRequest();x.open('GET',vurl,true);x.onreadystatechange=function(){if(x.readyState!=4)return;"
        "var d=document.createElement('div');d.innerHTML=x.responseText;var b=d.querySelector('.vh'),l=d.querySelector('.list');"
        "var v=document.createElement('div');v.id='vsheet';v.innerHTML=(b?b.outerHTML:'')+(l?l.outerHTML:'');"
        "v.style.webkitTransform='translate3d('+window.innerWidth+'px,0,0)';window.scrollTo(0,0);document.body.appendChild(v);vs=v;"
        "v.addEventListener('click',function(e){var a=e.target;while(a&&a.tagName!='A')a=a.parentNode;e.preventDefault();e.stopPropagation();"
        "if(!a||vbusy)return;var u=a.href;vclose(function(){swapTo(u);});},true);"
        "vslide(v,1,0,function(){v.style.webkitTransform='';v.style.height='';v.style.overflow='';"
        "v.style.minHeight=Math.max(document.body.scrollHeight,window.innerHeight)+'px';});};x.send();}"
        "function vclose(then){var v=vs;vs=null;if(!v)return;window.scrollTo(0,0);"
        "vslide(v,0,1,function(){v.parentNode.removeChild(v);if(then)then();});}"
        "function pinit(){"
        "var tb=document.getElementById('tabs').getElementsByTagName('a'),pn=['pd','pr','px'];"
        "for(var j=0;j<3;j++)(function(j){tb[j].addEventListener('click',function(e){e.preventDefault();e.stopPropagation();"
        "for(var k=0;k<3;k++){tb[k].className=k==j?'on':'';document.getElementById(pn[k]).className=k==j?'pane on':'pane';}"
        "document.getElementById('tabs').className=j>0?'tabs lt':document.getElementById('pd').getElementsByTagName('img').length?'tabs':'tabs ld';},true);})(j);"
        "var dt=document.getElementById('dt'),dm=document.getElementById('dm');"
        "if(dt.scrollHeight<=dt.offsetHeight+2)dm.style.display='none';"
        "dm.addEventListener('click',function(e){e.preventDefault();e.stopPropagation();dt.className='tx';dm.style.display='none';},true);}pinit();";
    return html_page("Info", s, js);
}

std::string versions_html(const App& a, const std::string& base) {
    std::string s = "<div class=vh>Versions of " + esc(a.title) + " for iOS " + esc(vname(g_os)) + "</div><div class=list>";
    for (auto& v : a.versions) {
        bool cur = v.row == a.app_row;
        s += "<a class=\"li vr\" href=\"" + base + "/s/app/" + num(a.id) + "?v=" + v.row + "\"><img class=ic src=\"" + base + "/s/img/icon/" + num(a.id) + "-57.png?v=" + v.row + "\"><div class=info><div class=t>" +
             (cur ? "<span class=ck>&#10003;</span> " : "") + "Version " + esc(v.version) + "</div><div class=g>Requires iOS " + esc(v.minv) +
             (v.size.empty() ? "" : " &middot; " + esc(v.size)) + "</div></div></a>";
    }
    if (a.versions.empty()) s += "<div class=empty>No Versions for iOS " + esc(vname(g_os)) + "</div>";
    std::string js =
        "document.addEventListener('click',function(e){var a=e.target;while(a&&a.tagName!='A')a=a.parentNode;"
        "if(!a||a.className.indexOf('vr')<0)return;e.preventDefault();e.stopPropagation();"
        "try{localStorage.setItem('pickVersion','" + num(a.id) + "|'+a.href);}catch(x){}"
        "var ok=false;try{var n=g(g(iTunes,'viewController'),'navigationController');if(n&&typeof n.popViewController=='function'){n.popViewController(true);ok=true;slog('versions pop');}}catch(x){slog('pop failed '+x);}"
        "if(!ok)try{iTunes.goBack();ok=true;slog('versions goBack');}catch(x){slog('goBack failed '+x);}"
        "if(!ok)location.href=a.href;},true);";
    return html_page("Versions", s + "</div>", js);
}

// Search results as the iOS 6 store showed them: one card per app, swiped sideways, "n of N" under them.
std::string search_cards_html(const std::vector<App>& hits, const std::string& base) {
    if (hits.empty()) return html_page("Search", "<div class=empty>No Results</div>");
    std::string s = "<div class=sw id=sw><div class=cards id=cards>";
    for (size_t i = 0; i < hits.size(); i++) {
        App a = hits[i];
        if (a.db && i < 60) db_app(a.id, &a);   // the version on offer and its text
        Period L = i < 60 ? period_meta(a) : Period{};
        s += "<div class=card><a href=\"" + app_link(a, base) + "\"><div class=ch><img class=bi data-src=\"" + icon_url(a, base) + "\"><h1>" + esc(a.title) +
             "</h1><div class=ar>" + esc(a.artist) + "</div><div class=ar>" + esc(a.genre) + "</div><div class=rt>" + rating_line(L) + "</div></div>";
        if (!L.shots.empty()) s += "<div class=cs><img data-src=\"" + shot_url(a, base, 0) + "\"></div>";
        else {
            std::string d = L.desc;   // the period description, else what the archive knows
            if (d.empty()) d = a.min_os.empty() ? "" : "Requires iOS " + a.min_os + " or later." + (a.size_text.empty() ? "" : " Size " + a.size_text + ".");
            if (d.size() > 600) d = d.substr(0, d.find_last_of(' ', 600)) + "…";
            s += "<div class=cd>" + esc(d) + "</div>";
        }
        s += "</a>" + price_button(a, base, "pb lt") + "</div>";
    }
    s += "</div></div><div class=pager id=pg>1 of " + num((long long)hits.size()) + "</div>";
    std::string js =
        "var cs=document.getElementById('cards'),cd=cs.children,n=cd.length,i=0,cx=0,gg=0,x0=null,y0=null,dx=0,pg=document.getElementById('pg');"
        "var W=282,L0=25,H=Math.max(300,window.innerHeight-14-44);"
        "for(var j=0;j<n;j++){cd[j].style.height=H+'px';if(j==0)cd[j].style.marginLeft=L0+'px';"
        "var im=cd[j].getElementsByTagName('img');if(im.length>1)im[1].style.height=(H-110)+'px';"
        "var c2=cd[j].getElementsByClassName?cd[j].getElementsByClassName('cd'):[];if(c2.length)c2[0].style.height=(H-110)+'px';}"
        "function load(){for(var j=Math.max(0,i-1);j<Math.min(n,i+3);j++){var im=cd[j].getElementsByTagName('img');"
        "for(var k=0;k<im.length;k++)if(!im[k].src&&im[k].getAttribute('data-src'))im[k].src=im[k].getAttribute('data-src');}}"
        "function put(x){cx=x;cs.style.webkitTransform='translate3d('+x+'px,0,0)';}"
        "function go(k){i=Math.max(0,Math.min(n-1,k));var a=cx,z=-W*i,t0=new Date().getTime(),me=++gg;"
        "function step(){if(me!=gg)return;var x=Math.min(1,(new Date().getTime()-t0)/300);x=1-(1-x)*(1-x);put(a+(z-a)*x);if(x<1)setTimeout(step,16);}step();"
        "pg.innerHTML=(i+1)+' of '+n;load();}"
        "var moved=false;"
        "cs.addEventListener('touchstart',function(e){x0=e.touches[0].pageX;y0=e.touches[0].pageY;dx=0;moved=false;gg++;},false);"
        "cs.addEventListener('touchmove',function(e){if(x0===null)return;dx=e.touches[0].pageX-x0;var dy=e.touches[0].pageY-y0;"
        "if(Math.abs(dx)>8&&Math.abs(dx)>Math.abs(dy)){moved=true;e.preventDefault();put(-W*i+dx);}},false);"
        "cs.addEventListener('touchend',function(e){if(x0===null)return;x0=null;if(!moved)return;"
        "go(i+(dx<-40?1:dx>40?-1:0));},false);"
        "cs.addEventListener('click',function(e){if(moved){e.preventDefault();e.stopPropagation();moved=false;}},true);"
        // the same with a mouse (desktop testing)
        "var md=false;cs.addEventListener('mousedown',function(e){md=true;x0=e.pageX;y0=e.pageY;dx=0;moved=false;gg++;e.preventDefault();},false);"
        "document.addEventListener('mousemove',function(e){if(!md)return;dx=e.pageX-x0;if(Math.abs(dx)>8){moved=true;put(-W*i+dx);}},false);"
        "document.addEventListener('mouseup',function(e){if(!md)return;md=false;x0=null;if(moved)go(i+(dx<-40?1:dx>40?-1:0));},false);"
        "load();";
    return html_page("Search", s, js);
}

// The buy request body as a property list: the value of a key, when it is a dictionary with a number or string there.
#ifdef SERVERS_CF
std::string plist_param(const std::string& body, const char* key) {
    std::string out;
    CFDataRef d = CFDataCreate(nullptr, (const UInt8*)body.data(), (CFIndex)body.size());
    CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(d);
    if (p && CFGetTypeID(p) == CFDictionaryGetTypeID()) {
        CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
        CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)p, k);
        CFRelease(k);
        if (v && CFGetTypeID(v) == CFNumberGetTypeID()) { long long n = 0; CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n); out = num(n); }
        else if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
            char b[256];
            if (CFStringGetCString((CFStringRef)v, b, sizeof b, kCFStringEncodingUTF8)) out = b;
        }
    }
    if (p) CFRelease(p);
    return out;
}
long long plist_adam_id(const std::string& body) {
    CFDataRef d = CFDataCreate(nullptr, (const UInt8*)body.data(), (CFIndex)body.size());
    CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(d);
    long long id = 0;
    if (p && CFGetTypeID(p) == CFDictionaryGetTypeID()) {
        CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)p, CFSTR("salableAdamId"));
        if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &id);
        else if (v && CFGetTypeID(v) == CFStringGetTypeID()) id = CFStringGetIntValue((CFStringRef)v);
    }
    if (p) CFRelease(p);
    return id;
}
#else
using PValue = plat::plist::Value;
// CFNumberGetValue's long long of a number; false for anything else.
bool plist_number(const PValue& v, long long* n) {
    if (v.is(PValue::Type::Integer)) *n = v.i;
    else if (v.is(PValue::Type::Real)) *n = v.r != v.r ? 0 : v.r >= 9.2e18 ? LLONG_MAX : v.r <= -9.2e18 ? LLONG_MIN : (long long)v.r;
    else return false;
    return true;
}
std::string plist_param(const std::string& body, const char* key) {
    PValue root;
    if (!plat::plist::parse(body.data(), body.size(), &root)) return "";
    const PValue* v = root.get(key);
    if (!v) return "";
    if (long long n = 0; plist_number(*v, &n)) return num(n);
    // As with CFStringGetCString into 256 bytes: nothing for a longer string, and it ends at a NUL.
    return v->is(PValue::Type::String) && v->s.size() < 256 ? std::string(v->s.c_str()) : std::string();
}
long long plist_adam_id(const std::string& body) {
    PValue root;
    if (!plat::plist::parse(body.data(), body.size(), &root)) return 0;
    const PValue* v = root.get("salableAdamId");
    if (!v) return 0;
    long long n = 0;
    if (plist_number(*v, &n)) return n;
    // CFStringGetIntValue: a 32-bit leading number, saturated.
    return v->is(PValue::Type::String) ? std::min<long long>(INT_MAX, std::max<long long>(INT_MIN, strtoll(v->s.c_str(), nullptr, 10))) : 0;
}
#endif

// A value from the buy request body (plist dict, else form-encoded).
std::string body_param(const std::string& body, const char* key) {
    std::string out = plist_param(body, key);
    if (out.empty()) {
        std::string k = std::string(key) + "=";
        for (size_t at = body.find(k); at != std::string::npos; at = body.find(k, at + 1))
            if (at == 0 || body[at - 1] == '&' || body[at - 1] == '?') {
                size_t e = body.find_first_of("&\r\n", at + k.size());
                out = body.substr(at + k.size(), e == std::string::npos ? std::string::npos : e - at - k.size());
                break;
            }
    }
    return out;
}

long long parse_adam_id(const std::string& body) {
    long long id = plist_adam_id(body);
    if (!id) {   // form-encoded fallback
        size_t k = body.find("salableAdamId=");
        if (k != std::string::npos) id = atoll(body.c_str() + k + 14);
    }
    return id;
}

std::string iso_now() {
    time_t now = time(nullptr);
    char ts[32];
    struct tm tm;
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", gmtime_r(&now, &tm));
    return ts;
}

std::string buy_reply(const App& a, const std::string& base) {
    std::string vq = a.db && !a.app_row.empty() ? "?v=" + a.app_row : "";
    std::string id = num(a.id), icon = base + "/s/img/icon/" + id + "-57.png" + vq;
    std::string md = "<dict>" + kv("kind", "software") + ki("itemId", a.id) + kv("itemName", a.title) + kv("playlistName", a.title) +
                     kv("artistName", a.artist) + kv("softwareVersionBundleId", a.bundle) + kv("bundleVersion", a.version) +
                     kv("bundleShortVersionString", a.version) + kv("bundleDisplayName", a.title) + kv("genre", a.genre) +
                     ki("softwareVersionExternalIdentifier", ext_version(a)) + kv("softwareIcon57x57URL", icon) +
                     kv("artworkURL", base + "/s/img/icon/" + id + ".png" + vq) + kv("releaseDate", a.released + "T08:00:00Z") +
                     kv("purchaseDate", iso_now()) + "</dict>";
    // sinfs is required (else "Missing sinf data for store download"); these IPAs are unencrypted, so any bytes do.
    std::string song = "<dict>" + ki("songId", a.id) + kv("URL", base + "/s/ipa/" + id + ".ipa" + (a.db && !a.app_row.empty() ? "?row=" + a.app_row : "")) + kv("downloadKey", "purplish") +
                       "<key>metadata</key>" + md +
                       "<key>sinfs</key><array><dict>" + ki("id", 0) + "<key>sinf</key><data>UFVSUExJU0gtTk8tRFJN</data></dict></array></dict>";
    return plist(kv("jingleDocType", "purchaseSuccess") + kv("jingleAction", "purchaseProduct") + ki("status", 0) + kv("dsPersonId", "0") +
                 "<key>songList</key><array>" + song + "</array>");
}
std::string buy_refusal(const std::string& title, const std::string& msg) {
    return plist(kv("failureType", "") + kv("customerMessage", title) + kv("jingleDocType", "purchaseFailure") +
                 "<key>dialog</key><dict>" + kv("kind", "authorization") + kv("message", title) + kv("explanation", msg) +
                 kv("defaultButton", "ok") + kv("okButtonString", "OK") + "</dict>");
}

}  // namespace

void store_set_bundled_db(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_bundled_db = path;
}

void store_set_ipa_dir(const std::string& dir) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_ipa_dir = dir;
    const char* e = getenv("PURPLISH_STORE_DB");
    g_db_path = e && *e ? e : dir + "/catalog.db";
    g_cache_dir = dir + "/cache";
}

std::function<void()> g_home;   // under g_mu
void store_set_home(std::function<void()> press) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_home = std::move(press);
}

void store_purchase_started() {
    std::function<void()> home;
    { std::lock_guard<std::mutex> lk(g_mu); home = g_home; }
    // Back to the Home screen once the download is queued, where the new icon shows its progress.
    if (home) std::thread([home] { usleep(900000); home(); }).detach();
}

void store_set_os(const std::string& profile) {
    // "ios6.1.4:n41ap" -> 60104
    size_t a = profile.find_first_of("0123456789");
    if (a == std::string::npos) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_os = vkey(profile.substr(a, profile.find(':') == std::string::npos ? std::string::npos : profile.find(':') - a));
}

std::string store_bag_entries(const std::string& base) {
    std::string s = base + "/s/";
    return "<key>mobile-tab-bars</key><dict>"
           "<key>Software</key><dict>" + kv("url", s + "sections") + ki("version", (long long)time(nullptr)) + "</dict>"
           "</dict>\n" +
           kv("buyProduct", s + "buy") + kv("songDownloadDone", s + "done") + kv("p2-panda-search", s + "search") +
           kv("p2-panda-searchHints", s + "hints") + kv("available-software-updates", s + "updates-check") +
           "<key>trustedDomains</key><array><string>127.0.0.1</string><string>localhost</string></array>\n";
}

void store_handle(const std::string& method, const std::string& path, const std::string& query, const std::string& body,
                  const std::string& base, StoreReply* r) {
    std::string p = path.substr(3);   // after "/s/"
    if (p == "sections") return ok_plist(r, sections(base, (long long)time(nullptr)));
    if (p == "featured") return ok_html(r, featured(base, query_get(query, "m")));
    if (p == "genius")
        return ok_html(r, html_page("Genius", "<div class=empty style=\"padding-top:70px\">Genius for Apps<small>Genius suggests apps based on "
                                              "the apps you have. It needs an Apple ID, which this test store does not use.</small></div>"
                                              "<div class=btns><a class=btn href=\"" + base + "/s/charts\">Browse Top Charts</a></div>"));
    if (p == "charts") {
        std::string seg = query_get(query, "c");
        std::vector<std::pair<std::string, std::string>> segs;
        std::vector<App> list;
        if (has_charts()) {   // 2012's Paid / Free charts, topped up from the catalog's own ranking
            if (seg != "free") seg = "paid";
            segs = {{"paid", "Paid"}, {"free", "Free"}};
            list = db_chart(seg.c_str(), 100);
            std::vector<App> more = db_list(" AND b.best_rank IS NOT NULL ORDER BY b.best_rank LIMIT 150");
            for (auto& a : more) {
                if (list.size() >= 100) break;
                bool dup = false;
                for (auto& x : list) dup = dup || x.id == a.id;
                if (!dup) list.push_back(a);
            }
        } else {
            if (seg != "games") seg = "apps";
            segs = {{"apps", "Top Apps"}, {"games", "Top Games"}};
            list = db_top(seg == "games", 100);
        }
        std::string html = list_html(seg == "paid" ? "Top Paid" : seg == "free" ? "Top Free" : seg == "games" ? "Top Games" : "Top Apps",
                                     ptrs(list), base, true);
        std::string bar = "<div class=seg style=\"margin:7px\">";
        for (auto& [k, t] : segs)
            bar += "<a href=\"" + base + "/s/charts?c=" + k + "\"" + (seg == k ? " class=on" : "") + ">" + t + "</a>";
        bar += "</div>";
        html.insert(html.find("<body>") + 6, bar);
        size_t e = html.rfind("</body>");
        if (e != std::string::npos) html.insert(e, "<script>catButton('" + base + "/s/categories');</script>");
        return ok_html(r, html);
    }
    if (p == "categories") {
        std::string s = "<div class=list>";
        for (int g = 6000; g <= 6024; g++) {
            if (!strcmp(genre_name(g), "Other")) continue;
            auto top = db_genre(g, 1);
            if (top.empty()) continue;
            s += "<a class=li href=\"" + base + "/s/category?g=" + esc(genre_name(g)) + "\"><img class=ic src=\"" + base + "/s/img/icon/" +
                 num(top[0].id) + "-57.png\"><div class=info><div class=t>" + esc(genre_name(g)) + "</div></div></a>";
        }
        return ok_html(r, html_page("Categories", s + "</div>"));
    }
    if (p == "category") {
        std::string g = query_get(query, "g");
        return ok_html(r, list_html(g, ptrs(db_genre(genre_id(g), 100)), base, false));
    }
    if (p == "search") return ok_html(r, search_html(base, query_get(query, "term")));
    if (p == "hints") {   // suggestions while typing (Apple's MZSearchHints format): app names, best known first
        std::string q = query_get(query, "q"), items;
        if (q.empty()) q = query_get(query, "term");
        std::vector<std::string> seen;
        for (auto& a : db_hints(q, 10)) {
            std::string t = a.title.size() > 40 ? a.title.substr(0, a.title.find_last_of(' ', 40)) : a.title;
            if (std::find(seen.begin(), seen.end(), lower(t)) != seen.end()) continue;
            seen.push_back(lower(t));
            items += "<dict>" + kv("term", t) + ki("priority", (long long)(100 - seen.size())) +
                     kv("url", base + "/s/app/" + num(a.id)) + "</dict>";   // a suggestion opens its app page
        }
        return ok_plist(r, plist(kv("title", "Suggestions") + "<key>hints</key><array>" + items + "</array>"));
    }
    if (p == "updates" || p == "updates-check")
        return ok_plist(r, plist(kv("page-type", "software-updates") + kv("title", "Updates") + "<key>items</key><array></array>"));
    if (p.rfind("app/", 0) == 0) {   // the iOS 6 app page (web); ?v=<apps row> shows that version
        App a;
        if (!find_app(atoll(p.c_str() + 4), &a, nullptr, query_get(query, "v"))) return;
        return ok_html(r, app_page_html(a, base));
    }
    if (p.rfind("versions/", 0) == 0) {   // the versions that run on this iOS; ?cur=<row> is ticked
        App a;
        if (!find_app(atoll(p.c_str() + 9), &a, nullptr, query_get(query, "cur"))) return;
        return ok_html(r, versions_html(a, base));
    }
    if (p.rfind("item/", 0) == 0) {   // the same app as a store item page (plist)
        App a;
        if (!find_app(atoll(p.c_str() + 5), &a)) return;
        std::string it = item_dict(a, base, true);
        return ok_plist(r, plist(kv("page-type", "software") + kv("title", a.title) + "<key>item-metadata</key>" + it +
                                 "<key>items</key><array>" + it + "</array>"));
    }
    if (p == "buy") {
        App a;
        if (!find_app(parse_adam_id(body), &a, nullptr, body_param(body, "appRow"))) return ok_plist(r, buy_refusal("Item Not Available", "This item is no longer in the store."));
        if (a.ipa.empty() && a.url.empty())
            return ok_plist(r, buy_refusal("Not Compatible", "\"" + a.title + "\" has no version in the archive for iOS " + vname(g_os) + "."));
        fprintf(stderr, "[store] buy %s %s (%s)\n", a.bundle.c_str(), a.version.c_str(), a.ipa.empty() ? a.url.c_str() : a.ipa.c_str());
        store_purchase_started();
        return ok_plist(r, buy_reply(a, base));
    }
    if (p == "log") { fprintf(stderr, "[store-js] %s\n", query_get(query, "m").c_str()); return ok(r, "text/plain", ""); }
    if (p == "done") return ok_plist(r, plist(ki("status", 0)));
    if (p.rfind("ipa/", 0) == 0) {
        App a;
        if (!find_app(atoll(p.c_str() + 4), &a, nullptr, query_get(query, "row"))) return;
        r->type = "application/octet-stream";
        if (!a.ipa.empty()) { r->code = 200; r->file = a.ipa; return; }
        if (!web_url(a.url)) return;
        std::string dir = safe_name(a.app_row) ? cache_dir("ipa") : std::string(), file = dir + "/" + a.app_row + ".ipa";
        struct stat st;
        if (!dir.empty() && stat(file.c_str(), &st) == 0) { r->code = 200; r->file = file; return; }
        // Not cached: stream it from the archive while writing the cache (renamed into place once complete).
        std::string err;
        ipsw::DevPtr dev = ipsw::open_http(a.url, &err);
        if (!dev) { fprintf(stderr, "[store] %s: %s\n", a.url.c_str(), err.c_str()); r->code = 502; return; }
        fprintf(stderr, "[store] fetching %s (%llu bytes)\n", a.bundle.c_str(), (unsigned long long)dev->size());
        struct Tee {
            FILE* f = nullptr; uint64_t done = 0; std::string part, file;
            ~Tee() { if (f) { fclose(f); unlink(part.c_str()); } }   // request ended early (Range, cancel): drop it
        };
        static std::atomic<unsigned> seq{0};
        auto tee = std::make_shared<Tee>();
        tee->file = file;
        tee->part = file + ".part" + num(++seq);
        if (!dir.empty()) tee->f = fopen(tee->part.c_str(), "wb");
        uint64_t size = dev->size();
        r->code = 200;
        r->stream_size = size;
        r->stream = [dev, tee, size](uint64_t off, void* buf, size_t len) {
            if (!dev->read(off, buf, len)) {
                if (tee->f) { fclose(tee->f); tee->f = nullptr; unlink(tee->part.c_str()); }
                return false;
            }
            if (tee->f && off == tee->done) {
                fwrite(buf, 1, len, tee->f);
                tee->done += len;
                if (tee->done == size) {
                    fclose(tee->f);
                    tee->f = nullptr;
                    // Kept for later installs only if it opens: a source that states a wrong size would otherwise
                    // leave a cut-off file that every retry is given. An IPA's directory is at its end.
                    std::string id;
                    if (ipa_read_info(tee->part, &id, nullptr, nullptr, nullptr)) rename(tee->part.c_str(), tee->file.c_str());
                    else {
                        fprintf(stderr, "[store] %s: not a complete IPA, not kept (wrong size at the source?)\n", tee->file.c_str());
                        unlink(tee->part.c_str());
                    }
                }
            }
            return true;
        };
        return;
    }
    if (p.rfind("img/", 0) == 0) {
        std::string png;
        std::string rest = p.substr(4);
        if (rest.rfind("tab/", 0) == 0) {
            std::string n = rest.substr(4, rest.find_first_of("@.") - 4);
            std::string v = query_get(query, "v");
            png = cached_png(p + "?" + v, [&] { return tab_png(n, v); });
        } else {
            size_t sl = rest.find('/');
            if (sl == std::string::npos) return;
            std::string kind = rest.substr(0, sl), file = rest.substr(sl + 1);
            long long id = atoll(file.c_str());
            int sub = 0;
            if (size_t dash = file.find('-'); dash != std::string::npos) sub = atoi(file.c_str() + dash + 1);
            std::map<long long, std::vector<uint8_t>> icons;
            App a;
            std::string vrow = query_get(query, "v");   // a chosen version: its own icon
            if (!find_app(id, &a, &icons, vrow)) return;
            if (a.db && !vrow.empty() && a.app_row == vrow) a.icon_id = a.app_row;
            std::vector<uint8_t> own;
            if (auto it = icons.find(id); it != icons.end()) own = it->second;    // the IPA's own icon
            else if (a.db) { std::string i = db_icon(a); own.assign(i.begin(), i.end()); }
            if (kind == "icon") {
                if (!own.empty())
                    png = cached_png(p + "?" + vrow, [&] { return mask_icon(std::string(own.begin(), own.end()), sub == 57 ? 57 : 114); });
                else png = cached_png(p, [&] { return icon_png(a, sub == 57 ? 114 : 228); });
            } else if (kind == "shot" && a.db) {   // period screenshot (Wayback Machine), kept on disk
                Period L = period_meta(a);
                if (sub < 0 || sub >= (int)L.shots.size()) return;
                std::string dir = cache_dir("shots"), f = dir + "/" + std::to_string(fnv(L.shots[sub].url)) + ".png";
                if (dir.empty() || !read_file(f, &png) || png.size() < 8) {
                    png = period_shot_png(L.shots[sub]);
                    if (!png.empty() && !dir.empty())
                        if (FILE* o = fopen((f + ".part").c_str(), "wb")) { fwrite(png.data(), 1, png.size(), o); fclose(o); rename((f + ".part").c_str(), f.c_str()); }
                }
            } else if (kind == "shot") png = cached_png(p, [&] { return shot_png(a, sub); });
            else if (kind == "banner") png = cached_png(p, [&] { return banner_png(a, sub, own.empty() ? nullptr : &own); });
        }
        if (png.empty()) return;
        return ok(r, png.compare(0, 2, "\xff\xd8") == 0 ? "image/jpeg" : "image/png", png);
    }
}

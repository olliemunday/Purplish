// appinstalld: IPA inbox watcher in the guest (started at boot by syslogd-wrap). The host drops IPAs into
// /private/var/mobile/Media/Purplish/inbox/ (as .<name>.part, then renamed to <name>.ipa) while iOS runs; each one
// is moved to work/ and installed with MobileInstallationInstall (guest installd, as on a real phone: container,
// installation cache, LaunchServices, SpringBoard icon). Progress and the result go to Purplish/status, one line,
// rewritten each time (tmp + rename):  <state>\t<percent>\t<file name>\t<detail>
//   state: idle | installing | done | failed;  detail: installd's Status, or the error.
// App Store path first (store_install): when the host runs its IPA server (apprt/shared/ipa_server.h; URL in
// Purplish/server), the IPA goes into itunesstored's download queue as a "software" SSDownload (no prompt), so
// SpringBoard shows the placeholder icon with its progress bar and itunesstored installs the app through installd. If itunesstored never fetches the IPA, the direct MobileInstallationInstall path runs.
// Needs installd's allowedSPI entitlement (appinstalld.entitlements, read from the signature by the emulator's AMFI)
// and an unsigned-app-friendly libmis (the emulator's Kernel::patch_mis). Built by build.sh (armv7, stub libSystem).
typedef const void* CFTypeRef; typedef CFTypeRef CFStringRef, CFDictionaryRef, CFAllocatorRef, CFNumberRef;
typedef unsigned long CFTypeID;
typedef struct DIR DIR;
struct dirent { unsigned long long d_ino, d_seekoff; unsigned short d_reclen, d_namlen; unsigned char d_type; char d_name[1024]; };
int open(const char*, int, ...); int close(int); long write(int, const void*, unsigned long);
int rename(const char*, const char*); int link(const char*, const char*); int unlink(const char*); int mkdir(const char*, unsigned short); int chmod(const char*, unsigned short);
DIR* opendir(const char*); struct dirent* readdir(DIR*); int closedir(DIR*);
unsigned long strlen(const char*); int strcmp(const char*, const char*); int memcmp(const void*, const void*, unsigned long);
int snprintf(char*, unsigned long, const char*, ...); int usleep(unsigned); int getpid(void); int kill(int, int);
long read(int, void*, unsigned long);
void _exit(int); int fork(void); int execv(const char*, char* const*); int waitpid(int, int*, int);
void* dlopen(const char*, int); void* dlsym(void*, const char*);
long time(long*); int notify_post(const char*);
void* objc_getClass(const char*); void* sel_registerName(const char*); void* objc_msgSend(void*, void*, ...);


#define DIRP "/private/var/mobile/Media/Purplish"
#define O_WRONLY 1
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define O_EXCL 0x800
#define O_APPEND 8

static void* cf;
static CFTypeRef plist_any(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*);
static CFStringRef (*mkstr)(CFAllocatorRef, const char*, unsigned);
static CFTypeRef (*dget)(CFDictionaryRef, const void*);
static int (*sget)(CFStringRef, char*, long, unsigned);
static int (*nget)(CFNumberRef, long, void*);
static CFTypeID (*typeid_of)(CFTypeRef);
static CFTypeID str_tid, num_tid;
static CFStringRef k_status, k_percent, k_error;
static char cur[256];   // file being installed
static char last_err[256];   // installd's Error from the callback, for the result line

static void put_status(const char* state, int pct, const char* name, const char* detail) {
    char b[700];
    int n = snprintf(b, sizeof b, "%s\t%d\t%s\t%s\n", state, pct, name, detail);
    int fd = open(DIRP "/status.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    write(fd, b, (unsigned long)n);
    close(fd);
    chmod(DIRP "/status.tmp", 0644);
    rename(DIRP "/status.tmp", DIRP "/status");
    fd = open(DIRP "/log", O_WRONLY | O_CREAT | O_APPEND, 0644);   // history (the host trims it)
    if (fd >= 0) { write(fd, b, (unsigned long)n); close(fd); }
}

static int cfstr(CFTypeRef v, char* out, long n) {
    out[0] = 0;
    return v && typeid_of(v) == str_tid && sget(v, out, n, 0x08000100);
}

static void cb(CFDictionaryRef d, void* ctx) {
    (void)ctx;
    char st[160] = "", err[256] = "";
    int pct = -1;
    cfstr(dget(d, k_status), st, sizeof st);
    CFTypeRef p = dget(d, k_percent);
    if (p && typeid_of(p) == num_tid) nget(p, 3 /* kCFNumberSInt32Type */, &pct);
    if (cfstr(dget(d, k_error), err, sizeof err)) { snprintf(last_err, sizeof last_err, "%s", err); put_status("installing", pct < 0 ? 0 : pct, cur, err); }
    else put_status("installing", pct < 0 ? 0 : pct, cur, st[0] ? st : "Working");
}

static int ends_with(const char* s, const char* suf) {
    unsigned long a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}


// ---- App Store path ----
static CFTypeRef (*mi_lookup)(CFDictionaryRef);
static CFStringRef k_path;

static int read_small(const char* path, char* out, long n) {
    out[0] = 0;
    int fd = open(path, 0);
    if (fd < 0) return 0;
    long r = read(fd, out, n - 1);
    close(fd);
    if (r <= 0) return 0;
    out[r] = 0;
    return 1;
}
static int exists(const char* path) { int fd = open(path, 0); if (fd < 0) return 0; close(fd); return 1; }
static void pct_enc(const char* s, char* o, long n) {
    static const char h[] = "0123456789ABCDEF";
    long j = 0;
    for (; *s && j < n - 4; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') o[j++] = (char)c;
        else { o[j++] = '%'; o[j++] = h[c >> 4]; o[j++] = h[c & 15]; }
    }
    o[j] = 0;
}
// ctime of <app path>/Info.plist for an installed bundle id, or -1 (stat64 layout, armv7: st_ctimespec at 44).
// iOS 8+ has no MobileInstallationLookup: LaunchServices says where it is, and itunesstored's placeholder app (a bundle
// of its own, with an Info.plist) does not count.
static void* msg0(void* o, const char* sel);
static void* msg1(void* o, const char* sel, const void* a);
static int ls_app_path(CFStringRef bid, char* path, long n) {
    path[0] = 0;
    void* pool = msg0(msg0(objc_getClass("NSAutoreleasePool"), "alloc"), "init");
    void* p = msg1(objc_getClass("LSApplicationProxy"), "applicationProxyForIdentifier:", bid);
    if (p && ((long)msg0(p, "isInstalled") & 0xff) && !((long)msg0(p, "isPlaceholder") & 0xff)) {
        void* u = msg0(p, "bundleURL");
        if (u) cfstr(msg0(u, "path"), path, n);
    }
    msg0(pool, "drain");
    return path[0] != 0;
}
static long installed_ctime(CFStringRef bid) {
    CFTypeRef all = mi_lookup ? mi_lookup(0) : 0;
    if (mi_lookup && !all) return -1;
    long t = -1;
    char path[600];
    CFTypeRef app = all ? dget(all, bid) : 0;
    if (all ? app && cfstr(dget(app, k_path), path, 500) : ls_app_path(bid, path, 500)) {
        unsigned long l = strlen(path);
        snprintf(path + l, sizeof path - l, "/Info.plist");
        unsigned char st[160];
        // stat64 is not exported before iOS 4.3; there plain stat is already the stat64 syscall (338), same layout.
        static int (*st64)(const char*, void*);
        if (!st64) { void* ls = dlopen("/usr/lib/libSystem.B.dylib", 1); st64 = dlsym(ls, "stat64"); if (!st64) st64 = dlsym(ls, "stat"); }
        if (st64 && st64(path, st) == 0) t = *(long*)(st + 44);
    }
    void (*rel)(CFTypeRef) = dlsym(cf, "CFRelease");
    if (all) rel(all);
    return t;
}

// itunesstored's own record of a download (Media/Downloads/downloads.<n>.sqlitedb): 1 finished, -1 failed (err gets
// installd's error name when there is one), 0 still going or unknown. appinstalld runs no run loop, so SSDownloadQueue's
// client-side objects never update; the database is what itunesstored itself writes.
// iOS 4 keeps no database: Media/Downloads/manifest.plist holds each download as a keyed archive (class Download,
// "failed" set when it gave up, e.g. installd's DeviceOSVersionTooLow). Failed entries stay there (cancelDownload:
// does not drop them), so only more failed entries for bid than when it was queued (manifest_base) count. Returns the
// number of failed entries for bid; err is set when that is past manifest_base. No error name there.
static int manifest_base = -1;
static int manifest_failed(const char* bid, char* err, long errn) {
    static unsigned char buf[512 << 10];
    int fd = open("/private/var/mobile/Media/Downloads/manifest.plist", 0);
    if (fd < 0) return 0;
    long n = 0;
    for (long k; n < (long)sizeof buf && (k = read(fd, buf + n, sizeof buf - n)) > 0;) n += k;
    close(fd);
    CFTypeRef (*mkdata)(CFAllocatorRef, const void*, long) = dlsym(cf, "CFDataCreate");
    CFTypeRef (*plist)(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*) = plist_any;
    CFTypeRef (*aget)(CFTypeRef, long) = dlsym(cf, "CFArrayGetValueAtIndex");
    long (*acount)(CFTypeRef) = dlsym(cf, "CFArrayGetCount");
    CFTypeID (*dtid)(void) = dlsym(cf, "CFDictionaryGetTypeID");
    CFTypeID (*atid)(void) = dlsym(cf, "CFArrayGetTypeID");
    void (*rel)(CFTypeRef) = dlsym(cf, "CFRelease");
    const CFTypeRef* yes = dlsym(cf, "kCFBooleanTrue");
    if (n <= 0 || !mkdata || !plist || !aget || !acount || !dtid || !atid || !rel || !yes) return 0;
    CFTypeRef data = mkdata(0, buf, n);
    CFTypeRef root = data ? plist(0, data, 0, 0, 0) : 0;
    CFTypeRef reps = root && typeid_of(root) == dtid() ? dget(root, mkstr(0, "representations", 0x08000100)) : 0;
    int r = 0;
    for (long i = 0; reps && typeid_of(reps) == atid() && i < acount(reps); i++) {
        CFTypeRef one = plist(0, aget(reps, i), 0, 0, 0);
        CFTypeRef objs = one && typeid_of(one) == dtid() ? dget(one, mkstr(0, "$objects", 0x08000100)) : 0;
        int mine = 0, failed = 0;
        for (long j = 0; objs && typeid_of(objs) == atid() && j < acount(objs); j++) {
            CFTypeRef o = aget(objs, j);
            char t[300];
            if (typeid_of(o) == str_tid) { if (cfstr(o, t, sizeof t) && !strcmp(t, bid)) mine = 1; }
            else if (typeid_of(o) == dtid() && dget(o, mkstr(0, "failed", 0x08000100)) == *yes) failed = 1;
        }
        if (mine && failed) r++;
        if (one) rel(one);
    }
    if (root) rel(root);
    if (data) rel(data);
    if (err && manifest_base >= 0 && r > manifest_base) snprintf(err, errn, "%s", "iOS could not install it");
    return r;
}

static int store_phase(const char* bid, char* err, long errn) {
    static void* sq;
    static int (*sq_open)(const char*, void**, int, const char*);
    static int (*sq_prep)(void*, const char*, int, void**, const char**);
    static int (*sq_bind)(void*, int, const char*, int, void*);
    static int (*sq_step)(void*);
    static const char* (*sq_text)(void*, int);
    static const void* (*sq_blob)(void*, int);
    static int (*sq_bytes)(void*, int);
    static int (*sq_fin)(void*);
    static int (*sq_close)(void*);
    err[0] = 0;
    if (!sq) {
        if (!(sq = dlopen("/usr/lib/libsqlite3.dylib", 1))) return 0;
        sq_open = dlsym(sq, "sqlite3_open_v2"); sq_prep = dlsym(sq, "sqlite3_prepare_v2"); sq_bind = dlsym(sq, "sqlite3_bind_text");
        sq_step = dlsym(sq, "sqlite3_step"); sq_text = dlsym(sq, "sqlite3_column_text"); sq_blob = dlsym(sq, "sqlite3_column_blob");
        sq_bytes = dlsym(sq, "sqlite3_column_bytes"); sq_fin = dlsym(sq, "sqlite3_finalize"); sq_close = dlsym(sq, "sqlite3_close");
    }
    if (!sq_open || !sq_prep || !sq_bind || !sq_step || !sq_text || !sq_blob || !sq_bytes || !sq_fin || !sq_close) return 0;
    char db[400] = "";
    DIR* d = opendir("/private/var/mobile/Media/Downloads");
    if (!d) return 0;
    for (struct dirent* e; (e = readdir(d));)
        if (!memcmp(e->d_name, "downloads.", 10) && ends_with(e->d_name, ".sqlitedb")) {
            snprintf(db, sizeof db, "/private/var/mobile/Media/Downloads/%s", e->d_name);
            break;
        }
    closedir(d);
    if (!db[0]) return manifest_base >= 0 && manifest_failed(bid, err, errn) > manifest_base ? -1 : 0;
    void* h = 0; void* st = 0;
    int r = 0;
    if (sq_open(db, &h, 1 /* SQLITE_OPEN_READONLY */, 0) == 0 &&
        sq_prep(h, "SELECT s.phase, s.download_error FROM download d JOIN download_state s ON s.download_id = d.pid "
                   "WHERE d.bundle_id = ? ORDER BY d.ROWID DESC LIMIT 1", -1, &st, 0) == 0 &&
        sq_bind(st, 1, bid, -1, (void*)-1 /* SQLITE_TRANSIENT */) == 0 && sq_step(st) == 100 /* SQLITE_ROW */) {
        const char* ph = sq_text(st, 0);
        if (ph && !strcmp(ph, "SSDownloadPhaseFinished")) r = 1;
        else if (ph && !strcmp(ph, "SSDownloadPhaseFailed")) {
            r = -1;
            // download_error: a binary plist {0: code, 1: domain, 2: {SSErrorInstallErrorNameKey: <installd error>}}
            CFTypeRef (*mkdata)(CFAllocatorRef, const void*, long) = dlsym(cf, "CFDataCreate");
            CFTypeRef (*plist)(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*) = plist_any;
            void (*rel)(CFTypeRef) = dlsym(cf, "CFRelease");
            CFTypeID (*dtid)(void) = dlsym(cf, "CFDictionaryGetTypeID");
            int n = sq_bytes(st, 1);
            const void* b = sq_blob(st, 1);
            CFTypeRef data = b && n > 0 && mkdata ? mkdata(0, b, n) : 0;
            CFTypeRef root = data && plist ? plist(0, data, 0, 0, 0) : 0;
            if (root && dtid && typeid_of(root) == dtid()) {
                CFTypeRef info = dget(root, mkstr(0, "2", 0x08000100));
                if (info && typeid_of(info) == dtid()) cfstr(dget(info, mkstr(0, "SSErrorInstallErrorNameKey", 0x08000100)), err, errn);
            }
            if (root) rel(root);
            if (data) rel(data);
        }
    }
    if (st) sq_fin(st);
    if (h) sq_close(h);
    return r;
}

// CFPropertyListCreateWithData is iOS 4+; iOS 3 has only CFPropertyListCreateFromXMLData (reads binary plists too).
static CFTypeRef plist_any(CFAllocatorRef a, CFTypeRef d, unsigned long o, long* fmt, void* err) {
    static CFTypeRef (*w)(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*);
    static CFTypeRef (*x)(CFAllocatorRef, CFTypeRef, unsigned long, void*);
    if (!w && !x) { w = dlsym(cf, "CFPropertyListCreateWithData"); if (!w) x = dlsym(cf, "CFPropertyListCreateFromXMLData"); }
    return w ? w(a, d, o, fmt, err) : x ? x(a, d, o, 0) : 0;
}
static void* msg0(void* o, const char* sel) { return ((void* (*)(void*, void*))objc_msgSend)(o, sel_registerName(sel)); }
static void* msg1(void* o, const char* sel, const void* a) { return ((void* (*)(void*, void*, const void*))objc_msgSend)(o, sel_registerName(sel), a); }

// Returns 1 if itunesstored took the IPA (final status written), 0 to use the direct path.
// The download is built here from the server's manifest item and queued with SSDownloadQueue under an explicit "prod"
// bag-type policy, so it uses the bag the host pre-seeded into itunesstored's cache (ipa_server_seed_prefs) instead of
// Apple's signed bag, which iOS 6 cannot verify.
static int proc_pid(const char* comm);
static void jbme_progress(const char* line) {
    int fd = open(DIRP "/.jbme-progress", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    write(fd, line, strlen(line));
    close(fd);
    rename(DIRP "/.jbme-progress", DIRP "/jbme-progress");
}
// installd is unpacking a package: it stages in /var/tmp/install_staging.XXXXXX.
static int install_staging(void) {
    DIR* d = opendir("/private/var/tmp");
    if (!d) return 0;
    int r = 0;
    for (struct dirent* e; !r && (e = readdir(d));) r = !memcmp(e->d_name, "install_staging.", 16);
    closedir(d);
    return r;
}
// Total size of the files itunesstored downloads into (Media/Downloads, manifest excluded): -1 if it cannot tell.
static long long downloads_bytes(void) {
    DIR* d = opendir("/private/var/mobile/Media/Downloads");
    if (!d) return -1;
    long long n = 0;
    char p[600];
    unsigned char st[160];   // stat64 layout (armv7): st_size at 60
    static int (*st64)(const char*, void*);
    if (!st64) { void* ls = dlopen("/usr/lib/libSystem.B.dylib", 1); st64 = dlsym(ls, "stat64"); if (!st64) st64 = dlsym(ls, "stat"); }
    for (struct dirent* e; st64 && (e = readdir(d));) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "manifest.plist")) continue;
        snprintf(p, sizeof p, "/private/var/mobile/Media/Downloads/%s", e->d_name);
        if (st64(p, st) == 0) n += *(long long*)(st + 60);
    }
    closedir(d);
    return n;
}

static int store_install(const char* name) {
    char base[200], url[1400], enc[1100], side[600], info[600], bid[300] = "";
    if (!read_small(DIRP "/server", base, sizeof base)) return 0;
    for (char* p = base; *p; p++) if (*p == '\n' || *p == '\r') *p = 0;
    if (!base[0]) return 0;
    void* fw = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    void* ss = dlopen("/System/Library/PrivateFrameworks/StoreServices.framework/StoreServices", 1);
    void* c_md = ss ? objc_getClass("SSDownloadMetadata") : 0;
    void* c_dl = ss ? objc_getClass("SSDownload") : 0;
    void* c_q = ss ? objc_getClass("SSDownloadQueue") : 0;
    // iOS 3 has no StoreServices: the same queue lives in iTunesStore.framework (ISDownloadQueue, ISDownload,
    // ISMutableDownloadMetadata, ISAsset), with int asset types.
    int ios3 = 0;
    if (!c_md || !c_dl || !c_q) {
        void* its = dlopen("/System/Library/PrivateFrameworks/iTunesStore.framework/iTunesStore", 1);
        c_md = its ? objc_getClass("ISMutableDownloadMetadata") : 0;
        c_dl = its ? objc_getClass("ISDownload") : 0;
        c_q = its ? objc_getClass("ISDownloadQueue") : 0;
        ios3 = c_md && c_dl && c_q && objc_getClass("ISAsset");
    }
    void* c_url = fw ? objc_getClass("NSURL") : 0;
    void* c_data = fw ? objc_getClass("NSData") : 0;
    CFTypeRef (*plist)(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*) = plist_any;
    CFTypeRef (*aget)(CFTypeRef, long) = dlsym(cf, "CFArrayGetValueAtIndex");
    long (*acount)(CFTypeRef) = dlsym(cf, "CFArrayGetCount");
    CFTypeRef (*amake)(CFAllocatorRef, const void**, long, const void*) = dlsym(cf, "CFArrayCreate");
    const void* acb = dlsym(cf, "kCFTypeArrayCallBacks");
    if (!c_md || !c_dl || !c_q || !c_url || !c_data || !plist || !aget || !acount || !amake) {
        put_status("installing", 0, cur, "StoreServices not available: direct install");
        return 0;
    }
    snprintf(side, sizeof side, DIRP "/work/.%s.fetched", name); unlink(side);
    snprintf(info, sizeof info, DIRP "/work/.%s.info", name); unlink(info);
    pct_enc(name, enc, sizeof enc);
    snprintf(url, sizeof url, "%s/m/%s", base, enc);

    // NSAutoreleasePool, not objc_autoreleasePoolPush/Pop: iOS 4's libobjc has no such functions.
    void* pool = msg0(msg0(objc_getClass("NSAutoreleasePool"), "alloc"), "init");
    void* q = 0; void* dl = 0;
    const char* why = 0;
    if (ios3) {
        // Open the queue first: launchd starts itunesstored for it (~1.5 s on iOS 3), so it comes up while we fetch
        // the manifest instead of after. Stop a running one first: same stale-daemon "Waiting..." as iOS 4.
        int pid = proc_pid("itunesstored");
        if (pid > 0) {
            kill(pid, 15);
            for (int k = 0; k < 50 && proc_pid("itunesstored") > 0; k++) usleep(100000);
        }
        q = ((void* (*)(void*, void*, int))objc_msgSend)(msg0(c_q, "alloc"), sel_registerName("initWithAssetTypes:"), 4);
    }
    void* u = msg1(c_url, "URLWithString:", mkstr(0, url, 0x08000100));
    void* data = u ? msg1(c_data, "dataWithContentsOfURL:", u) : 0;
    CFTypeRef root = data ? plist(0, data, 0, 0, 0) : 0;
    CFTypeRef items = root ? dget(root, mkstr(0, "items", 0x08000100)) : 0;
    CFTypeRef item = items && acount(items) > 0 ? aget(items, 0) : 0;
    // Manifest item -> SSDownloadMetadata (the manifest's keys are not SSDownloadMetadata's, so field by field).
    CFTypeRef meta = item ? dget(item, mkstr(0, "metadata", 0x08000100)) : 0;
    CFTypeRef assets = item ? dget(item, mkstr(0, "assets", 0x08000100)) : 0;
    CFStringRef pkg = 0, img = 0;
    for (long i = 0; assets && i < acount(assets); i++) {
        CFTypeRef a = aget(assets, i);
        char k[64];
        if (!cfstr(dget(a, mkstr(0, "kind", 0x08000100)), k, sizeof k)) continue;
        if (!strcmp(k, "software-package")) pkg = dget(a, mkstr(0, "url", 0x08000100));
        else if (!strcmp(k, "display-image")) img = dget(a, mkstr(0, "url", 0x08000100));
    }
    void* md = 0;
    if (meta && pkg && ios3) {
        void* (*dmake)(const void*, long, const void*, const void*) = dlsym(cf, "CFDictionaryCreateMutable");
        md = dmake ? msg1(msg0(c_md, "alloc"), "initWithDictionary:", dmake(0, 0, dlsym(cf, "kCFTypeDictionaryKeyCallBacks"),
                                                                         dlsym(cf, "kCFTypeDictionaryValueCallBacks"))) : 0;
    } else if (meta && pkg) md = msg1(msg0(c_md, "alloc"), "initWithKind:", mkstr(0, "software", 0x08000100));
    if (!md) why = data ? "bad manifest" : "manifest not served";
    else if (ios3) {
        // iOS 3 (iTunesStore.framework): ISAsset type 4 = software (ISAssetTypeForDownloadKind); the download is
        // alloc/init + setAssets:/setMetadata:; the queue takes an asset-type mask.
        msg1(md, "setKind:", mkstr(0, "software", 0x08000100));
        if (img) msg1(md, "setDisplayableArtworkURL:", msg1(c_url, "URLWithString:", img));
        CFTypeRef v;
        if ((v = dget(meta, mkstr(0, "title", 0x08000100)))) msg1(md, "setTitle:", v);
        if ((v = dget(meta, mkstr(0, "bundle-identifier", 0x08000100)))) { msg1(md, "setBundleID:", v); cfstr(v, bid, sizeof bid); }
        if ((v = dget(meta, mkstr(0, "bundle-version", 0x08000100))))
            ((void (*)(void*, void*, const void*, const void*))objc_msgSend)(md, sel_registerName("setValue:forMetadataKey:"), v, mkstr(0, "bundleVersion", 0x08000100));
        void* as = ((void* (*)(void*, void*, void*, int))objc_msgSend)(objc_getClass("ISAsset"),
            sel_registerName("externalAssetWithURL:type:"), msg1(c_url, "URLWithString:", pkg), 4);
        dl = as ? msg0(msg0(c_dl, "alloc"), "init") : 0;
        if (dl) {
            const void* one[1] = { as };
            msg1(dl, "setAssets:", amake(0, one, 1, acb));
            msg1(dl, "setMetadata:", md);
        }
        char e0[8];
        manifest_base = -1;
        manifest_base = bid[0] ? manifest_failed(bid, e0, sizeof e0) : -1;
        if (!dl || !q) why = "no ISDownload";
        else {
            msg1(q, "addDownload:", dl);
            // iOS 3.0 has no +postTriggerDownloadNotifications (unrecognized selector throws); there itunesstored
            // starts the download on the add message itself.
            if (((int (*)(void*, void*, void*))objc_msgSend)(c_q, sel_registerName("respondsToSelector:"),
                                                              sel_registerName("postTriggerDownloadNotifications")) & 0xff)
                msg0(c_q, "postTriggerDownloadNotifications");
        }
    } else {
        // iOS 5+: the metadata names the package and SSDownload is built from it. iOS 4 has neither
        // setPrimaryAssetURL: nor initWithDownloadMetadata:: the package is an SSDownloadAsset (software) and
        // the download is initWithAssets:metadata:.
        void* c_as = objc_getClass("SSDownloadAsset");
        int ios4 = !(((int (*)(void*, void*, void*))objc_msgSend)(c_dl, sel_registerName("instancesRespondToSelector:"),
                                                                  sel_registerName("initWithDownloadMetadata:")) & 0xff);
        if (!ios4) msg1(md, "setPrimaryAssetURL:", msg1(c_url, "URLWithString:", pkg));
        if (img) msg1(md, "setThumbnailImageURL:", msg1(c_url, "URLWithString:", img));
        CFTypeRef v;
        if ((v = dget(meta, mkstr(0, "title", 0x08000100)))) msg1(md, "setTitle:", v);
        if ((v = dget(meta, mkstr(0, "bundle-identifier", 0x08000100)))) { msg1(md, "setBundleIdentifier:", v); cfstr(v, bid, sizeof bid); }
        if ((v = dget(meta, mkstr(0, "bundle-version", 0x08000100))))
            ((void (*)(void*, void*, const void*, const void*))objc_msgSend)(md, sel_registerName("setValue:forMetadataKey:"), v, mkstr(0, "bundleVersion", 0x08000100));
        if (!ios4) dl = msg1(msg0(c_dl, "alloc"), "initWithDownloadMetadata:", md);
        else if (c_as) {
            // iOS 4's asset type is an int (StoreServices' SSDownloadKindForAssetType table): software is 9 on 4.2.1
            // and 4.3.5 but 10 on 4.0 (9 = podcast there: "cannot be played on this iPhone"), so ask StoreServices.
            // Any non-software value makes itunesstored finish it as media (iTunes DB import) and delete the IPA.
            int (*type_for_kind)(CFTypeRef) = ss ? dlsym(ss, "SSAssetTypeForDownloadKind") : 0;
            int sw = type_for_kind ? type_for_kind(mkstr(0, "software", 0x08000100)) : 9;
            if (sw <= 0) sw = 9;
            void* as = ((void* (*)(void*, void*, void*, int))objc_msgSend)(c_as, sel_registerName("assetWithURL:type:"),
                msg1(c_url, "URLWithString:", pkg), sw);
            const void* one[1] = { as };
            dl = as ? ((void* (*)(void*, void*, CFTypeRef, void*))objc_msgSend)(msg0(c_dl, "alloc"),
                sel_registerName("initWithAssets:metadata:"), amake(0, one, 1, acb), md) : 0;
        }
        // Pin the download to the "prod" URL bag: the host pre-seeds itunesstored's cache with that bag (see
        // ipa_server_seed_prefs), and the download's network constraints then come from it. Left unset (or
        // initWithNetworkConstraints:) the policy defaults to the "external-prod" bag type, which has no cached bag,
        // so the download waits forever and we fall back to a direct install.
        void* c_pol = objc_getClass("SSDownloadPolicy");
        void* pol = c_pol ? ((void* (*)(void*, void*, const void*, const void*))objc_msgSend)(
            msg0(c_pol, "alloc"), sel_registerName("initWithDownloadKind:URLBagType:"),
            mkstr(0, "software", 0x08000100), mkstr(0, "prod", 0x08000100)) : 0;
        if (dl && pol) msg1(dl, "setDownloadPolicy:", pol);
        // iOS 4: an itunesstored that is already running (it starts at boot and loads the bag) takes the download
        // (fetches the icon) but never starts it; SpringBoard shows "Waiting..." for good. One that launchd starts for
        // this add starts it at once. So stop the running one first (launchd starts it again on our message).
        if (ios4) {
            int pid = proc_pid("itunesstored");
            if (pid > 0) {
                kill(pid, 15);
                for (int k = 0; k < 50 && proc_pid("itunesstored") > 0; k++) usleep(100000);
            }
        }
        const void* kinds[1] = { mkstr(0, "software", 0x08000100) };
        q = msg1(msg0(c_q, "alloc"), "initWithDownloadKinds:", amake(0, kinds, 1, acb));
        char e0[8];
        manifest_base = -1;
        manifest_base = bid[0] ? manifest_failed(bid, e0, sizeof e0) : -1;   // iOS 4: failures from before this install
        if (!dl || !q) why = "no SSDownload";
        else if (!(((int (*)(void*, void*, void*))objc_msgSend)(q, sel_registerName("addDownload:"), dl) & 0xff)) why = "addDownload refused";
    }
    if (why) {
        msg0(pool, "drain");
        char m[160]; snprintf(m, sizeof m, "App Store queue: %s: direct install", why);
        put_status("installing", 0, cur, m);
        return 0;
    }
    put_status("installing", 0, cur, "Queued in App Store downloads");
    notify_post("com.apple.itunesstored.triggerdownloads");   // have itunesstored look at its queue now

    // itunesstored has the IPA once it starts fetching it. No fetch in 60 s: cancel it (the placeholder goes) and
    // use the direct path, so there is never a second install. Wall clock: guest sleeps can run long.
    long t0 = time(0);
    int fetched = 0;
    while (time(0) - t0 < 60) {
        if (exists(side)) { fetched = 1; break; }
        usleep(250000);
    }
    if (!fetched) {
        msg1(q, ios3 ? "removeDownload:" : "cancelDownload:", dl);
        usleep(2000000);
        msg0(pool, "drain");
        put_status("installing", 0, cur, "App Store download did not start: direct install");
        return 0;
    }
    // Downloading + installing: SpringBoard's placeholder shows it. Done once installd has (re)written the app.
    // bid came straight from the manifest metadata above (no side-file round-trip, so no read race).
    CFStringRef bs = bid[0] ? mkstr(0, bid, 0x08000100) : 0;
    put_status("installing", 10, cur, "Downloading (App Store)");
    int ok = 0, said = 0;
    char serr[200] = "";
    long t1 = time(0), busy = t1;
    long long dsize = -1;
    while (bs && time(0) - t1 < 1800) {   // 30 min: a big game unpacks slowly under emulation
        if (installed_ctime(bs) >= t0 - 2) { ok = 1; break; }
        // iOS 3: a download itunesstored gives up on (e.g. "transient error") is not marked failed in the manifest, and
        // it never retries. Activity = the bytes under Media/Downloads change, or installd is unpacking it (a staging
        // directory exists; installd itself stays up while we poll MobileInstallationLookup). None for 2 min = stalled.
        if (ios3) {
            long long sz = downloads_bytes();
            if (sz != dsize || install_staging()) { dsize = sz; busy = time(0); }
            else if (time(0) - busy > 120) { ok = -2; break; }
        }
        // itunesstored gave up (e.g. installd's DeviceOSVersionTooLow): cancel it so the placeholder goes, and say why.
        if (store_phase(bid, serr, sizeof serr) < 0) {
            msg1(q, ios3 ? "removeDownload:" : "cancelDownload:", dl);
            ok = -1;
            break;
        }
        if (!said && time(0) - t1 > 5) { put_status("installing", 50, cur, "Installing (App Store)"); said = 1; }
        usleep(1000000);
    }
    if (ok == -2) {   // iOS 3 stall: drop it from the queue (the placeholder goes) and install directly
        msg1(q, "removeDownload:", dl);
        usleep(2000000);
        msg0(pool, "drain");
        unlink(side);
        unlink(info);
        put_status("installing", 0, cur, "App Store download stalled: direct install");
        return 0;
    }
    msg0(pool, "drain");   // q and dl stay alive (not released): itunesstored owns the download now
    unlink(side);
    unlink(info);
    if (ok > 0) put_status("done", 100, cur, "Installed");
    else if (ok < 0) put_status("failed", 0, cur, serr[0] ? serr : "App Store install failed");
    else put_status("failed", 0, cur, bs ? "itunesstored did not finish the install" : "no bundle id from the IPA server");
    return 1;
}



// pid of a process by name (p_comm), 0 if none: sysctl {CTL_KERN, KERN_PROC, KERN_PROC_ALL}, struct kinfo_proc
// (armv7: 492 bytes, p_pid at 24, p_comm at 163). -1 if it cannot tell.
static int proc_pid(const char* comm) {
    static int (*sc)(int*, unsigned, void*, unsigned long*, void*, unsigned long);
    static unsigned char buf[256 * 492];
    if (!sc) { void* ls = dlopen("/usr/lib/libSystem.B.dylib", 1); sc = ls ? dlsym(ls, "sysctl") : 0; }
    if (!sc) return -1;
    int mib[3] = {1, 14, 0};
    unsigned long n = sizeof buf;
    if (sc(mib, 3, buf, &n, 0, 0) != 0) return -1;
    unsigned long l = strlen(comm) + 1;
    for (unsigned long o = 0; o + 492 <= n; o += 492)
        if (!memcmp(buf + o + 163, comm, l)) return *(int*)(buf + o + 24);
    return 0;
}
static int springboard_running(void) { return proc_pid("SpringBoard") != 0; }   // -1 (cannot tell): do not hold installs back

// iOS 8+: MobileInstallationInstall is gone; installs go through LaunchServices (lsd -> installd), which also registers
// the app, so SpringBoard shows its icon. On iOS 8 and 9 this is only the fallback: storeshim.dylib in itunesstored makes it
// take our unsigned URL bag, so the App Store path works. Not on 10: the bag is refused there (the internal-build
// mark that allows it shows on screen from iOS 8, see ipa_server_seed_internal_build), so no placeholder icon.
// The bundle id for the options comes from the host server's manifest (empty without the server).
static void manifest_bid(const char* name, char* out, long n) {
    char base[200], url[1400], enc[1100];
    out[0] = 0;
    if (!read_small(DIRP "/server", base, sizeof base)) return;
    for (char* p = base; *p; p++) if (*p == '\n' || *p == '\r') *p = 0;
    if (!base[0]) return;
    pct_enc(name, enc, sizeof enc);
    snprintf(url, sizeof url, "%s/m/%s", base, enc);
    CFTypeRef (*aget)(CFTypeRef, long) = dlsym(cf, "CFArrayGetValueAtIndex");
    long (*acount)(CFTypeRef) = dlsym(cf, "CFArrayGetCount");
    void* pool = msg0(msg0(objc_getClass("NSAutoreleasePool"), "alloc"), "init");
    void* u = msg1(objc_getClass("NSURL"), "URLWithString:", mkstr(0, url, 0x08000100));
    void* data = u ? msg1(objc_getClass("NSData"), "dataWithContentsOfURL:", u) : 0;
    CFTypeRef root = data ? plist_any(0, data, 0, 0, 0) : 0;
    CFTypeRef items = root ? dget(root, mkstr(0, "items", 0x08000100)) : 0;
    CFTypeRef item = items && acount(items) > 0 ? aget(items, 0) : 0;
    CFTypeRef meta = item ? dget(item, mkstr(0, "metadata", 0x08000100)) : 0;
    if (meta) cfstr(dget(meta, mkstr(0, "bundle-identifier", 0x08000100)), out, n);
    msg0(pool, "drain");
}
// 0 = installed; else last_err has the error.
static int ls_install(CFStringRef path, const void* opts) {
    void* pool = msg0(msg0(objc_getClass("NSAutoreleasePool"), "alloc"), "init");
    void* ws = msg0(objc_getClass("LSApplicationWorkspace"), "defaultWorkspace");
    void* url = msg1(objc_getClass("NSURL"), "fileURLWithPath:", path);
    void* err = 0;
    int ok = ws && url && (((int (*)(void*, void*, void*, const void*, void**))objc_msgSend)(
        ws, sel_registerName("installApplication:withOptions:error:"), url, opts, &err) & 0xff);
    if (!ok) {
        // The reason is in userInfo ("Error" from installd); description shows both.
        static char why[4000];   // CFStringGetCString gives nothing when the buffer is too small
        if (err && cfstr(msg0(err, "description"), why, sizeof why)) snprintf(last_err, sizeof last_err, "%s", why);
        else snprintf(last_err, sizeof last_err, "LaunchServices refused the install%s", err ? "" : " (no error)");
        for (char* p = last_err; *p; p++) if (*p == '\n' || *p == '\t') *p = ' ';
    }
    msg0(pool, "drain");
    return ok ? 0 : -1;
}

int main(void) {
    mkdir(DIRP, 0755); mkdir(DIRP "/inbox", 0777); mkdir(DIRP "/work", 0755);
    // One watcher per boot (launchd may restart syslogd). The host deletes the pid file at every start.
    int fd = open(DIRP "/appinstalld.pid", O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        char b[16] = {0};
        int r = open(DIRP "/appinstalld.pid", 0);
        long n = r >= 0 ? read(r, b, sizeof b - 1) : 0;
        if (r >= 0) close(r);
        int pid = 0;
        for (long i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) pid = pid * 10 + (b[i] - '0');
        if (pid > 0 && kill(pid, 0) == 0) return 0;
        unlink(DIRP "/appinstalld.pid");
        fd = open(DIRP "/appinstalld.pid", O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) return 0;
    }
    { char b[16]; int n = snprintf(b, sizeof b, "%d\n", getpid()); write(fd, b, (unsigned long)n); close(fd); }

    cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
    void* mi = dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", 1);
    mkstr = cf ? dlsym(cf, "CFStringCreateWithCString") : 0;
    CFDictionaryRef (*mkd)(CFAllocatorRef, const void**, const void**, long, const void*, const void*) = cf ? dlsym(cf, "CFDictionaryCreate") : 0;
    void (*rel)(CFTypeRef) = cf ? dlsym(cf, "CFRelease") : 0;
    dget = cf ? dlsym(cf, "CFDictionaryGetValue") : 0;
    sget = cf ? dlsym(cf, "CFStringGetCString") : 0;
    nget = cf ? dlsym(cf, "CFNumberGetValue") : 0;
    typeid_of = cf ? dlsym(cf, "CFGetTypeID") : 0;
    CFTypeID (*stid)(void) = cf ? dlsym(cf, "CFStringGetTypeID") : 0;
    CFTypeID (*ntid)(void) = cf ? dlsym(cf, "CFNumberGetTypeID") : 0;
    const void* kcb = cf ? dlsym(cf, "kCFTypeDictionaryKeyCallBacks") : 0;
    const void* vcb = cf ? dlsym(cf, "kCFTypeDictionaryValueCallBacks") : 0;
    int (*inst)(CFStringRef, CFDictionaryRef, void (*)(CFDictionaryRef, void*), void*) = mi ? dlsym(mi, "MobileInstallationInstall") : 0;
    mi_lookup = mi ? dlsym(mi, "MobileInstallationLookup") : 0;
    int ls = !inst && mi && dlsym(mi, "MobileInstallationInstallForLaunchServices");   // iOS 8+
    if (!mkstr || !mkd || !rel || !dget || !sget || !nget || !typeid_of || !stid || !ntid || (!inst && !ls)) {
        put_status("failed", 0, "", "appinstalld: MobileInstallation not available");
        return 1;
    }
    str_tid = stid(); num_tid = ntid();
    k_status = mkstr(0, "Status", 0x08000100);
    k_percent = mkstr(0, "PercentComplete", 0x08000100);
    k_error = mkstr(0, "Error", 0x08000100);
    k_path = mkstr(0, "Path", 0x08000100);

    // An install cut off by a quit: back to the inbox, so it runs again.
    DIR* w = opendir(DIRP "/work");
    if (w) {
        char a[1200], b[1200];
        for (struct dirent* e; (e = readdir(w));) {
            if (e->d_name[0] == '.' && ends_with(e->d_name, ".ipa")) {   // .try-<name> link of a cut-off attempt
                snprintf(a, sizeof a, DIRP "/work/%s", e->d_name);
                unlink(a);
                continue;
            }
            if (e->d_name[0] == '.' || !ends_with(e->d_name, ".ipa")) continue;
            snprintf(a, sizeof a, DIRP "/work/%s", e->d_name);
            snprintf(b, sizeof b, DIRP "/inbox/%s", e->d_name);
            rename(a, b);
        }
        closedir(w);
    }
    // Let boot settle first: installd asked ~3 s into boot (before SpringBoard) failed some runs with
    // IncorrectArchitecture; after boot it works every time. So wait for SpringBoard, then a few seconds more for it
    // (and itunesstored) to come up, instead of a fixed minute; 60 s at most. IPAs dropped meanwhile wait in the inbox.
    put_status("idle", 0, "", "starting");
    long tb = time(0), seen = 0;
    while (time(0) - tb < 60) {
        if (!seen && springboard_running()) seen = time(0);
        if (seen && time(0) - seen >= 8) break;
        usleep(500000);
    }
    // Load the store frameworks now, while idle, not after an IPA lands: on iOS 3 (no shared cache) that load was
    // most of the second before the placeholder icon showed. store_install's own dlopens then just find them.
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    if (!dlopen("/System/Library/PrivateFrameworks/StoreServices.framework/StoreServices", 1))
        dlopen("/System/Library/PrivateFrameworks/iTunesStore.framework/iTunesStore", 1);
    if (ls) dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", 1);
    put_status("idle", 0, "", "ready");

    for (;;) {
        char name[256] = "";
        // JailbreakMe: the host unpacked the Cydia bootstrap into the overlay (apprt/shared/jbme_install.h) and left
        // this marker. Cydia's boot job, as root: firmware packages, then uicache as mobile, which registers Cydia.app
        // (the same script syslogd-wrap runs at every later boot). SpringBoard's downloading Cydia icon (jbme.c) shows
        // "Installing..." meanwhile and turns into the Cydia icon on "done". No respring.
        if (unlink(DIRP "/inbox/jbme-post") == 0) {
            // SpringBoard's half says when its bar has reached "Installing..." (30 s at most: none without it).
            for (int k = 0; k < 120 && unlink(DIRP "/inbox/jbme-go") != 0; k++) usleep(250000);
            jbme_progress("900 installing\n");
            int pid = fork(), st = 1;
            if (pid == 0) {
                char* a[] = { "/bin/bash", "/usr/libexec/cydia/startup", 0 };
                execv(a[0], a);
                _exit(1);
            }
            if (pid > 0) waitpid(pid, &st, 0);
            jbme_progress(pid > 0 ? "1000 done\n" : "0 failed\n");
        }
        DIR* in = opendir(DIRP "/inbox");
        if (in) {
            for (struct dirent* e; (e = readdir(in));) {
                // .<name>.part = the host is still copying it
                if (e->d_name[0] != '.' && ends_with(e->d_name, ".ipa") && strlen(e->d_name) < sizeof name) {
                    snprintf(name, sizeof name, "%s", e->d_name);
                    break;
                }
            }
            closedir(in);
        }
        if (!name[0]) { usleep(250000); continue; }   // short: the wait shows as a delay before the icon
        char from[400], to[400];
        snprintf(from, sizeof from, DIRP "/inbox/%s", name);
        snprintf(to, sizeof to, DIRP "/work/%s", name);
        if (rename(from, to) != 0) { usleep(1000000); continue; }
        snprintf(cur, sizeof cur, "%s", name);
        if ((!ls || exists("/usr/lib/purplish/storeshim.dylib")) && store_install(name)) { unlink(to); continue; }
        char bid[300] = "";
        if (ls) manifest_bid(name, bid, sizeof bid);
        // Up to 3 tries, 15 s apart: a rare install failed once with IncorrectArchitecture (installd could not
        // read the staged binary) and the same IPA installed fine on the next try. A real mismatch (e.g. an
        // arm64-only app) just fails 3 times.
        int r = -1;
        for (int attempt = 1; attempt <= 3; attempt++) {
            if (attempt > 1) {
                char w[300];
                snprintf(w, sizeof w, "Retrying (%s)", last_err[0] ? last_err : "install failed");
                put_status("installing", 0, cur, w);
                usleep(15u * 1000000u);
            }
            last_err[0] = 0;
            put_status("installing", 0, cur, "Starting");
            const void* keys[2]; const void* vals[2];
            keys[0] = mkstr(0, "CFBundleIdentifier", 0x08000100); vals[0] = mkstr(0, bid[0] ? bid : "appinstalld", 0x08000100);
            CFDictionaryRef opts = mkd(0, keys, vals, ls && !bid[0] ? 0 : 1, kcb, vcb);
            // installd may move the package into its staging dir: give it a hard link, keep the original for a retry.
            char try_path[420];
            snprintf(try_path, sizeof try_path, DIRP "/work/.try-%s", name);
            unlink(try_path);
            const char* use = link(to, try_path) == 0 ? try_path : to;
            CFStringRef path = mkstr(0, use, 0x08000100);
            r = ls ? ls_install(path, opts) : inst(path, opts, cb, 0);
            rel(path); rel(opts); rel(keys[0]); rel(vals[0]);
            unlink(try_path);
            if (r == 0) break;
        }
        unlink(to);
        char det[300];
        if (r == 0) snprintf(det, sizeof det, "Installed");
        else if (last_err[0]) snprintf(det, sizeof det, "%s", last_err);
        else snprintf(det, sizeof det, "installd error %d", r);
        put_status(r == 0 ? "done" : "failed", r == 0 ? 100 : 0, cur, det);
    }
}

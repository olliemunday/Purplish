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
unsigned long strlen(const char*); int strcmp(const char*, const char*);
int snprintf(char*, unsigned long, const char*, ...); int usleep(unsigned); int getpid(void); int kill(int, int);
long read(int, void*, unsigned long);
void* dlopen(const char*, int); void* dlsym(void*, const char*);
long time(long*); int stat64(const char*, void*); int notify_post(const char*);
void* objc_getClass(const char*); void* sel_registerName(const char*); void* objc_msgSend(void*, void*, ...);
void* objc_autoreleasePoolPush(void); void objc_autoreleasePoolPop(void*);

#define DIRP "/private/var/mobile/Media/Purplish"
#define O_WRONLY 1
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define O_EXCL 0x800
#define O_APPEND 8

static void* cf;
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
static long installed_ctime(CFStringRef bid) {
    if (!mi_lookup) return -1;
    CFTypeRef all = mi_lookup(0);
    if (!all) return -1;
    long t = -1;
    char path[600];
    CFTypeRef app = dget(all, bid);
    if (app && cfstr(dget(app, k_path), path, 500)) {
        unsigned long l = strlen(path);
        snprintf(path + l, sizeof path - l, "/Info.plist");
        unsigned char st[160];
        if (stat64(path, st) == 0) t = *(long*)(st + 44);
    }
    void (*rel)(CFTypeRef) = dlsym(cf, "CFRelease");
    rel(all);
    return t;
}

static void* msg0(void* o, const char* sel) { return ((void* (*)(void*, void*))objc_msgSend)(o, sel_registerName(sel)); }
static void* msg1(void* o, const char* sel, const void* a) { return ((void* (*)(void*, void*, const void*))objc_msgSend)(o, sel_registerName(sel), a); }

// Returns 1 if itunesstored took the IPA (final status written), 0 to use the direct path.
// The download is built here from the server's manifest item and queued with SSDownloadQueue under an explicit "prod"
// bag-type policy, so it uses the bag the host pre-seeded into itunesstored's cache (ipa_server_seed_prefs) instead of
// Apple's signed bag, which iOS 6 cannot verify.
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
    void* c_url = fw ? objc_getClass("NSURL") : 0;
    void* c_data = fw ? objc_getClass("NSData") : 0;
    CFTypeRef (*plist)(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*) = dlsym(cf, "CFPropertyListCreateWithData");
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

    void* pool = objc_autoreleasePoolPush();
    void* q = 0; void* dl = 0;
    const char* why = 0;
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
    void* md = meta && pkg ? msg1(msg0(c_md, "alloc"), "initWithKind:", mkstr(0, "software", 0x08000100)) : 0;
    if (!md) why = data ? "bad manifest" : "manifest not served";
    else {
        msg1(md, "setPrimaryAssetURL:", msg1(c_url, "URLWithString:", pkg));
        if (img) msg1(md, "setThumbnailImageURL:", msg1(c_url, "URLWithString:", img));
        CFTypeRef v;
        if ((v = dget(meta, mkstr(0, "title", 0x08000100)))) msg1(md, "setTitle:", v);
        if ((v = dget(meta, mkstr(0, "bundle-identifier", 0x08000100)))) { msg1(md, "setBundleIdentifier:", v); cfstr(v, bid, sizeof bid); }
        if ((v = dget(meta, mkstr(0, "bundle-version", 0x08000100))))
            ((void (*)(void*, void*, const void*, const void*))objc_msgSend)(md, sel_registerName("setValue:forMetadataKey:"), v, mkstr(0, "bundleVersion", 0x08000100));
        dl = msg1(msg0(c_dl, "alloc"), "initWithDownloadMetadata:", md);
        // Pin the download to the "prod" URL bag: the host pre-seeds itunesstored's cache with that bag (see
        // ipa_server_seed_prefs), and the download's network constraints then come from it. Left unset (or
        // initWithNetworkConstraints:) the policy defaults to the "external-prod" bag type, which has no cached bag,
        // so the download waits forever and we fall back to a direct install.
        void* c_pol = objc_getClass("SSDownloadPolicy");
        void* pol = c_pol ? ((void* (*)(void*, void*, const void*, const void*))objc_msgSend)(
            msg0(c_pol, "alloc"), sel_registerName("initWithDownloadKind:URLBagType:"),
            mkstr(0, "software", 0x08000100), mkstr(0, "prod", 0x08000100)) : 0;
        if (dl && pol) msg1(dl, "setDownloadPolicy:", pol);
        const void* kinds[1] = { mkstr(0, "software", 0x08000100) };
        q = msg1(msg0(c_q, "alloc"), "initWithDownloadKinds:", amake(0, kinds, 1, acb));
        if (!dl || !q) why = "no SSDownload";
        else if (!(((int (*)(void*, void*, void*))objc_msgSend)(q, sel_registerName("addDownload:"), dl) & 0xff)) why = "addDownload refused";
    }
    if (why) {
        objc_autoreleasePoolPop(pool);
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
        msg1(q, "cancelDownload:", dl);
        usleep(2000000);
        objc_autoreleasePoolPop(pool);
        put_status("installing", 0, cur, "App Store download did not start: direct install");
        return 0;
    }
    // Downloading + installing: SpringBoard's placeholder shows it. Done once installd has (re)written the app.
    // bid came straight from the manifest metadata above (no side-file round-trip, so no read race).
    CFStringRef bs = bid[0] ? mkstr(0, bid, 0x08000100) : 0;
    put_status("installing", 10, cur, "Downloading (App Store)");
    int ok = 0, said = 0;
    long t1 = time(0);
    while (bs && time(0) - t1 < 1800) {   // 30 min: a big game unpacks slowly under emulation
        if (installed_ctime(bs) >= t0 - 2) { ok = 1; break; }
        if (!said && time(0) - t1 > 5) { put_status("installing", 50, cur, "Installing (App Store)"); said = 1; }
        usleep(1000000);
    }
    objc_autoreleasePoolPop(pool);   // q and dl stay alive (not released): itunesstored owns the download now
    unlink(side);
    unlink(info);
    if (ok) put_status("done", 100, cur, "Installed");
    else put_status("failed", 0, cur, bs ? "itunesstored did not finish the install" : "no bundle id from the IPA server");
    return 1;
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
    if (!mkstr || !mkd || !rel || !dget || !sget || !nget || !typeid_of || !stid || !ntid || !inst) {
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
    // IncorrectArchitecture; after boot it works every time. IPAs dropped meanwhile wait in the inbox.
    put_status("idle", 0, "", "starting");
    usleep(60u * 1000000u);
    put_status("idle", 0, "", "ready");

    for (;;) {
        char name[256] = "";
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
        if (!name[0]) { usleep(1000000); continue; }
        char from[400], to[400];
        snprintf(from, sizeof from, DIRP "/inbox/%s", name);
        snprintf(to, sizeof to, DIRP "/work/%s", name);
        if (rename(from, to) != 0) { usleep(1000000); continue; }
        snprintf(cur, sizeof cur, "%s", name);
        if (store_install(name)) { unlink(to); continue; }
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
            keys[0] = mkstr(0, "CFBundleIdentifier", 0x08000100); vals[0] = mkstr(0, "appinstalld", 0x08000100);
            CFDictionaryRef opts = mkd(0, keys, vals, 1, kcb, vcb);
            // installd may move the package into its staging dir: give it a hard link, keep the original for a retry.
            char try_path[420];
            snprintf(try_path, sizeof try_path, DIRP "/work/.try-%s", name);
            unlink(try_path);
            const char* use = link(to, try_path) == 0 ? try_path : to;
            CFStringRef path = mkstr(0, use, 0x08000100);
            r = inst(path, opts, cb, 0);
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

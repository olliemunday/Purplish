// appinstalld: IPA inbox watcher in the guest (started at boot by syslogd-wrap). The host drops IPAs into
// /private/var/mobile/Media/Purplish/inbox/ (as .<name>.part, then renamed to <name>.ipa) while iOS runs; each one
// is moved to work/ and installed with MobileInstallationInstall (guest installd, as on a real phone: container,
// installation cache, LaunchServices, SpringBoard icon). Progress and the result go to Purplish/status, one line,
// rewritten each time (tmp + rename):  <state>\t<percent>\t<file name>\t<detail>
//   state: idle | installing | done | failed;  detail: installd's Status, or the error.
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
    if (!mkstr || !mkd || !rel || !dget || !sget || !nget || !typeid_of || !stid || !ntid || !inst) {
        put_status("failed", 0, "", "appinstalld: MobileInstallation not available");
        return 1;
    }
    str_tid = stid(); num_tid = ntid();
    k_status = mkstr(0, "Status", 0x08000100);
    k_percent = mkstr(0, "PercentComplete", 0x08000100);
    k_error = mkstr(0, "Error", 0x08000100);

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

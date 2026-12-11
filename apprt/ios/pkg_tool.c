// pkg_tool.c: on-device side of a pushed iOS package (PURPLISH_ROOTFS=pushed; was ~/Developer/ios-device-rootfs/tools/rootfs_tool.c). Plain C, no deps; builds for iOS
// (link into the app and call the functions) and for macOS (tool, -DROOTFS_TOOL_MAIN) to test on the Mac.
//
//   int purplish_pkg_fixup(const char* pkg, FILE* log);          recreate symlinks from <pkg>/SYMLINKS.tsv
//   int purplish_pkg_check(const char* pkg, int n, FILE* log);   lstat/readlink n sampled MANIFEST.tsv entries
//                                                                  (+ fixed key paths, + every symlink) and
//                                                                  mmap-test the dyld shared cache
// Both return the number of problems (0 = good). <pkg> holds rootfs/, overlay-base/, MANIFEST.tsv, SYMLINKS.tsv.
//
// Only lstat/readlink are used for the checks: stat() through an absolute guest link (e.g. /usr/lib/libIOKit.A.dylib
// -> /System/...) would resolve against the real iOS / on the device.
//
//   clang -O2 -DROOTFS_TOOL_MAIN -o rootfs_tool rootfs_tool.c
//   rootfs_tool fixup <pkg> | rootfs_tool check <pkg> [N]
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void mkdir_p(char* path) {   // parents of path (path itself not created)
    for (char* p = path + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(path, 0755); *p = '/'; }
}

int purplish_pkg_fixup(const char* pkg, FILE* log) {
    char fn[4096], line[8192], path[8192], cur[4096];
    snprintf(fn, sizeof fn, "%s/SYMLINKS.tsv", pkg);
    FILE* f = fopen(fn, "r");
    if (!f) { fprintf(log, "fixup: cannot open %s: %s\n", fn, strerror(errno)); return 1; }
    int made = 0, ok = 0, bad = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char* tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        const char* target = tab + 1;
        snprintf(path, sizeof path, "%s/%s", pkg, line);
        struct stat st;
        if (lstat(path, &st) == 0) {
            if (S_ISLNK(st.st_mode)) {
                ssize_t n = readlink(path, cur, sizeof cur - 1);
                if (n >= 0) { cur[n] = 0; if (!strcmp(cur, target)) { ok++; continue; } }
            }
            if (S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path)) {
                fprintf(log, "fixup: cannot replace %s: %s\n", path, strerror(errno)); bad++; continue;
            }
        }
        mkdir_p(path);
        if (symlink(target, path)) { fprintf(log, "fixup: symlink %s -> %s: %s\n", path, target, strerror(errno)); bad++; }
        else made++;
    }
    fclose(f);
    fprintf(log, "fixup: %d symlinks created, %d already right, %d failed\n", made, ok, bad);
    return bad;
}

// mmap the shared cache the way loader::map_shared_cache + GuestMem::map_private_file (soft build) do:
// whole file, PROT_READ, MAP_PRIVATE, offset 0; mappings must be contiguous and 16K-congruent.
static int check_cache(const char* pkg, FILE* log) {
    char fn[4096];
    snprintf(fn, sizeof fn, "%s/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7", pkg);
    int fd = open(fn, O_RDONLY);
    if (fd < 0) { fprintf(log, "cache: open %s: %s\n", fn, strerror(errno)); return 1; }
    struct stat st;
    fstat(fd, &st);
    long pg = sysconf(_SC_PAGESIZE);
    size_t len = ((size_t)st.st_size + pg - 1) & ~(size_t)(pg - 1);
    double t0 = now_s();
    uint8_t* p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);   // the mapping keeps the file referenced
    if (p == MAP_FAILED) { fprintf(log, "cache: mmap %zu bytes: %s\n", len, strerror(errno)); return 1; }
    int bad = 0;
    if (memcmp(p, "dyld_v1", 7)) { fprintf(log, "cache: bad magic\n"); bad++; }
    uint32_t mo, mc;
    memcpy(&mo, p + 16, 4); memcpy(&mc, p + 20, 4);
    uint64_t next_addr = 0, next_fo = 0, a0 = 0;
    for (uint32_t i = 0; i < mc && i < 8; i++) {
        uint64_t addr, sz, fo;
        memcpy(&addr, p + mo + 32 * i, 8); memcpy(&sz, p + mo + 32 * i + 8, 8); memcpy(&fo, p + mo + 32 * i + 16, 8);
        if (i == 0) { a0 = addr; next_addr = addr; }
        if (addr != next_addr || fo != next_fo) { fprintf(log, "cache: mapping %u not contiguous\n", i); bad++; }
        next_addr = addr + sz; next_fo = fo + sz;
    }
    if (a0 & 0x3fff) { fprintf(log, "cache: base 0x%llx not 16K aligned\n", (unsigned long long)a0); bad++; }
    if ((uint64_t)st.st_size < next_fo) { fprintf(log, "cache: file shorter than mappings\n"); bad++; }
    unsigned sum = 0;   // fault in every page (file-backed, clean)
    for (size_t o = 0; o < (size_t)st.st_size; o += (size_t)pg) sum += p[o];
    sum += p[st.st_size - 1];
    double t1 = now_s();
    fprintf(log, "cache: %lld bytes mapped MAP_PRIVATE at %p, %u mappings, base 0x%llx, all pages read in %.2f s (sum %u)%s\n",
            (long long)st.st_size, (void*)p, mc, (unsigned long long)a0, t1 - t0, sum, bad ? " FAIL" : " ok");
    munmap(p, len);
    return bad;
}

static const char* kKey[] = {   // always checked
    "rootfs/sbin/launchd", "rootfs/usr/lib/dyld", "rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7",
    "rootfs/System/Library/CoreServices/SystemVersion.plist", "rootfs/System/Library/CoreServices/SpringBoard.app/SpringBoard",
    "rootfs/Applications/Preferences.app/Preferences", "rootfs/Applications/MobileNotes.app/MobileNotes",
    "rootfs/Applications/MobileSafari.app/MobileSafari", "rootfs/var", "rootfs/etc", "rootfs/tmp",
    "rootfs/private/var/mobile", "rootfs/usr/share/icu/icudt49l.dat", "rootfs/dev",
    "overlay-base/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
    "overlay-base/private/var/shm/GSCapabilities", "overlay-base/System/Library/Frameworks/OpenGLES.framework/OpenGLES",
    NULL};

int purplish_pkg_check(const char* pkg, int n, FILE* log) {
    char fn[4096], line[8192], path[8192], cur[4096];
    snprintf(fn, sizeof fn, "%s/MANIFEST.tsv", pkg);
    FILE* f = fopen(fn, "r");
    if (!f) { fprintf(log, "check: cannot open %s: %s\n", fn, strerror(errno)); return 1; }
    int total = 0;
    while (fgets(line, sizeof line, f)) total++;
    rewind(f);
    int step = n > 0 && total > n ? total / n : 1;
    int checked = 0, bad = 0, idx = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char* fld[5];
        char* s = line;
        int k = 0;
        for (; k < 5 && s; k++) { fld[k] = s; s = strchr(s, '\t'); if (s) *s++ = 0; }
        if (k < 5) continue;
        char kind = fld[0][0];
        mode_t mode = (mode_t)strtol(fld[1], NULL, 8);
        long long size = atoll(fld[2]);
        int key = 0;
        for (int i = 0; kKey[i]; i++) if (!strcmp(kKey[i], fld[4])) key = 1;
        if (!(key || kind == 'l' || idx++ % step == 0)) continue;
        checked++;
        snprintf(path, sizeof path, "%s/%s", pkg, fld[4]);
        struct stat st;
        if (lstat(path, &st)) { fprintf(log, "MISSING %s (%s)\n", fld[4], strerror(errno)); bad++; continue; }
        char got = S_ISLNK(st.st_mode) ? 'l' : S_ISDIR(st.st_mode) ? 'd' : S_ISREG(st.st_mode) ? 'f' : '?';
        const char* why = NULL;
        if (got != kind) why = "type";
        else if (kind != 'l' && (st.st_mode & 07777) != mode) why = "mode";
        else if (kind == 'f' && st.st_size != size) why = "size";
        else if (kind == 'l') {
            ssize_t r = readlink(path, cur, sizeof cur - 1);
            if (r < 0) why = "readlink"; else { cur[r] = 0; if (strcmp(cur, fld[3])) why = "target"; }
        }
        if (why) { fprintf(log, "BAD(%s) %s: want %c %s %s %s, got %c %o %lld\n", why, fld[4], kind, fld[1], fld[2], fld[3],
                           got, (unsigned)(st.st_mode & 07777), (long long)st.st_size); bad++; }
        else if (key || checked <= 40) fprintf(log, "ok %c %4o %10lld %s%s%s\n", kind, (unsigned)(st.st_mode & 07777),
                                               (long long)st.st_size, fld[4], kind == 'l' ? " -> " : "", kind == 'l' ? cur : "");
    }
    fclose(f);
    fprintf(log, "check: %d of %d manifest entries checked (key paths + all symlinks + every %d-th), %d problems\n",
            checked, total, step, bad);
    bad += check_cache(pkg, log);
    fprintf(log, "check: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

#ifdef ROOTFS_TOOL_MAIN
int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "fixup")) return purplish_pkg_fixup(argv[2], stdout) ? 1 : 0;
    if (argc >= 3 && !strcmp(argv[1], "check")) return purplish_pkg_check(argv[2], argc > 3 ? atoi(argv[3]) : 200, stdout) ? 1 : 0;
    fprintf(stderr, "usage: %s fixup <pkg> | check <pkg> [N]\n", argv[0]);
    return 2;
}
#endif

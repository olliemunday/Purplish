// misshim.dylib (iOS 8+): inserted into installd so IPA installs pass its signature check (decrypted IPAs are not
// validly signed). From iOS 8 installd needs the info dictionary MISValidateSignatureAndCopyInfo returns, so the
// kernel's plain "success" stub (Kernel::patch_mis, iOS 3-8) is not enough, and on iOS 9+ there is no stub at all.
// The real function runs first: Apple-signed system apps keep their real info (their data containers depend on it).
// Only for a bundle under /var (user installs) that got no info, one is built from the bundle itself: the
// entitlements in the executable's signature (else just application-identifier) and the bundle id.
// installd has a __RESTRICT section (dyld drops DYLD_INSERT_LIBRARIES): the host gives it a copy without
// (apprt/shared/mis_shim.h). Built fat arm64 + armv7 by build.sh.
typedef const void* CFTypeRef; typedef CFTypeRef CFStringRef, CFDictionaryRef, CFAllocatorRef;
void* dlopen(const char*, int); void* dlsym(void*, const char*);
int open(const char*, int, ...); int close(int); long read(int, void*, unsigned long); long write(int, const void*, unsigned long);
int MISValidateSignatureAndCopyInfo(CFStringRef path, CFDictionaryRef options, CFDictionaryRef* info);

typedef unsigned int u32;
static void* (*mal)(unsigned long);
static void (*fre)(void*);
static long long (*seek)(int, long long, int);
static unsigned long len(const char* s) { unsigned long n = 0; while (s[n]) n++; return n; }
static int has(const char* s, const char* sub) {
    for (; *s; s++) { int i = 0; while (sub[i] && s[i] == sub[i]) i++; if (!sub[i]) return 1; }
    return 0;
}
static u32 be(u32 v) { return __builtin_bswap32(v); }

// Up to `max` bytes at `off` (0 = whole file, capped): malloc'd, *got set.
static unsigned char* load(int fd, long long off, unsigned long max, unsigned long* got) {
    unsigned char* b = mal(max + 1);
    if (!b || seek(fd, off, 0) != off) return 0;
    unsigned long n = 0;
    for (long r; n < max && (r = read(fd, b + n, max - n)) > 0;) n += (unsigned long)r;
    b[n] = 0;
    *got = n;
    return b;
}

// XML entitlements from the executable's code signature (first slice of a fat file): 0 if none.
static unsigned char* entitlements_xml(const char* exe, unsigned long* n) {
    int fd = open(exe, 0);
    if (fd < 0) return 0;
    unsigned char* out = 0;
    unsigned long got = 0;
    long long base = 0;
    unsigned char* h = load(fd, 0, 65536, &got);
    if (h && got >= 32 && *(u32*)h == 0xbebafecau) {   // FAT_MAGIC (big endian)
        base = be(((u32*)h)[4]);
        fre(h);
        h = load(fd, base, 65536, &got);
    }
    if (h && got >= 32 && (*(u32*)h == 0xfeedfaceu || *(u32*)h == 0xfeedfacfu)) {
        u32 ncmds = ((u32*)h)[4];
        unsigned long o = *(u32*)h == 0xfeedfacfu ? 32 : 28;
        for (u32 i = 0; i < ncmds && o + 16 <= got; i++) {
            u32 cmd = *(u32*)(h + o), size = *(u32*)(h + o + 4);
            if (cmd == 0x1d) {   // LC_CODE_SIGNATURE
                u32 off = *(u32*)(h + o + 8), sz = *(u32*)(h + o + 12);
                unsigned long sn = 0;
                unsigned char* s = sz > 12 && sz < 16u * 1024 * 1024 ? load(fd, base + off, sz, &sn) : 0;
                if (s && sn > 12 && be(*(u32*)s) == 0xfade0cc0u) {
                    u32 count = be(((u32*)s)[2]);
                    for (u32 k = 0; k < count && 12 + 8 * (k + 1) <= sn; k++) {
                        u32 bo = be(((u32*)s)[4 + 2 * k]);
                        if (bo + 8 > sn || be(*(u32*)(s + bo)) != 0xfade7171u) continue;
                        u32 bl = be(*(u32*)(s + bo + 4));
                        if (bl <= 8 || bo + bl > sn) continue;
                        out = mal(bl - 8);
                        for (u32 j = 0; out && j < bl - 8; j++) out[j] = s[bo + 8 + j];
                        *n = bl - 8;
                        break;
                    }
                }
                if (s) fre(s);
                break;
            }
            if (size < 8) break;
            o += size;
        }
    }
    if (h) fre(h);
    close(fd);
    return out;
}

static void* cf;
static CFTypeRef (*data_make)(CFAllocatorRef, const unsigned char*, long);
static CFTypeRef (*plist_make)(CFAllocatorRef, CFTypeRef, unsigned long, long*, void*);
static void (*rel)(CFTypeRef);

static CFTypeRef plist(const unsigned char* b, unsigned long n) {
    CFTypeRef d = data_make(0, b, (long)n);
    if (!d) return 0;
    CFTypeRef p = plist_make(0, d, 0, 0, 0);
    rel(d);
    return p;
}

// Stand-in signer certificate (self-signed, key thrown away): installd only takes its subject as the signer identity.
static const unsigned char signer_der[] = {
    0x30, 0x82, 0x02, 0x51, 0x30, 0x82, 0x01, 0xba, 0xa0, 0x03, 0x02, 0x01,
    0x02, 0x02, 0x14, 0x66, 0xc7, 0x84, 0xa0, 0xa1, 0xc9, 0xfe, 0x0b, 0xa1,
    0xf2, 0x3a, 0x8c, 0xd5, 0xb2, 0x76, 0x81, 0xa5, 0x37, 0x5d, 0x8c, 0x30,
    0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b,
    0x05, 0x00, 0x30, 0x4a, 0x31, 0x2c, 0x30, 0x2a, 0x06, 0x03, 0x55, 0x04,
    0x03, 0x0c, 0x23, 0x41, 0x70, 0x70, 0x6c, 0x65, 0x20, 0x69, 0x50, 0x68,
    0x6f, 0x6e, 0x65, 0x20, 0x4f, 0x53, 0x20, 0x41, 0x70, 0x70, 0x6c, 0x69,
    0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x53, 0x69, 0x67, 0x6e, 0x69,
    0x6e, 0x67, 0x31, 0x1a, 0x30, 0x18, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c,
    0x11, 0x50, 0x75, 0x72, 0x70, 0x6c, 0x69, 0x73, 0x68, 0x20, 0x73, 0x74,
    0x61, 0x6e, 0x64, 0x2d, 0x69, 0x6e, 0x30, 0x20, 0x17, 0x0d, 0x32, 0x36,
    0x31, 0x32, 0x32, 0x37, 0x31, 0x36, 0x35, 0x39, 0x34, 0x37, 0x5a, 0x18,
    0x0f, 0x32, 0x31, 0x32, 0x36, 0x31, 0x32, 0x30, 0x33, 0x31, 0x36, 0x35,
    0x39, 0x34, 0x37, 0x5a, 0x30, 0x4a, 0x31, 0x2c, 0x30, 0x2a, 0x06, 0x03,
    0x55, 0x04, 0x03, 0x0c, 0x23, 0x41, 0x70, 0x70, 0x6c, 0x65, 0x20, 0x69,
    0x50, 0x68, 0x6f, 0x6e, 0x65, 0x20, 0x4f, 0x53, 0x20, 0x41, 0x70, 0x70,
    0x6c, 0x69, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x53, 0x69, 0x67,
    0x6e, 0x69, 0x6e, 0x67, 0x31, 0x1a, 0x30, 0x18, 0x06, 0x03, 0x55, 0x04,
    0x0a, 0x0c, 0x11, 0x50, 0x75, 0x72, 0x70, 0x6c, 0x69, 0x73, 0x68, 0x20,
    0x73, 0x74, 0x61, 0x6e, 0x64, 0x2d, 0x69, 0x6e, 0x30, 0x81, 0x9f, 0x30,
    0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01,
    0x05, 0x00, 0x03, 0x81, 0x8d, 0x00, 0x30, 0x81, 0x89, 0x02, 0x81, 0x81,
    0x00, 0xc7, 0x2f, 0xa7, 0x44, 0x73, 0x75, 0xd9, 0x6d, 0x47, 0x66, 0xd8,
    0x74, 0xb7, 0x4b, 0xfa, 0x8f, 0x5b, 0xa1, 0x81, 0x35, 0x0b, 0xa8, 0x04,
    0xe3, 0xd8, 0x90, 0x7c, 0xa1, 0xe1, 0x35, 0x63, 0x40, 0x4a, 0x3a, 0xce,
    0xad, 0x84, 0x21, 0x54, 0x27, 0xfd, 0x4c, 0x11, 0x88, 0x2a, 0x52, 0xdf,
    0xe5, 0x28, 0x15, 0xf6, 0x0d, 0x7d, 0x42, 0x7e, 0xd2, 0xf3, 0x76, 0x5a,
    0x1d, 0x1e, 0x0c, 0x73, 0x47, 0xed, 0x11, 0x65, 0xab, 0xc2, 0xd7, 0x5c,
    0xcd, 0x9d, 0x0a, 0x97, 0x7d, 0xc0, 0xc1, 0x3b, 0x51, 0xb0, 0xb9, 0xfe,
    0x6b, 0x39, 0x85, 0xdc, 0xee, 0x6b, 0x21, 0x5e, 0x15, 0x8e, 0x26, 0xf4,
    0x72, 0x2a, 0x69, 0x79, 0x5a, 0x45, 0x84, 0x53, 0x1f, 0xe2, 0x72, 0xe0,
    0x9c, 0x4a, 0xab, 0x12, 0x87, 0x53, 0xd3, 0x2f, 0xcf, 0x90, 0x8a, 0xc0,
    0x2d, 0x48, 0x47, 0x91, 0xd1, 0x9b, 0x59, 0xf7, 0x57, 0x02, 0x03, 0x01,
    0x00, 0x01, 0xa3, 0x32, 0x30, 0x30, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d,
    0x0e, 0x04, 0x16, 0x04, 0x14, 0x94, 0x42, 0x48, 0xf9, 0xe5, 0x38, 0x63,
    0xee, 0xb0, 0xeb, 0x15, 0x2c, 0xf4, 0xc7, 0x94, 0x81, 0x96, 0x04, 0xfa,
    0xfd, 0x30, 0x0f, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04,
    0x05, 0x30, 0x03, 0x01, 0x01, 0xff, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86,
    0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x03, 0x81, 0x81,
    0x00, 0x7c, 0x70, 0x7c, 0x46, 0x06, 0x51, 0x90, 0x36, 0x26, 0x8a, 0xcc,
    0x60, 0x89, 0x6e, 0xf1, 0x1f, 0x54, 0xab, 0x82, 0x88, 0x1f, 0xda, 0x45,
    0x37, 0xd0, 0x59, 0x49, 0x35, 0x62, 0x70, 0x9d, 0x3e, 0xd2, 0xf7, 0x9d,
    0x6f, 0x99, 0x3b, 0xf2, 0x6d, 0xdb, 0x6f, 0x08, 0x46, 0x43, 0x4c, 0x53,
    0xc1, 0x92, 0x2e, 0x66, 0x90, 0x36, 0x60, 0xb6, 0xdd, 0x17, 0x7a, 0x18,
    0x13, 0xdd, 0x05, 0xbd, 0xa5, 0xa8, 0x25, 0xe5, 0xa7, 0x40, 0x61, 0x2b,
    0x3d, 0x09, 0x6d, 0x6b, 0xdf, 0xe4, 0x13, 0xf4, 0x6a, 0xb8, 0xbb, 0xe4,
    0x46, 0xac, 0x68, 0x19, 0x26, 0x52, 0xbc, 0x74, 0xd5, 0x49, 0x23, 0xd7,
    0x61, 0xa2, 0x0a, 0x75, 0x4a, 0x37, 0x2b, 0x8e, 0x43, 0x44, 0x6e, 0x55,
    0xff, 0xc8, 0xe7, 0x58, 0xc5, 0x74, 0x2b, 0x54, 0xa0, 0xdf, 0xd1, 0x69,
    0xd2, 0x7f, 0xe6, 0x07, 0xd0, 0x13, 0x1a, 0x5f, 0x54
};

static CFDictionaryRef make_info(CFStringRef path) {
    void* (*str)(CFAllocatorRef, const char*, u32) = dlsym(cf, "CFStringCreateWithCString");
    int (*cstr)(CFStringRef, char*, long, u32) = dlsym(cf, "CFStringGetCString");
    void* (*dmake)(CFAllocatorRef, long, const void*, const void*) = dlsym(cf, "CFDictionaryCreateMutable");
    void (*dset)(void*, const void*, const void*) = dlsym(cf, "CFDictionarySetValue");
    CFTypeRef (*dget)(CFDictionaryRef, const void*) = dlsym(cf, "CFDictionaryGetValue");
    const void* kcb = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
    const void* vcb = dlsym(cf, "kCFTypeDictionaryValueCallBacks");
    CFTypeRef* no = dlsym(cf, "kCFBooleanFalse");
    void* mis = dlopen("/usr/lib/libmis.dylib", 1);
    CFTypeRef* k_ent = mis ? dlsym(mis, "kMISValidationInfoEntitlements") : 0;
    CFTypeRef* k_sid = mis ? dlsym(mis, "kMISValidationInfoSigningID") : 0;
    CFTypeRef* k_prof = mis ? dlsym(mis, "kMISValidationInfoValidatedByProfile") : 0;
    CFTypeRef* k_cert = mis ? dlsym(mis, "kMISValidationInfoSignerCertificate") : 0;
    static char p[1100], dir[1100], file[1400], exe[256], bid[300];
    if (!k_ent || !k_sid || !cstr(path, p, sizeof p, 0x08000100) || !has(p, "/var/")) return 0;
    // path: the bundle, or a file in it (the executable).
    unsigned long l = len(p);
    while (l && p[l - 1] == '/') p[--l] = 0;
    for (unsigned long i = 0; i <= l; i++) dir[i] = p[i];
    int is_bundle = l > 4 && (has(p + l - 4, ".app") || (l > 6 && has(p + l - 6, ".appex")) || has(p + l - 4, ".xpc") ||
                              (l > 10 && has(p + l - 10, ".framework")));
    if (!is_bundle) { while (l && dir[l - 1] != '/') l--; if (l) dir[l - 1] = 0; }
    unsigned long dl = len(dir);
    for (unsigned long i = 0; i <= dl; i++) file[i] = dir[i];
    const char* ip = "/Info.plist";
    for (int i = 0; ip[i] || (file[dl + i] = 0); i++) file[dl + i] = ip[i];
    int fd = open(file, 0);
    if (fd < 0) return 0;
    unsigned long n = 0;
    unsigned char* b = load(fd, 0, 1u << 20, &n);
    close(fd);
    CFDictionaryRef inf = b && n ? plist(b, n) : 0;
    if (b) fre(b);
    CFTypeRef id = inf ? dget(inf, str(0, "CFBundleIdentifier", 0x08000100)) : 0;
    CFTypeRef ex = inf ? dget(inf, str(0, "CFBundleExecutable", 0x08000100)) : 0;
    if (!id || !cstr(id, bid, sizeof bid, 0x08000100)) return 0;
    CFTypeRef ent = 0;
    if (ex && cstr(ex, exe, sizeof exe, 0x08000100)) {
        unsigned long o = dl;
        file[o++] = '/';
        for (int i = 0; (file[o + i] = exe[i]); i++) {}
        unsigned long xn = 0;
        unsigned char* x = entitlements_xml(file, &xn);
        if (x) { ent = plist(x, xn); fre(x); }
    }
    if (!ent) {
        void* e = dmake(0, 0, kcb, vcb);
        dset(e, str(0, "application-identifier", 0x08000100), id);
        ent = e;
    }
    void* info = dmake(0, 0, kcb, vcb);
    dset(info, *k_ent, ent);
    dset(info, *k_sid, id);
    if (k_prof && no) dset(info, *k_prof, *no);
    CFTypeRef cert = k_cert ? data_make(0, signer_der, (long)sizeof signer_der) : 0;
    if (cert) { dset(info, *k_cert, cert); rel(cert); }
    rel(ent);
    rel(inf);
    write(2, "[misshim] unsigned bundle accepted: ", 36);
    write(2, bid, len(bid));
    write(2, "\n", 1);
    return info;
}

static int validate(CFStringRef path, CFDictionaryRef options, CFDictionaryRef* info) {
    int r = MISValidateSignatureAndCopyInfo(path, options, info);
    if (!info || (r == 0 && *info) || !path) return r;
    if (!cf) {
        cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
        void* ls = dlopen("/usr/lib/libSystem.B.dylib", 1);
        mal = dlsym(ls, "malloc"); fre = dlsym(ls, "free"); seek = dlsym(ls, "lseek");
        data_make = dlsym(cf, "CFDataCreate");
        plist_make = dlsym(cf, "CFPropertyListCreateWithData");
        rel = dlsym(cf, "CFRelease");
    }
    CFDictionaryRef mine = make_info(path);
    if (!mine) return r;
    if (*info) rel(*info);
    *info = mine;
    return 0;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void* with; const void* of; } interpose[] = {
    {(const void*)validate, (const void*)MISValidateSignatureAndCopyInfo},
};

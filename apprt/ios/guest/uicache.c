// uicache (iOS 8+ jailbreaks): put over the bootstrap's /usr/bin/uicache, whose 2011 method (delete the
// MobileInstallation cache) does nothing on iOS 8+. Registers with LaunchServices the /Applications bundles it does
// not know yet (Cydia and what dpkg installs) and unregisters the ones dpkg removed. Never a full database rebuild:
// that drops SpringBoard from the database here, and SpringBoard then aborts at the next start.
void* dlopen(const char*, int); void* dlsym(void*, const char*); int write(int, const void*, unsigned long);
void* objc_getClass(const char*); void* sel_registerName(const char*); void* objc_msgSend(void*, void*, ...);

#define M0(o, s) ((void* (*)(void*, void*))objc_msgSend)((o), sel_registerName(s))
#define M1(o, s, a) ((void* (*)(void*, void*, void*))objc_msgSend)((o), sel_registerName(s), (a))
#define B1(o, s, a) ((signed char (*)(void*, void*, void*))objc_msgSend)((o), sel_registerName(s), (a))
#define M2(o, s, a, b) ((void* (*)(void*, void*, void*, void*))objc_msgSend)((o), sel_registerName(s), (a), (b))

static void* str(const char* s) { return M1(objc_getClass("NSString"), "stringWithUTF8String:", (void*)s); }
static void say(const char* a, void* path) {
    const char* p = M0(path, "UTF8String");
    unsigned long n = 0, m = 0;
    while (a[n]) n++;
    while (p[m]) m++;
    write(2, a, n); write(2, p, m); write(2, "\n", 1);
}

int main(void) {
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", 1);
    M0(M0(objc_getClass("NSAutoreleasePool"), "alloc"), "init");
    void* ws = M0(objc_getClass("LSApplicationWorkspace"), "defaultWorkspace");
    void* fm = M0(objc_getClass("NSFileManager"), "defaultManager");
    if (!ws) return 1;
    void* dir = str("/Applications");
    void* names = M2(fm, "contentsOfDirectoryAtPath:error:", dir, 0);
    void* all = M0(ws, "allApplications");
    void* known = M0(objc_getClass("NSMutableSet"), "set");
    int failed = 0;
    long count = (long)M0(all, "count");
    for (long i = 0; i < count; i++) {
        void* url = M0(M1(all, "objectAtIndex:", (void*)i), "bundleURL");
        void* path = url ? M0(url, "path") : 0;
        if (!path) continue;
        M1(known, "addObject:", M0(path, "lastPathComponent"));
        if (B1(path, "hasPrefix:", str("/Applications/")) && !B1(fm, "fileExistsAtPath:", path)) {
            say("uicache: unregister ", path);
            B1(ws, "unregisterApplication:", url);
        }
    }
    count = (long)M0(names, "count");
    for (long i = 0; i < count; i++) {
        void* name = M1(names, "objectAtIndex:", (void*)i);
        if (!B1(name, "hasSuffix:", str(".app")) || B1(known, "containsObject:", name)) continue;
        void* path = M1(dir, "stringByAppendingPathComponent:", name);
        void* info = M1(objc_getClass("NSDictionary"), "dictionaryWithContentsOfFile:",
                        M1(path, "stringByAppendingPathComponent:", str("Info.plist")));
        void* ident = info ? M1(info, "objectForKey:", str("CFBundleIdentifier")) : 0;
        if (!ident) continue;
        void* d = M0(objc_getClass("NSMutableDictionary"), "dictionary");
        M2(d, "setObject:forKey:", str("System"), str("ApplicationType"));
        M2(d, "setObject:forKey:", ident, str("CFBundleIdentifier"));
        M2(d, "setObject:forKey:", ident, str("CodeInfoIdentifier"));
        M2(d, "setObject:forKey:", path, str("Path"));
        say("uicache: register ", path);
        if (!B1(ws, "registerApplicationDictionary:", d)) { say("uicache: FAILED ", path); failed = 1; }
    }
    return failed;
}

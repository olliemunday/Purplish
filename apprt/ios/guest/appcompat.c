// appcompat.dylib: per-app fixes for app bugs (not emulator bugs) that would also break the app on a real iOS 6
// device. Inserted into every user app (DYLD_INSERT_LIBRARIES, set by main.mm through IOSUSER_EXEC_ENV); each
// fix first checks that the exact binary it was written for is the one running, and does nothing otherwise.
//
// Fixes:
// - Call of Duty: World at War Zombies II 1.4.1 (com.activision.callofdutyshi, Marmalade "Airplay v4.2.0beta"):
//   -[S3EViewController initMoviePlayer] (0x4ff18) only builds a working player when s3e's OS version is 3.x
//   (3.2: MPMoviePlayerViewController initWithContentURL:; 3.0/3.1: MPMoviePlayerController initWithContentURL:).
//   On 4.0+ it only alloc's an MPMoviePlayerController and never inits it, then -setControlStyle: on it reads a
//   nil ivar (crash at 0x4 on device) and the intro never plays. The binary reads its own __TEXT, so the code
//   cannot be patched; instead initMoviePlayer runs with s3e's version struct set to 3.2 (the
//   MPMoviePlayerViewController path, which iOS 6 still supports) and restored afterwards.
typedef unsigned int uint32_t;
typedef signed char BOOL;
typedef struct objc_class* Class;
typedef struct objc_object* id;
typedef struct objc_selector* SEL;
typedef struct objc_method* Method;
typedef void (*IMP)(void);
struct mach_header;

Class objc_getClass(const char*);
SEL sel_registerName(const char*);
Method class_getInstanceMethod(Class, SEL);
IMP method_getImplementation(Method);
IMP method_setImplementation(Method, IMP);
const struct mach_header* _dyld_get_image_header(uint32_t);
long _dyld_get_image_vmaddr_slide(uint32_t);
int write(int, const void*, unsigned long);
unsigned long strlen(const char*);

static void say(const char* s) { write(2, s, strlen(s)); }

// ---- COD WAW Zombies II 1.4.1 ----
static unsigned char (*cod141_orig)(id, SEL);
static int* volatile* const cod141_version_ptr = (int* volatile*)0xa002f0;   // -> s3e OS version {major, minor}

static unsigned char cod141_initMoviePlayer(id self, SEL cmd) {
    int* v = *cod141_version_ptr;
    int major = v[0], minor = v[1];
    v[0] = 3;
    v[1] = 2;
    unsigned char r = cod141_orig(self, cmd);
    v[0] = major;
    v[1] = minor;
    return r;
}

static void cod141_install(void) {
    // Non-PIE main image at 0x1000; the instructions of the version check and the movie method's address must match.
    if ((uint32_t)_dyld_get_image_header(0) != 0x1000 || _dyld_get_image_vmaddr_slide(0) != 0) return;
    Class c = objc_getClass("S3EViewController");
    if (!c) return;
    Method m = class_getInstanceMethod(c, sel_registerName("initMoviePlayer"));
    if (!m || (uint32_t)method_getImplementation(m) != 0x4ff18) return;
    const volatile uint32_t* code = (const volatile uint32_t*)0x4ff90;
    if (code[0] != 0xe3530003 || code[4] != 0xe3530001) return;   // cmp r3, #3 ... cmp r3, #1
    uint32_t vp = (uint32_t)*cod141_version_ptr;
    if (vp < 0xa00000 || vp >= 0xa10000) return;                  // inside __DATA
    cod141_orig = (unsigned char (*)(id, SEL))method_setImplementation(m, (IMP)cod141_initMoviePlayer);
    say("[appcompat] COD WAW Zombies II 1.4.1: initMoviePlayer takes the iOS 3.2 movie path\n");
}

__attribute__((constructor)) static void appcompat_init(void) {
    if (!objc_getClass("NSObject")) return;
    cod141_install();
}

// fullscreen.dylib: apps fill a panel bigger than iOS 6 knows (PURPLISH_SCREEN test switch, native/profile/profile.cpp).
//
// iOS 6 UIKit only knows 480- and 568-point screens. With the emulated panel set to another size (e.g. 750x1334 =
// 375x667 points at scale 2) SpringBoard draws the whole panel, but every app falls back to the 480-point letterbox.
// This swizzles -[UIScreen bounds] and -[UIScreen applicationFrame] in the app to the panel's point size, in a
// constructor before UIApplicationMain makes the key window. The real screen (backboardd, IOMFB, touch) already is that
// size, so UIKit applies no letterbox transform and touch lines up. Same approach as Skeuse's SkeuseFullScreen tweak
// (github.com/KiwiOnGit/Skeuse, tools/skeuse_fullscreen.c) on a real iPhone 6s. Scale is never changed: iOS 6 code
// expects 1 or 2.
//
// Inserted into apps (system and user: rule key "/Applications/", not SpringBoard) through IOSUSER_EXEC_ENV, with
// PURPLISH_FS_PT=<w>x<h> (points) set by the same rule. ObjC swizzle, not symbol rebinding: UIKit's own calls to
// -bounds are inside the shared cache.
//
// 4-inch apps: Calculator's keypad and Notes' paper art ship only as -568h@2x, which UIKit appends only on a 568-point
// tall screen. They get 568 tall (Calculator 320 wide, Notes the full width), as in Skeuse.
typedef unsigned int uint32_t;
typedef struct objc_class* Class;
typedef struct objc_object* id;
typedef struct objc_selector* SEL;
typedef struct objc_method* Method;
typedef void (*IMP)(void);

Class objc_getClass(const char*);
SEL sel_registerName(const char*);
Method class_getInstanceMethod(Class, SEL);
IMP method_setImplementation(Method, IMP);
uint32_t _dyld_image_count(void);
const char* _dyld_get_image_name(uint32_t);
char* getenv(const char*);
char* strstr(const char*, const char*);
int write(int, const void*, unsigned long);
unsigned long strlen(const char*);

static void say(const char* s) { write(2, s, strlen(s)); }

// CGRect on armv7: returned through the hidden sret pointer in r0, like UIKit's own -bounds.
typedef struct { float x, y, w, h; } Rect;

#define STATUS_BAR 20.0f
static float g_w, g_h;

static Rect fs_bounds(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    Rect r = {0, 0, g_w, g_h};
    return r;
}
static Rect fs_app_frame(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    Rect r = {0, STATUS_BAR, g_w, g_h - STATUS_BAR};
    return r;
}

static const char* num(const char* s, unsigned* v) {
    *v = 0;
    while (*s >= '0' && *s <= '9') *v = *v * 10 + (unsigned)(*s++ - '0');
    return s;
}

__attribute__((constructor)) static void fullscreen_init(void) {
    const char* spec = getenv("PURPLISH_FS_PT");
    const char* exe = _dyld_image_count() ? _dyld_get_image_name(0) : 0;
    if (!spec || !exe || !strstr(exe, ".app/") || strstr(exe, "/SpringBoard.app/")) return;
    unsigned w, h;
    const char* p = num(spec, &w);
    if (*p != 'x') return;
    num(p + 1, &h);
    if (w < 320 || h < 480) return;
    g_w = (float)w;
    g_h = (float)h;
    if (strstr(exe, "/Calculator.app/")) g_w = 320.0f, g_h = 568.0f;
    else if (strstr(exe, "/MobileNotes.app/")) g_h = 568.0f;

    Class screen = objc_getClass("UIScreen");
    if (!screen) return;   // not a UIKit app
    Method b = class_getInstanceMethod(screen, sel_registerName("bounds"));
    Method a = class_getInstanceMethod(screen, sel_registerName("applicationFrame"));
    if (b) method_setImplementation(b, (IMP)fs_bounds);
    if (a) method_setImplementation(a, (IMP)fs_app_frame);
    say("fullscreen: UIScreen bounds swizzled\n");
}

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
IMP method_getImplementation(Method);
const char* method_getTypeEncoding(Method);
uint32_t _dyld_image_count(void);
const char* _dyld_get_image_name(uint32_t);
char* getenv(const char*);
char* strstr(const char*, const char*);
int snprintf(char*, unsigned long, const char*, ...);
id objc_msgSend(id, SEL, ...);
void objc_msgSend_stret(void*, id, SEL, ...);
Class object_getClass(id);
const char* class_getName(Class);
IMP class_replaceMethod(Class, SEL, IMP, const char*);
int write(int, const void*, unsigned long);
unsigned long strlen(const char*);

static void say(const char* s) { write(2, s, strlen(s)); }

// CGRect on armv7: returned through the hidden sret pointer in r0, like UIKit's own -bounds.
typedef struct { float x, y, w, h; } Rect;

#define STATUS_BAR 20.0f
static float g_w, g_h;

// ---- SpringBoard: the lock screen's camera grabber ----------------------------------------------------------------
// SpringBoard runs natively at the panel's real point size, but its lock screen was laid out for 320 points: the slide
// well is centred in the wider SBAwayLockBar while the camera grabber (a 30x52 UIImageView) keeps its 320-point x. Put
// it the stock distance (19 points) past the well's right edge, whatever the width.
static IMP g_orig_layout;
static int streq(const char* a, const char* b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static Rect frame_of(id v) {
    Rect f;
    objc_msgSend_stret(&f, v, sel_registerName("frame"));
    return f;
}
static void fix_lockbar(id bar) {
    id subs = objc_msgSend(bar, sel_registerName("subviews"));
    unsigned n = (unsigned)(unsigned long)objc_msgSend(subs, sel_registerName("count"));
    id well = 0, cam = 0;
    for (unsigned i = 0; i < n; i++) {
        id v = objc_msgSend(subs, sel_registerName("objectAtIndex:"), i);
        const char* cn = class_getName(object_getClass(v));
        Rect f = frame_of(v);
        if (streq(cn, "TPWell")) well = v;
        else if (streq(cn, "UIImageView") && f.w > 25 && f.w < 40 && f.h > 45 && f.h < 60) cam = v;
    }
    if (!well || !cam) return;
    Rect w = frame_of(well), c = frame_of(cam);
    float x = w.x + w.w + 19.0f;
    if (c.x == x) return;
    c.x = x;
    ((void (*)(id, SEL, Rect))objc_msgSend)(cam, sel_registerName("setFrame:"), c);
}
static void install_audit(void);
static void sb_layout(id self, SEL _cmd) {
    install_audit();
    ((void (*)(id, SEL))g_orig_layout)(self, _cmd);
    id subs = objc_msgSend(self, sel_registerName("subviews"));
    unsigned n = (unsigned)(unsigned long)objc_msgSend(subs, sel_registerName("count"));
    for (unsigned i = 0; i < n; i++) {
        id v = objc_msgSend(subs, sel_registerName("objectAtIndex:"), i);
        if (streq(class_getName(object_getClass(v)), "SBAwayLockBar")) fix_lockbar(v);
    }
}

// ---- audit (PURPLISH_FS_AUDIT=1): views laid out for 320 points inside a wider superview ---------------------------
// After every UIWindow layout, walk the tree and log each view that is 320 wide, or ends at x=320, or is a fixed-width
// image/label hugging the left 320 points of a wider parent. One line per distinct finding, per process.
static unsigned g_seen[1024];
static int g_nseen;
static unsigned hash_str(const char* s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }
static int seen_before(const char* line) {
    unsigned h = hash_str(line);
    for (int i = 0; i < g_nseen; i++) if (g_seen[i] == h) return 1;
    if (g_nseen < 1024) g_seen[g_nseen++] = h;
    return 0;
}
static float absf(float v) { return v < 0 ? -v : v; }
static void audit_walk(id v, int depth, float pw, const char* path) {
    Rect f = frame_of(v);
    const char* cn = class_getName(object_getClass(v));
    char line[220];
    if (pw > 340.0f && f.w > 1.0f) {
        const char* why = 0;
        if (absf(f.w - 320.0f) < 2.0f) why = "w=320";
        else if (f.x > -1.0f && absf(f.x + f.w - 320.0f) < 2.0f && f.w > 40.0f) why = "right edge at 320";
        if (why) {
            snprintf(line, sizeof line, "audit: %s > %s %.0f %.0f %.0f %.0f in %.0f (%s)\n", path, cn, f.x, f.y, f.w, f.h, pw, why);
            if (!seen_before(line)) say(line);
        }
    }
    if (depth >= 14) return;
    id subs = objc_msgSend(v, sel_registerName("subviews"));
    unsigned n = (unsigned)(unsigned long)objc_msgSend(subs, sel_registerName("count"));
    char np[160];
    snprintf(np, sizeof np, "%s > %s", depth < 3 ? path : "..", cn);
    for (unsigned i = 0; i < n; i++) audit_walk(objc_msgSend(subs, sel_registerName("objectAtIndex:"), i), depth + 1, f.w, depth < 3 ? np : path);
}
// A run-loop timer rather than a layout hook: SpringBoard's folders and Newsstand lay out without their window's
// layoutSubviews running. Walks every UIApplication window every two seconds (dedup keeps the log short).
typedef void* CFTimerRef;
// CoreFoundation by dlsym too (see full_width_target): an import here also halts dyld in processes without CF.
void* dlsym(void*, const char*);
static void dump_tree(id v, int depth, const char* tag) {
    Rect f = frame_of(v);
    char line[200];
    snprintf(line, sizeof line, "dump %s: %*s%s %.0f %.0f %.0f %.0f\n", tag, depth * 2, "", class_getName(object_getClass(v)), f.x, f.y, f.w, f.h);
    if (!seen_before(line)) say(line);
    if (streq(class_getName(object_getClass(v)), "SBIconListView")) {
        float t = ((float (*)(id, SEL))objc_msgSend)(v, sel_registerName("topIconInset"));
        float b = ((float (*)(id, SEL))objc_msgSend)(v, sel_registerName("bottomIconInset"));
        float vp = ((float (*)(id, SEL))objc_msgSend)(v, sel_registerName("verticalIconPadding"));
        float hp = ((float (*)(id, SEL))objc_msgSend)(v, sel_registerName("horizontalIconPadding"));
        float si = ((float (*)(id, SEL))objc_msgSend)(v, sel_registerName("sideIconInset"));
        snprintf(line, sizeof line, "dump metrics: top %.2f bottom %.2f vpad %.2f hpad %.2f side %.2f\n", t, b, vp, hp, si);
        if (!seen_before(line)) say(line);
    }
    if (depth >= 8) return;
    id subs = objc_msgSend(v, sel_registerName("subviews"));
    unsigned n = (unsigned)(unsigned long)objc_msgSend(subs, sel_registerName("count"));
    for (unsigned i = 0; i < n && i < 12; i++) dump_tree(objc_msgSend(subs, sel_registerName("objectAtIndex:"), i), depth + 1, tag);
}
static void audit_tick(CFTimerRef t, void* info) {
    (void)t; (void)info;
    id app = objc_msgSend((id)objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
    if (!app) return;
    id wins = objc_msgSend(app, sel_registerName("windows"));
    unsigned n = (unsigned)(unsigned long)objc_msgSend(wins, sel_registerName("count"));
    for (unsigned i = 0; i < n; i++) {
        id w = objc_msgSend(wins, sel_registerName("objectAtIndex:"), i);
        Rect f = frame_of(w);
        audit_walk(w, 0, f.w, class_getName(object_getClass(w)));
        const char* a = getenv("PURPLISH_FS_AUDIT");
        if (a[0] == '3' || (a[0] == '2' && streq(class_getName(object_getClass(w)), "UITextEffectsWindow"))) dump_tree(w, 0, "kb");
    }
}
static int g_audit_done;
// Not from the constructor: CoreFoundation is not up yet at load time. First use of a hooked method is late enough.
static void install_audit(void) {
    if (g_audit_done || !getenv("PURPLISH_FS_AUDIT")) return;
    g_audit_done = 1;
    void* const any = (void*)-2;   // RTLD_DEFAULT
    double (*now)(void) = (double (*)(void))dlsym(any, "CFAbsoluteTimeGetCurrent");
    CFTimerRef (*mk)(void*, double, double, unsigned long, long, void (*)(CFTimerRef, void*), void*) =
        (CFTimerRef (*)(void*, double, double, unsigned long, long, void (*)(CFTimerRef, void*), void*))dlsym(any, "CFRunLoopTimerCreate");
    void* (*main_rl)(void) = (void* (*)(void))dlsym(any, "CFRunLoopGetMain");
    void (*add)(void*, CFTimerRef, void*) = (void (*)(void*, CFTimerRef, void*))dlsym(any, "CFRunLoopAddTimer");
    void** common = (void**)dlsym(any, "kCFRunLoopCommonModes");
    if (!now || !mk || !main_rl || !add || !common) return;
    CFTimerRef t = mk(0 /* kCFAllocatorDefault */, now() + 3.0, 2.0, 0, 0, audit_tick, 0);
    add(main_rl(), t, *common);
    say("fullscreen: audit on\n");
}

// ---- keyboard: UIKit lays the keyboard out 320 wide and centres it. Stretch its host view horizontally to the screen
// width. A view transform (not a frame change) so UIKit's own frame bookkeeping stays at 320 and hit testing follows.
typedef struct { float a, b, c, d, tx, ty; } Affine;
static IMP g_orig_kb_layout;
static void kb_layout(id self, SEL _cmd) {
    ((void (*)(id, SEL))g_orig_kb_layout)(self, _cmd);
    // Uniform scale (keys keep their shape), bottom edge fixed.
    float k = g_w / 320.0f;
    Affine t = { k, 0, 0, k, 0, -216.0f * (k - 1.0f) / 2.0f };
    ((void (*)(id, SEL, Affine))objc_msgSend)(self, sel_registerName("setTransform:"), t);
}
// Key-press bubbles: UIKit adds UIKBKeyView popups straight to the text-effects window, placed from the 320-wide
// keyboard geometry. Map their frame through the same scale as the keyboard host view.
static IMP g_orig_key_setframe;
static void key_setframe(id self, SEL _cmd, Rect r) {
    id sup = objc_msgSend(self, sel_registerName("superview"));
    if (sup && streq(class_getName(object_getClass(sup)), "UITextEffectsWindow") && r.w > 1.0f) {
        float k = g_w / 320.0f, x0 = (g_w - 320.0f) / 2.0f, y0 = g_h - 216.0f;
        float cx = g_w / 2.0f + (r.x + r.w / 2.0f - x0 - 160.0f) * k;
        float cy = g_h - (216.0f - (r.y + r.h / 2.0f - y0)) * k;
        Affine id_ = { 1, 0, 0, 1, 0, 0 }, sc = { k, 0, 0, k, 0, 0 };
        ((void (*)(id, SEL, Affine))objc_msgSend)(self, sel_registerName("setTransform:"), id_);
        Rect n = { cx - r.w / 2.0f, cy - r.h / 2.0f, r.w, r.h };
        ((void (*)(id, SEL, Rect))g_orig_key_setframe)(self, _cmd, n);
        ((void (*)(id, SEL, Affine))objc_msgSend)(self, sel_registerName("setTransform:"), sc);
        return;
    }
    ((void (*)(id, SEL, Rect))g_orig_key_setframe)(self, _cmd, r);
}
// ---- auto-stretch: a view placed at x=0 with width 320 inside a parent exactly as wide as the screen is a view
// built for a 320-point screen (bar backgrounds, shadows, full-bleed images and containers). Stretch it to the
// parent's width. Done in setFrame: (it sees the app's explicit frames) and didMoveToSuperview (frame set before
// the view was added). Keyboard views are left to their own hook. PURPLISH_FS_STRETCH=0 turns it off.
static void hook_image_draw(void);
static IMP g_orig_setframe, g_orig_movedsuper;
static int g_stretch_off;
static int starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return 0; return 1; }
static int stretchable(id v, Rect r, float* pw) {
    if (g_stretch_off || r.x < -0.5f || r.x > 0.5f || r.w < 319.0f || r.w > 321.0f) return 0;
    id sup = objc_msgSend(v, sel_registerName("superview"));
    if (!sup) return 0;
    Rect sf = frame_of(sup);
    if (sf.w < g_w - 1.0f || sf.w > g_w + 1.0f) return 0;
    const char* cn = class_getName(object_getClass(v));
    if (starts(cn, "UIKB") || starts(cn, "UIKeyboard") || starts(cn, "UIPeripheral") || starts(cn, "UIInput")) return 0;
    *pw = sf.w;
    return 1;
}
static void ui_setframe(id self, SEL _cmd, Rect r) {
    float pw;
    if (stretchable(self, r, &pw)) r.w = pw;
    ((void (*)(id, SEL, Rect))g_orig_setframe)(self, _cmd, r);
}
static void ui_moved_super(id self, SEL _cmd) {
    ((void (*)(id, SEL))g_orig_movedsuper)(self, _cmd);
    Rect r = frame_of(self);
    float pw;
    if (stretchable(self, r, &pw)) {
        r.w = pw;
        ((void (*)(id, SEL, Rect))objc_msgSend)(self, sel_registerName("setFrame:"), r);
    }
}
static void hook_stretch(void) {
    if (getenv("PURPLISH_FS_STRETCH") && getenv("PURPLISH_FS_STRETCH")[0] == '0') { g_stretch_off = 1; return; }
    Class u = objc_getClass("UIView");
    if (!u || g_w <= 321.0f) return;
    Method f = class_getInstanceMethod(u, sel_registerName("setFrame:"));
    Method m = class_getInstanceMethod(u, sel_registerName("didMoveToSuperview"));
    if (!f || !m) return;
    g_orig_setframe = method_getImplementation(f);
    g_orig_movedsuper = method_getImplementation(m);
    class_replaceMethod(u, sel_registerName("setFrame:"), (IMP)ui_setframe, method_getTypeEncoding(f));
    class_replaceMethod(u, sel_registerName("didMoveToSuperview"), (IMP)ui_moved_super, method_getTypeEncoding(m));
    hook_image_draw();
    say("fullscreen: auto-stretch on\n");
}

// ---- auto-stretch of drawn art: a 320-point-wide image drawn at x=0 into a full-width bitmap (bar backgrounds drawn in
// drawRect) is drawn the full width instead. Only when the destination bitmap is the screen width, so 320-wide
// offscreen drawing (keyboard art, thumbnails) is untouched.
// Looked up at run time, not imported: DYLD_INSERT_LIBRARIES reaches processes without UIKit/CoreGraphics (.app
// daemons such as MobileStorageMounter, and children that inherit the env: Cydia's apt methods, Terminal's bash),
// and a flat-namespace import of a CG symbol made dyld halt each of them ("Symbol not found").
#define FS_RTLD_DEFAULT ((void*)-2)
typedef struct { float x, y; } Pt;
typedef struct { float w, h; } Sz;
static IMP g_orig_draw_at, g_orig_draw_at3;
static int full_width_target(id img, float x) {
    if (g_stretch_off || x < -0.5f || x > 0.5f) return 0;
    Sz sz = {0, 0};
    objc_msgSend_stret(&sz, img, sel_registerName("size"));
    if (sz.w < 319.0f || sz.w > 321.0f) return 0;
    static void* (*get_ctx)(void);
    static unsigned long (*ctx_width)(void*);
    if (!get_ctx) get_ctx = (void* (*)(void))dlsym(FS_RTLD_DEFAULT, "UIGraphicsGetCurrentContext");
    if (!ctx_width) ctx_width = (unsigned long (*)(void*))dlsym(FS_RTLD_DEFAULT, "CGBitmapContextGetWidth");
    if (!get_ctx || !ctx_width) return 0;
    void* c = get_ctx();
    if (!c) return 0;
    unsigned long bw = ctx_width(c);
    return bw == (unsigned long)(g_w + 0.5f) || bw == (unsigned long)(g_w * 2.0f + 0.5f);
}
static void img_draw_at(id self, SEL _cmd, Pt p) {
    if (full_width_target(self, p.x)) {
        Sz sz = {0, 0};
        objc_msgSend_stret(&sz, self, sel_registerName("size"));
        Rect r = { p.x, p.y, g_w, sz.h };
        ((void (*)(id, SEL, Rect))objc_msgSend)(self, sel_registerName("drawInRect:"), r);
        return;
    }
    ((void (*)(id, SEL, Pt))g_orig_draw_at)(self, _cmd, p);
}
static void img_draw_at3(id self, SEL _cmd, Pt p, int mode, float alpha) {
    if (full_width_target(self, p.x)) {
        Sz sz = {0, 0};
        objc_msgSend_stret(&sz, self, sel_registerName("size"));
        Rect r = { p.x, p.y, g_w, sz.h };
        ((void (*)(id, SEL, Rect, int, float))objc_msgSend)(self, sel_registerName("drawInRect:blendMode:alpha:"), r, mode, alpha);
        return;
    }
    ((void (*)(id, SEL, Pt, int, float))g_orig_draw_at3)(self, _cmd, p, mode, alpha);
}
static void hook_image_draw(void) {
    Class u = objc_getClass("UIImage");
    if (!u || g_w <= 321.0f || g_stretch_off) return;
    Method a = class_getInstanceMethod(u, sel_registerName("drawAtPoint:"));
    Method b = class_getInstanceMethod(u, sel_registerName("drawAtPoint:blendMode:alpha:"));
    if (a) { g_orig_draw_at = method_getImplementation(a); class_replaceMethod(u, sel_registerName("drawAtPoint:"), (IMP)img_draw_at, method_getTypeEncoding(a)); }
    if (b) { g_orig_draw_at3 = method_getImplementation(b); class_replaceMethod(u, sel_registerName("drawAtPoint:blendMode:alpha:"), (IMP)img_draw_at3, method_getTypeEncoding(b)); }
}

// Home screen: the stock iPhone layout keeps a small side inset and a wide gap between icons. At 375 points make the
// side inset equal to the gap (the iPad mini look): inset = (width - 4 icons) / 5. The list view then derives the padding.
static IMP g_orig_top;
static IMP g_orig_side;
static float sb_side_inset(id self, SEL _cmd) {
    // The dock keeps its stock 320-point spacing, centred, so the icons stay on the dock shelf.
    if (streq(class_getName(object_getClass(self)), "SBDockIconListView"))
        return ((float (*)(id, SEL))g_orig_side)(self, _cmd) + (g_w - 320.0f) / 2.0f;
    return (g_w - 4.0f * 57.0f) / 5.0f;
}
// Top and bottom insets equal to the side inset, so the grid has the same margin all round and the row gap follows.
static float sb_vert_inset(id self, SEL _cmd) {
    (void)_cmd;
    const char* cn = class_getName(object_getClass(self));
    Method orig = 0; (void)orig;
    if (streq(cn, "SBDockIconListView")) return ((float (*)(id, SEL))g_orig_top)(self, _cmd);
    return (g_w - 4.0f * 57.0f) / 5.0f;
}
static void hook_icon_layout(void) {
    Class lv = objc_getClass("SBIconListView");
    if (!lv || g_w <= 321.0f) return;
    Method m = class_getInstanceMethod(lv, sel_registerName("sideIconInset"));
    Method tm = class_getInstanceMethod(lv, sel_registerName("topIconInset"));
    Method bm = class_getInstanceMethod(lv, sel_registerName("bottomIconInset"));
    if (tm && bm) {
        g_orig_top = method_getImplementation(tm);
        class_replaceMethod(lv, sel_registerName("topIconInset"), (IMP)sb_vert_inset, method_getTypeEncoding(tm));
        class_replaceMethod(lv, sel_registerName("bottomIconInset"), (IMP)sb_vert_inset, method_getTypeEncoding(bm));
    }
    if (m) { g_orig_side = method_getImplementation(m); class_replaceMethod(lv, sel_registerName("sideIconInset"), (IMP)sb_side_inset, method_getTypeEncoding(m)); say("fullscreen: icon inset set\n"); }
}

static void hook_keyboard(void) {
    Class k = objc_getClass("UIPeripheralHostView");
    if (!k || g_w <= 321.0f) return;
    Method m = class_getInstanceMethod(k, sel_registerName("layoutSubviews"));
    if (!m) return;
    g_orig_kb_layout = method_getImplementation(m);
    class_replaceMethod(k, sel_registerName("layoutSubviews"), (IMP)kb_layout, method_getTypeEncoding(m));
    Class kv = objc_getClass("UIKBKeyView");
    Method fm = kv ? class_getInstanceMethod(kv, sel_registerName("setFrame:")) : 0;
    if (fm) {
        g_orig_key_setframe = method_getImplementation(fm);
        class_replaceMethod(kv, sel_registerName("setFrame:"), (IMP)key_setframe, method_getTypeEncoding(fm));
    }
    say("fullscreen: keyboard scaled\n");
}

static void install_audit(void);
static Rect fs_bounds(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    install_audit();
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
    if (!spec || !exe || !strstr(exe, ".app/")) return;
    unsigned w, h;
    const char* p = num(spec, &w);
    if (*p != 'x') return;
    num(p + 1, &h);
    if (w < 320 || h < 480) return;
    if (strstr(exe, "/SpringBoard.app/")) {
        Class av = objc_getClass("SBAwayView");
        if (!av) return;
        Method lm = class_getInstanceMethod(av, sel_registerName("layoutSubviews"));
        if (!lm) return;
        g_orig_layout = method_getImplementation(lm);
        class_replaceMethod(av, sel_registerName("layoutSubviews"), (IMP)sb_layout, method_getTypeEncoding(lm));
        say("fullscreen: SpringBoard lock screen hooked\n");
        g_w = (float)w;
        g_h = (float)h;
        hook_keyboard();
        hook_stretch();
        hook_icon_layout();
        return;
    }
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
    hook_keyboard();
    hook_stretch();
}

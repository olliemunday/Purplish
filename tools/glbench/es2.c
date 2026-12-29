/* GL Bench: an iOS app that draws as a 2D or 3D game does, in six loads one after the other, and logs for each the
 * frames per second, the time a frame's GL calls take and the time its present takes. Everything is looked up at
 * run time (no iOS SDK). ES 2. */
typedef struct objc_object *id;
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef struct { float x, y, w, h; } CGRect;
typedef unsigned long size_t;
typedef unsigned long long u64;
typedef unsigned u32;
Class objc_getClass(const char *);
SEL sel_registerName(const char *);
id objc_msgSend(id, SEL, ...);
void objc_msgSend_stret(void *, id, SEL, ...);
void *objc_autoreleasePoolPush(void);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);

#define S(name) sel_registerName(name)
#define CLS(name) ((id)objc_getClass(name))
typedef id (*Get)(id, SEL);
typedef id (*Get1)(id, SEL, id);
static id get(id o, const char *n) { return ((Get)objc_msgSend)(o, S(n)); }
static id get1(id o, const char *n, id a) { return ((Get1)objc_msgSend)(o, S(n), a); }
static id str(const char *s) {
    return ((id (*)(id, SEL, const char *))objc_msgSend)(CLS("NSString"), S("stringWithUTF8String:"), s);
}

static void *gl, *sys;
#define F(ret, name, ...) static ret (*name)(__VA_ARGS__);
#define GLS(X) \
    X(void, glGenFramebuffers, int, u32 *) X(void, glBindFramebuffer, u32, u32) \
    X(void, glGenRenderbuffers, int, u32 *) X(void, glBindRenderbuffer, u32, u32) \
    X(void, glFramebufferRenderbuffer, u32, u32, u32, u32) X(u32, glCheckFramebufferStatus, u32) \
    X(void, glGetRenderbufferParameteriv, u32, u32, int *) X(u32, glCreateShader, u32) \
    X(void, glShaderSource, u32, int, const char **, const int *) X(void, glCompileShader, u32) \
    X(u32, glCreateProgram, void) X(void, glAttachShader, u32, u32) X(void, glLinkProgram, u32) \
    X(void, glBindAttribLocation, u32, u32, const char *) X(int, glGetUniformLocation, u32, const char *) \
    X(void, glUseProgram, u32) X(void, glUniform1i, int, int) X(void, glUniform4fv, int, int, const float *) \
    X(void, glUniformMatrix4fv, int, int, unsigned char, const float *) X(void, glGenTextures, int, u32 *) \
    X(void, glBindTexture, u32, u32) X(void, glTexParameteri, u32, u32, int) \
    X(void, glTexImage2D, u32, int, int, int, int, int, u32, u32, const void *) \
    X(void, glTexSubImage2D, u32, int, int, int, int, int, u32, u32, const void *) \
    X(void, glGenBuffers, int, u32 *) X(void, glBindBuffer, u32, u32) \
    X(void, glDeleteBuffers, int, const u32 *) X(void, glBufferData, u32, int, const void *, u32) X(void, glBufferSubData, u32, int, int, const void *) \
    X(void, glVertexAttribPointer, u32, int, u32, unsigned char, int, const void *) \
    X(void, glEnableVertexAttribArray, u32) X(void, glDrawArrays, u32, int, int) \
    X(void, glDrawElements, u32, int, u32, const void *) X(void, glEnable, u32) X(void, glBlendFunc, u32, u32) \
    X(void, glViewport, int, int, int, int) X(void, glClearColorX, void) X(void, glClear, u32) X(u32, glGetError, void)
GLS(F)

static id g_view;
static u64 (*now_abs)(void);
static double g_ns;     /* nanoseconds in a tick */

static Class layer_class(id self, SEL cmd) { return objc_getClass("CAEAGLLayer"); }

static float quad[4 * 4] = { -1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1 };
static float batch[2000 * 6 * 4];
static float grid[65 * 65 * 4];
static unsigned short grid_i[64 * 64 * 6];
static u32 pixels[256 * 256];

static const char *vs = "attribute vec2 p; attribute vec2 t; uniform mat4 m; varying vec2 v;"
                        "void main() { gl_Position = m * vec4(p, 0.0, 1.0); v = t; }";
static const char *fs = "precision mediump float; varying vec2 v; uniform sampler2D s; uniform vec4 c;"
                        "void main() { gl_FragColor = texture2D(s, v) * c; }";

static u32 shader(u32 type, const char *src) {
    u32 s = glCreateShader(type);
    glShaderSource(s, 1, &src, 0);
    glCompileShader(s);
    return s;
}
static void pointers(const void *base) {
    glVertexAttribPointer(0, 2, 0x1406, 0, 16, base);
    glVertexAttribPointer(1, 2, 0x1406, 0, 16, (const char *)base + 8);
}
static float frac(float f) { return f - (int)f; }

static void bench(id ctx) {
    void (*log)(id, ...) = dlsym(dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 2), "NSLog");
    id fmt = get(str("GLBENCH %s: %.1f fps, calls %.2f ms, present %.2f ms, worst frame %.1f ms, error %x"), "retain");
    u32 fb, rb, tex[8], prog, vbo[4];
    int w = 0, h = 0;
    ((int (*)(id, SEL, id))objc_msgSend)(CLS("EAGLContext"), S("setCurrentContext:"), ctx);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(0x8D40, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(0x8D41, rb);
    ((int (*)(id, SEL, u32, id))objc_msgSend)(ctx, S("renderbufferStorage:fromDrawable:"), 0x8D41, get(g_view, "layer"));
    glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb);
    glGetRenderbufferParameteriv(0x8D41, 0x8D42, &w);
    glGetRenderbufferParameteriv(0x8D41, 0x8D43, &h);
    log(get(str("GLBENCH start %d x %d status %x"), "retain"), w, h, glCheckFramebufferStatus(0x8D40));
    prog = glCreateProgram();
    glAttachShader(prog, shader(0x8B31, vs));
    glAttachShader(prog, shader(0x8B30, fs));
    glBindAttribLocation(prog, 0, "p");
    glBindAttribLocation(prog, 1, "t");
    glLinkProgram(prog);
    glUseProgram(prog);
    int um = glGetUniformLocation(prog, "m"), uc = glGetUniformLocation(prog, "c");
    glUniform1i(glGetUniformLocation(prog, "s"), 0);
    glGenTextures(8, tex);
    for (int t = 0; t < 8; t++) {
        for (int i = 0; i < 256 * 256; i++) pixels[i] = 0xff000000u | (u32)(i * 2654435761u >> 8) >> (t & 3);
        glBindTexture(0x0DE1, tex[t]);
        glTexParameteri(0x0DE1, 0x2801, 0x2601);
        glTexParameteri(0x0DE1, 0x2800, 0x2601);
        glTexImage2D(0x0DE1, 0, 0x1908, 256, 256, 0, 0x1908, 0x1401, pixels);
    }
    for (int y = 0; y < 65; y++) for (int x = 0; x < 65; x++) {
        float *v = grid + (y * 65 + x) * 4;
        v[0] = x / 32.f - 1; v[1] = y / 32.f - 1; v[2] = x / 64.f; v[3] = y / 64.f;
    }
    for (int y = 0, n = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
        int a = y * 65 + x;
        grid_i[n++] = a; grid_i[n++] = a + 1; grid_i[n++] = a + 65;
        grid_i[n++] = a + 1; grid_i[n++] = a + 66; grid_i[n++] = a + 65;
    }
    glGenBuffers(4, vbo);
    glBindBuffer(0x8892, vbo[0]); glBufferData(0x8892, sizeof quad, quad, 0x88E4);
    glBindBuffer(0x8892, vbo[1]); glBufferData(0x8892, sizeof grid, grid, 0x88E4);
    glBindBuffer(0x8892, vbo[2]); glBufferData(0x8892, sizeof batch, 0, 0x88E8);
    glBindBuffer(0x8893, vbo[3]); glBufferData(0x8893, sizeof grid_i, grid_i, 0x88E4);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnable(0x0BE2);
    glBlendFunc(0x0302, 0x0303);
    glViewport(0, 0, w, h);

    static const char *names[] = { "500 sprites, buffers", "500 sprites, client arrays", "one batch of 2000, new vertices",
                                   "40 meshes of 8192 triangles", "100 sprites, 4 texture uploads",
                                   "20 meshes, buffers changing in part and in size" };
    float m[16] = { 0 }, c[4] = { 1, 1, 1, 0.8f };
    m[10] = m[15] = 1;
    for (;;) for (int load = 0; load < 6; load++) {
        u64 calls = 0, present = 0, worst = 0, start = now_abs(), last = start;
        int frames = 0;
        void *pool = objc_autoreleasePoolPush();
        while ((now_abs() - start) * g_ns < 5e9) {
            u64 t0 = now_abs();
            glClear(0x4000);
            int draws = load < 2 ? 500 : load == 4 ? 100 : load == 3 ? 40 : load == 5 ? 20 : 1;
            int rows = 64;
            glBindBuffer(0x8892, load == 1 ? 0 : vbo[load == 3 || load == 5 ? 1 : load == 2 ? 2 : 0]);
            if (load != 1) pointers(0);
            if (load == 2) {
                for (int i = 0; i < 2000; i++) {
                    static const int order[6] = { 0, 1, 2, 1, 3, 2 };
                    float x = frac(i * 0.618f + frames * 0.002f) * 2 - 1, y = frac(i * 0.414f) * 2 - 1;
                    for (int k = 0; k < 6; k++) {
                        float *v = batch + (i * 6 + k) * 4, *q = quad + order[k] * 4;
                        v[0] = x + q[0] * 0.04f; v[1] = y + q[1] * 0.03f; v[2] = q[2]; v[3] = q[3];
                    }
                }
                glBufferSubData(0x8892, 0, sizeof batch, batch);
                m[0] = m[5] = 1; m[12] = m[13] = 0;
            }
            if (load == 4) for (int t = 0; t < 4; t++) {
                pixels[frames & 0xffff] ^= 0xffffff;
                glBindTexture(0x0DE1, tex[t]);
                glTexSubImage2D(0x0DE1, 0, 0, 0, 256, 256, 0x1908, 0x1401, pixels);
            }
            if (load == 5) {
                /* one row of vertices and one of indices move each frame; every 16 frames the buffer changes its size,
                 * every 64 both are made anew */
                int row = frames % 65, back = frames / 65 & 1;
                for (int x = 0; x < 65; x++) grid[(row * 65 + x) * 4 + 1] = row / 32.f - 1 + (back ? 0 : 0.01f);
                if (frames % 64 == 63) {
                    glDeleteBuffers(1, vbo + 1); glDeleteBuffers(1, vbo + 3);
                    glGenBuffers(1, vbo + 1); glGenBuffers(1, vbo + 3);
                    glBindBuffer(0x8892, vbo[1]); glBindBuffer(0x8893, vbo[3]);
                    glBufferData(0x8893, sizeof grid_i, grid_i, 0x88E4);
                    pointers(0);
                }
                rows = frames / 16 & 1 ? 32 : 64;
                if (frames % 16 == 0 || frames % 64 == 63) glBufferData(0x8892, (rows + 1) * 65 * 16, grid, 0x88E8);
                else if (row <= rows) glBufferSubData(0x8892, row * 65 * 16, 65 * 16, grid + row * 65 * 4);
                glBufferSubData(0x8893, row % 64 * 64 * 12, 64 * 12, grid_i + row % 64 * 64 * 6);
            }
            for (int d = 0; d < draws; d++) {
                glUseProgram(prog);
                glBindTexture(0x0DE1, tex[d & 7]);
                if (load != 2) {
                    m[0] = load == 3 || load == 5 ? 0.2f : 0.08f; m[5] = load == 3 || load == 5 ? 0.15f : 0.06f;
                    m[12] = frac(d * 0.618f + frames * 0.004f) * 2 - 1; m[13] = frac(d * 0.414f) * 2 - 1;
                }
                glUniformMatrix4fv(um, 1, 0, m);
                glUniform4fv(uc, 1, c);
                if (load == 1) pointers(quad);
                if (load == 3 || load == 5) glDrawElements(4, rows * 64 * 6, 0x1403, 0);
                else if (load == 2) glDrawArrays(4, 0, 12000);
                else glDrawArrays(5, 0, 4);
            }
            u64 t1 = now_abs();
            glBindRenderbuffer(0x8D41, rb);
            ((int (*)(id, SEL, u32))objc_msgSend)(ctx, S("presentRenderbuffer:"), 0x8D41);
            u64 t2 = now_abs();
            calls += t1 - t0; present += t2 - t1;
            if (frames && t2 - last > worst) worst = t2 - last;
            last = t2;
            frames++;
        }
        if (load == 5) glBufferData(0x8892, sizeof grid, grid, 0x88E4);     /* whole again for the meshes */
        double sec = (now_abs() - start) * g_ns / 1e9;
        log(fmt, names[load], frames / sec, calls * g_ns / 1e6 / frames, present * g_ns / 1e6 / frames,
            worst * g_ns / 1e6, glGetError());
        ((void (*)(void *))dlsym(sys, "objc_autoreleasePoolPop"))(pool);
    }
}

static void *worker(void *ctx) { objc_autoreleasePoolPush(); bench(ctx); return 0; }

static int launched(id self, SEL cmd, id application, id options) {
    CGRect bounds;
    ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&bounds, get(CLS("UIScreen"), "mainScreen"), S("bounds"));
    id window = ((id (*)(id, SEL, CGRect))objc_msgSend)(get(CLS("UIWindow"), "alloc"), S("initWithFrame:"), bounds);
    g_view = ((id (*)(id, SEL, CGRect))objc_msgSend)(get(CLS("GLBenchView"), "alloc"), S("initWithFrame:"), bounds);
    ((void (*)(id, SEL, float))objc_msgSend)(g_view, S("setContentScaleFactor:"), 2.f);
    ((void (*)(id, SEL, int))objc_msgSend)(get(g_view, "layer"), S("setOpaque:"), 1);
    get1(window, "addSubview:", g_view);
    get(window, "makeKeyAndVisible");
    id ctx = ((id (*)(id, SEL, int))objc_msgSend)(get(CLS("EAGLContext"), "alloc"), S("initWithAPI:"), 2);
    void *thread;
    ((int (*)(void **, void *, void *(*)(void *), void *))dlsym(sys, "pthread_create"))(&thread, 0, worker, ctx);
    return 1;
}

int main(int argc, char **argv) {
    objc_autoreleasePoolPush();
    void *uikit = dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", 2);
    void *runtime = dlopen("/usr/lib/libobjc.A.dylib", 2);
    gl = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", 2);
    sys = (void *)-2;   /* RTLD_DEFAULT */
#define L(ret, name, ...) *(void **)&name = dlsym(gl, #name);
    GLS(L)
    struct { u32 num, den; } tb;
    ((int (*)(void *))dlsym(sys, "mach_timebase_info"))(&tb);
    g_ns = (double)tb.num / tb.den;
    now_abs = dlsym(sys, "mach_absolute_time");
    Class (*pair)(Class, const char *, unsigned) = dlsym(runtime, "objc_allocateClassPair");
    int (*add)(Class, SEL, void *, const char *) = dlsym(runtime, "class_addMethod");
    void (*reg)(Class) = dlsym(runtime, "objc_registerClassPair");
    Class (*meta)(id) = dlsym(runtime, "object_getClass");
    int (*run)(int, char **, id, id) = dlsym(uikit, "UIApplicationMain");
    Class delegate = pair((Class)CLS("NSObject"), "TestDelegate", 0);
    add(delegate, S("application:didFinishLaunchingWithOptions:"), (void *)launched, "c@:@@");
    reg(delegate);
    Class view = pair((Class)CLS("UIView"), "GLBenchView", 0);
    add(meta((id)view), S("layerClass"), (void *)layer_class, "#@:");
    reg(view);
    return run(argc, argv, 0, str("TestDelegate"));
}

// libcorelaunch.so: what CoreService.java needs of libpurplish.so inside the :core process. It runs the package
// tool once for the boot's plan (purplish_tool_main), then the core (purplish_core_main), each on a thread of its
// own. The app's environment is set before either; the plan's is added before the core starts. The library is loaded
// for the plan already, so the few IOSUSER_* switches the core reads in static constructors do not see the plan's.
// The rest is JNI for the functions of plat/android/app.h. The library comes late, so what the UI says before it
// (window, active, battery, location) is kept here and handed over before purplish_core_main.
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "plat/android/app.h"

#define TAG "purplish"
#define CORE_STACK (8u << 20)
// Exit statuses of :core that are not the core's own (the activity words them).
#define EXIT_NO_LIBRARY 126
#define EXIT_NO_ENTRY 127

typedef int (*core_main_fn)(int argc, char **argv);   // native/plat/android/entry.h

typedef void (*network_changed_fn)(const char *dns);

// The library's purplish_core_network_changed, once it is loaded; a change reported before then waits here.
static pthread_mutex_t g_net_lock = PTHREAD_MUTEX_INITIALIZER;
static network_changed_fn g_net;
static char *g_net_dns;
static int g_net_waiting;

struct start {
    char *lib;
    int argc;
    char **argv;
    char *overlay, *package, *work;   // for purplish_app_before_boot; NULL: this boot has no overlay
};

// ---- app.h ----

#define APP_FUNCTIONS(X) \
    X(set_window) X(touches) X(button) X(motion) X(battery) X(location) X(location_clear) X(rotation) X(wanted) X(set_active) \
    X(in_call) X(set_option) X(trim_memory) X(status) X(before_boot) X(install_ipa) X(install_status) X(shut_down) \
    X(speech_wait) X(speech_pcm) X(speech_wanted) X(speech_heard)
#define DECLARE(name) __typeof__(&purplish_app_##name) name;
static struct { APP_FUNCTIONS(DECLARE) } g_app;   // written once, before g_loaded
#undef DECLARE
static atomic_bool g_loaded;

static pthread_mutex_t g_app_lock = PTHREAD_MUTEX_INITIALIZER;   // the kept values, until g_loaded
static struct {
    ANativeWindow *window;
    int active;   // -1: not said
    int has_battery, percent, charging, external;
    int location;   // 0: not said, 1: a place, 2: cleared
    double place[6];
    struct { char name[16], value[16]; } options[8];   // the latest of each name; name "": free
} g_kept = {.active = -1};

// The app.h functions, or NULL while the library is not loaded: then the lock is held, for the caller to keep the
// value and unlock.
typedef int (*files_fn)(const char *root, const char *overlay, int argc, const char *const *argv, const char *out,
                        bool live_only);   // native/kern/guest_files.h
static files_fn g_files;   // written once, before g_loaded

static int loaded_or_lock(void) {
    if (atomic_load(&g_loaded)) return 1;
    pthread_mutex_lock(&g_app_lock);
    if (!atomic_load(&g_loaded)) return 0;
    pthread_mutex_unlock(&g_app_lock);
    return 1;
}

static void load_app(void *h) {
    int missing = 0;
#define RESOLVE(name) \
    g_app.name = (__typeof__(g_app.name))dlsym(h, "purplish_app_" #name); \
    if (!g_app.name) missing++, fprintf(stderr, "launcher: no purplish_app_" #name "\n");
    APP_FUNCTIONS(RESOLVE)
#undef RESOLVE
    g_files = (files_fn)dlsym(h, "purplish_files");
    if (!g_files) fprintf(stderr, "launcher: no purplish_files\n");
    if (missing) return;   // not a core for this app: the UI's calls stay here
    pthread_mutex_lock(&g_app_lock);
    if (g_kept.active >= 0) g_app.set_active(g_kept.active);
    for (int i = 0; i < 8; i++)
        if (g_kept.options[i].name[0]) g_app.set_option(g_kept.options[i].name, g_kept.options[i].value);
    if (g_kept.window) {
        g_app.set_window(g_kept.window);
        ANativeWindow_release(g_kept.window);   // the core has its own reference
        g_kept.window = NULL;
    }
    if (g_kept.has_battery) g_app.battery(g_kept.percent, g_kept.charging, g_kept.external);
    const double *p = g_kept.place;
    if (g_kept.location == 1) g_app.location(p[0], p[1], p[2], p[3], p[4], p[5]);
    if (g_kept.location == 2) g_app.location_clear();
    atomic_store(&g_loaded, 1);
    pthread_mutex_unlock(&g_app_lock);
}

static void *core_thread(void *p) {
    struct start *s = p;
    // The mask came from a Java thread. SIGQUIT and SIGUSR1 stay blocked: the runtime waits for them
    // with sigwait, and one delivered to a core thread would take its default action.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGQUIT);
    sigaddset(&set, SIGUSR1);
    sigset_t old;
    pthread_sigmask(SIG_SETMASK, &set, &old);
    unsigned long long inherited = 0;
    for (int i = 1; i <= 64; i++)
        if (sigismember(&old, i) == 1) inherited |= 1ULL << (i - 1);
    fprintf(stderr, "launcher: pid %d, signal mask of the starting Java thread %016llx\n", (int)getpid(), inherited);
    pthread_setname_np(pthread_self(), "purplish-core");

    void *h = dlopen(s->lib, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char *e = dlerror();
        fprintf(stderr, "launcher: dlopen: %s\n", e);
        __android_log_print(ANDROID_LOG_ERROR, TAG, "the core library did not load (see core.log)");
        _exit(EXIT_NO_LIBRARY);
    }
    core_main_fn core = (core_main_fn)dlsym(h, "purplish_core_main");
    if (!core) {
        fprintf(stderr, "launcher: no purplish_core_main in %s\n", s->lib);
        _exit(EXIT_NO_ENTRY);
    }
    pthread_mutex_lock(&g_net_lock);
    g_net = (network_changed_fn)dlsym(h, "purplish_core_network_changed");   // the dummy may lack it
    if (g_net && g_net_waiting) g_net(g_net_dns);
    pthread_mutex_unlock(&g_net_lock);
    load_app(h);
    if (s->overlay && atomic_load(&g_loaded)) g_app.before_boot(s->overlay, s->package, s->work);
    const int rc = core(s->argc, s->argv);
    fprintf(stderr, "launcher: purplish_core_main returned %d\n", rc);
    __android_log_print(ANDROID_LOG_INFO, TAG, "purplish_core_main returned %d", rc);
    // The process is the core's: end it. _exit, not exit, with the Java runtime's threads still running.
    fflush(NULL);
    _exit(rc);
}

static char *dup_jstring(JNIEnv *env, jstring s) {
    const char *u = (*env)->GetStringUTFChars(env, s, NULL);
    if (!u) return NULL;
    char *d = strdup(u);
    (*env)->ReleaseStringUTFChars(env, s, u);
    return d;
}

// lib, argc and argv from Java; argv ends with NULL. 0, or ENOMEM.
static int dup_start(JNIEnv *env, jstring jlib, jobjectArray jargv, struct start *s) {
    s->lib = dup_jstring(env, jlib);
    s->argc = (*env)->GetArrayLength(env, jargv);
    s->argv = calloc((size_t)s->argc + 1, sizeof *s->argv);
    if (!s->lib || !s->argv) return ENOMEM;
    for (int i = 0; i < s->argc; i++) {
        jstring a = (*env)->GetObjectArrayElement(env, jargv, i);
        s->argv[i] = dup_jstring(env, a);
        (*env)->DeleteLocalRef(env, a);
        if (!s->argv[i]) return ENOMEM;
    }
    return 0;
}

// The core's thread and the plan's: 8 MB of stack. Returns 0 or an errno value.
static int start_thread(pthread_t *t, void *(*run)(void *), void *arg, int detached) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, CORE_STACK);
    pthread_attr_setdetachstate(&attr, detached ? PTHREAD_CREATE_DETACHED : PTHREAD_CREATE_JOINABLE);
    const int rc = pthread_create(t, &attr, run, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

// The app's working folder and log, before the plan and the core. Returns 0 or an errno value.
JNIEXPORT jint JNICALL Java_org_purplish_app_CoreService_nativeLog(JNIEnv *env, __attribute__((unused)) jclass cls,
                                                                   jstring jlog, jstring jdir) {
    char *log = dup_jstring(env, jlog), *dir = dup_jstring(env, jdir);
    if (!log || !dir) return ENOMEM;
    signal(SIGPIPE, SIG_IGN);
    if (chdir(dir)) return errno;   // an app starts in "/", which it cannot write
    const int fd = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return errno;
    fflush(NULL);
    if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0) return errno;
    if (fd > 2) close(fd);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    free(log);
    free(dir);
    return 0;
}

typedef int (*tool_main_fn)(int argc, char **argv);   // native/plat/android/tool_entry.cpp

static void *tool_thread(void *p) {
    struct start *s = p;
    void *h = dlopen(s->lib, RTLD_NOW | RTLD_LOCAL);
    tool_main_fn tool = h ? (tool_main_fn)dlsym(h, "purplish_tool_main") : NULL;
    if (!tool) {
        const char *e = dlerror();
        fprintf(stderr, "launcher: purplish_tool_main: %s\n", e ? e : "not there");
        return (void *)(intptr_t)(h ? EXIT_NO_ENTRY : EXIT_NO_LIBRARY);
    }
    const int rc = tool(s->argc, s->argv);
    fflush(NULL);
    return (void *)(intptr_t)rc;
}

// Runs the package tool (`purplish ... plan`) in this process and returns its exit code: with --hold-lock, the
// device's lock is this process's from before the package is read until the process ends.
JNIEXPORT jint JNICALL Java_org_purplish_app_CoreService_nativePlan(JNIEnv *env, __attribute__((unused)) jclass cls,
                                                                    jstring jlib, jobjectArray jargv) {
    struct start s;
    if (dup_start(env, jlib, jargv, &s)) return ENOMEM;
    pthread_t t;
    void *rc = (void *)(intptr_t)EXIT_NO_LIBRARY;
    if (!start_thread(&t, tool_thread, &s, 0)) pthread_join(t, &rc);
    for (int i = 0; i < s.argc; i++) free(s.argv[i]);
    free(s.argv);
    free(s.lib);
    return (jint)(intptr_t)rc;
}

// Returns 0, or an errno value when nothing was started. Once per process, after nativeLog.
JNIEXPORT jint JNICALL Java_org_purplish_app_CoreService_nativeStart(JNIEnv *env, __attribute__((unused)) jclass cls, jstring jlib,
                                                                     jobjectArray jargv, jstring joverlay,
                                                                     jstring jpackage, jstring jwork) {
    static int started;
    if (started) return EALREADY;

    static struct start s;
    if (dup_start(env, jlib, jargv, &s)) return ENOMEM;
    if (joverlay) {
        s.overlay = dup_jstring(env, joverlay);
        s.package = dup_jstring(env, jpackage);
        s.work = dup_jstring(env, jwork);
        if (!s.overlay || !s.package || !s.work) return ENOMEM;
    }
    pthread_t t;
    const int rc = start_thread(&t, core_thread, &s, 1);
    if (!rc) started = 1;
    return rc;
}

JNIEXPORT void JNICALL Java_org_purplish_app_CoreService_nativeNetworkChanged(JNIEnv *env,
                                                                              __attribute__((unused)) jclass cls,
                                                                              jstring jdns) {
    char *dns = jdns ? dup_jstring(env, jdns) : NULL;
    pthread_mutex_lock(&g_net_lock);
    if (g_net) g_net(dns);
    free(g_net_dns);
    g_net_dns = dns;
    g_net_waiting = 1;
    pthread_mutex_unlock(&g_net_lock);
}

// ---- the functions of app.h, for CoreService (ICore) and Sensors.java ----

#define JNI(ret, name, ...) \
    JNIEXPORT ret JNICALL Java_org_purplish_app_CoreService_##name(JNIEnv *env, __attribute__((unused)) jclass cls, \
                                                                  ##__VA_ARGS__)

// null takes the window away. With the library loaded, the core is done with the old one when this returns.
JNI(void, nativeSetSurface, jobject surface) {
    ANativeWindow *w = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (loaded_or_lock()) {
        g_app.set_window(w);
        if (w) ANativeWindow_release(w);
    } else {
        if (g_kept.window) ANativeWindow_release(g_kept.window);
        g_kept.window = w;   // keeps fromSurface's reference
        pthread_mutex_unlock(&g_app_lock);
    }
}

JNI(void, nativeTouches, jlongArray jids, jintArray jphases, jintArray jxy) {
    if (!atomic_load(&g_loaded) || !jids || !jphases || !jxy) return;
    PurplishTouch t[16];
    jlong ids[16];
    jint phases[16], xy[32];
    const jsize n = (*env)->GetArrayLength(env, jids);
    if (n < 1 || n > 16 || (*env)->GetArrayLength(env, jphases) != n || (*env)->GetArrayLength(env, jxy) != 2 * n)
        return;
    (*env)->GetLongArrayRegion(env, jids, 0, n, ids);
    (*env)->GetIntArrayRegion(env, jphases, 0, n, phases);
    (*env)->GetIntArrayRegion(env, jxy, 0, 2 * n, xy);
    for (int i = 0; i < n; i++)
        t[i] = (PurplishTouch){.id = (uint64_t)ids[i], .phase = phases[i], .x = xy[2 * i], .y = xy[2 * i + 1]};
    g_app.touches(t, n);
}

JNI(void, nativeButton, jint button, jboolean down) {
    (void)env;
    if (atomic_load(&g_loaded)) g_app.button(button, down);
}

JNI(void, nativeSetActive, jboolean active) {
    (void)env;
    if (loaded_or_lock()) {
        g_app.set_active(active);
    } else {
        g_kept.active = active;
        pthread_mutex_unlock(&g_app_lock);
    }
}

// No answer file when the core is not loaded yet. The words are plain ASCII (percent-encoded).
JNI(void, nativeFiles, jstring root, jstring overlay, jobjectArray words, jstring out) {
    if (!atomic_load(&g_loaded) || !g_files) return;
    struct start s;
    if (dup_start(env, root, words, &s)) return;
    char *over = dup_jstring(env, overlay), *to = dup_jstring(env, out);
    if (over && to) g_files(s.lib, over, s.argc, (const char *const *)s.argv, to, true);
    for (int i = 0; i < s.argc; i++) free(s.argv[i]);
    free(s.argv);
    free(s.lib);
    free(over);
    free(to);
}

JNI(void, nativeSetOption, jstring name, jstring value) {
    char n[16] = "", v[16] = "";
    if ((*env)->GetStringUTFLength(env, name) >= 16 || (*env)->GetStringUTFLength(env, value) >= 16) return;
    (*env)->GetStringUTFRegion(env, name, 0, (*env)->GetStringLength(env, name), n);
    (*env)->GetStringUTFRegion(env, value, 0, (*env)->GetStringLength(env, value), v);
    if (loaded_or_lock()) {
        g_app.set_option(n, v);
        return;
    }
    for (int i = 0; i < 8; i++) {
        if (g_kept.options[i].name[0] && strcmp(g_kept.options[i].name, n)) continue;
        strcpy(g_kept.options[i].name, n);
        strcpy(g_kept.options[i].value, v);
        break;
    }
    pthread_mutex_unlock(&g_app_lock);
}

// Only sent once the core is up: CoreService looks again four times a second.
JNI(void, nativeInCall, jboolean call) {
    (void)env;
    if (loaded_or_lock()) g_app.in_call(call);
    else pthread_mutex_unlock(&g_app_lock);
}

JNI(void, nativeTrimMemory, jint level) {
    (void)env;
    if (atomic_load(&g_loaded)) g_app.trim_memory(level);
}

JNI(void, nativeBattery, jint percent, jboolean charging, jboolean external) {
    (void)env;
    if (loaded_or_lock()) {
        g_app.battery(percent, charging, external);
    } else {
        g_kept.has_battery = 1;
        g_kept.percent = percent;
        g_kept.charging = charging;
        g_kept.external = external;
        pthread_mutex_unlock(&g_app_lock);
    }
}

// Text from the core as its UTF-8 bytes: NewStringUTF takes modified UTF-8 only, and an app's name may have any.
static jbyteArray bytes(JNIEnv *env, const char *text, size_t n) {
    jbyteArray out = (*env)->NewByteArray(env, (jsize)n);
    if (out) (*env)->SetByteArrayRegion(env, out, 0, (jsize)n, (const jbyte *)text);
    return out;
}

// One of app.h's "writes JSON, returns its length or what it needs" functions.
static jbyteArray json(JNIEnv *env, size_t (*say)(char *, size_t)) {
    char small[1024], *big = NULL, *at = small;
    size_t cap = sizeof small, n = say(small, sizeof small);
    for (int i = 0; i < 3 && n >= cap; i++) {
        cap = n + 256;
        char *more = realloc(big, cap);
        if (!more) break;
        at = big = more;
        n = say(big, cap);
    }
    jbyteArray out = n < cap ? bytes(env, at, n) : NULL;
    free(big);
    return out;
}

// Both null while the library is not loaded.
JNI(jbyteArray, nativeStatus) { return atomic_load(&g_loaded) ? json(env, g_app.status) : NULL; }
JNI(jbyteArray, nativeInstallStatus) { return atomic_load(&g_loaded) ? json(env, g_app.install_status) : NULL; }

// null: queued. Else why not. The path comes as UTF-8 too: it names a file.
JNI(jbyteArray, nativeInstallIpa, jbyteArray jpath) {
    char why[1024] = "iOS is still starting", path[1024];   // a reason names the app; one cut off stays harmless as bytes
    const jsize n = (*env)->GetArrayLength(env, jpath);
    if (atomic_load(&g_loaded) && n < (jsize)sizeof path) {
        (*env)->GetByteArrayRegion(env, jpath, 0, n, (jbyte *)path);
        path[n] = 0;
        if (g_app.install_ipa(path, why, sizeof why)) return NULL;
    }
    return bytes(env, why, strlen(why));
}

JNI(jint, nativeShutDown, jboolean force) {
    (void)env;
    return atomic_load(&g_loaded) ? g_app.shut_down(force) : 0;
}

// For Sensors.java. A null array: that sensor has no new value.
JNI(jint, nativeWanted) {
    (void)env;
    return atomic_load(&g_loaded) ? (jint)g_app.wanted() : 0;
}

static const float *three(JNIEnv *env, jfloatArray a, float *out) {
    if (!a || (*env)->GetArrayLength(env, a) != 3) return NULL;
    (*env)->GetFloatArrayRegion(env, a, 0, 3, out);
    return out;
}

JNI(void, nativeMotion, jfloatArray accel, jfloatArray gyro, jfloatArray mag) {
    if (!atomic_load(&g_loaded)) return;
    float a[3], g[3], m[3];
    g_app.motion(three(env, accel, a), three(env, gyro, g), three(env, mag, m));
}

JNI(void, nativeLocation, jdouble lat, jdouble lon, jdouble accuracy, jdouble alt, jdouble speed, jdouble course) {
    (void)env;
    if (loaded_or_lock()) {
        g_app.location(lat, lon, accuracy, alt, speed, course);
    } else {
        const double p[6] = {lat, lon, accuracy, alt, speed, course};
        memcpy(g_kept.place, p, sizeof p);
        g_kept.location = 1;
        pthread_mutex_unlock(&g_app_lock);
    }
}

JNI(void, nativeRotation, jint r) {
    if (atomic_load(&g_loaded)) g_app.rotation(r);
}

JNI(void, nativeLocationClear) {
    (void)env;
    if (loaded_or_lock()) {
        g_app.location_clear();
    } else {
        g_kept.location = 2;
        pthread_mutex_unlock(&g_app_lock);
    }
}

// Siri's speech (Speech.java). 0 while the library is not loaded: asked again.
JNI(jlong, nativeSpeechWait) {
    (void)env;
    return atomic_load(&g_loaded) ? (jlong)g_app.speech_wait() : 0;
}

JNI(jshortArray, nativeSpeechPcm, jlong id) {
    const size_t n = g_app.speech_pcm((uint64_t)id, NULL, 0);
    jshortArray a = (*env)->NewShortArray(env, (jsize)n);
    jshort *to = a && n ? (*env)->GetShortArrayElements(env, a, NULL) : NULL;
    if (!to) return a;
    g_app.speech_pcm((uint64_t)id, to, n);
    (*env)->ReleaseShortArrayElements(env, a, to, 0);
    return a;
}

JNI(jboolean, nativeSpeechWanted, jlong id) {
    (void)env;
    return g_app.speech_wanted((uint64_t)id);
}

// text: UTF-8, ending with 0
JNI(void, nativeSpeechHeard, jlong id, jbyteArray text, jstring error) {
    jbyte *t = (*env)->GetByteArrayElements(env, text, NULL);
    char *e = dup_jstring(env, error);
    if (t) g_app.speech_heard((uint64_t)id, (const char *)t, e);
    free(e);
    if (t) (*env)->ReleaseByteArrayElements(env, text, t, JNI_ABORT);
}

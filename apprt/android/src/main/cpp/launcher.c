// libcorelaunch.so: what CoreService.java needs of libpurplish.so inside the :core process. It runs the package
// tool once for the boot's plan (purplish_tool_main), then the core (purplish_core_main), each on a thread of its
// own. The app's environment is set before either; the plan's is added before the core starts. The library is loaded
// for the plan already, so the few IOSUSER_* switches the core reads in static constructors do not see the plan's.
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
};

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
        __android_log_print(ANDROID_LOG_ERROR, TAG, "dlopen: %s", e);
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
                                                                     jobjectArray jargv) {
    static int started;
    if (started) return EALREADY;

    static struct start s;
    if (dup_start(env, jlib, jargv, &s)) return ENOMEM;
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

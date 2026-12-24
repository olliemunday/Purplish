// libtoollaunch.so: runs libpurplish.so's purplish_tool_main() on a thread of its own, inside the :tool process
// (ToolService). Output goes to <log>; <log>.res gets "<exit status> <seconds> <peak MB>" when it returns.
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define TAG "purplish-tool"
typedef int (*tool_main_fn)(int argc, char **argv);   // native/plat/android/entry.h

static struct {
    char *lib, *res, **argv;
    int argc;
} job;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void *run(__attribute__((unused)) void *p) {
    const double t0 = now();
    void *h = dlopen(job.lib, RTLD_NOW | RTLD_LOCAL);
    tool_main_fn tool = h ? (tool_main_fn)dlsym(h, "purplish_tool_main") : NULL;
    int rc = 127;
    if (tool) rc = tool(job.argc, job.argv);
    else fprintf(stderr, "toollaunch: %s\n", dlerror());
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    FILE *f = fopen(job.res, "w");
    if (f) {
        fprintf(f, "%d %.1f %ld\n", rc, now() - t0, ru.ru_maxrss / 1024);
        fclose(f);
    }
    __android_log_print(ANDROID_LOG_INFO, TAG, "purplish_tool_main returned %d", rc);
    fflush(NULL);
    _exit(rc);   // once per process
}

// Returns 0, or an errno value when nothing was started.
JNIEXPORT jint JNICALL Java_org_purplish_app_ToolService_nativeRun(JNIEnv *env, __attribute__((unused)) jclass cls, jstring jlib,
                                                                   jobjectArray jargv, jstring jlog) {
    static int started;
    if (started) return EALREADY;
    const char *lib = (*env)->GetStringUTFChars(env, jlib, NULL), *log = (*env)->GetStringUTFChars(env, jlog, NULL);
    if (!lib || !log) return ENOMEM;
    job.lib = strdup(lib);
    job.argc = (*env)->GetArrayLength(env, jargv);
    job.argv = calloc((size_t)job.argc + 1, sizeof *job.argv);
    if (!job.lib || !job.argv || asprintf(&job.res, "%s.res", log) < 0) return ENOMEM;
    for (int i = 0; i < job.argc; i++) {
        jstring a = (*env)->GetObjectArrayElement(env, jargv, i);
        const char *u = (*env)->GetStringUTFChars(env, a, NULL);
        if (!u || !(job.argv[i] = strdup(u))) return ENOMEM;
        (*env)->ReleaseStringUTFChars(env, a, u);
        (*env)->DeleteLocalRef(env, a);
    }
    unlink(job.res);
    signal(SIGPIPE, SIG_IGN);
    const int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return errno;
    if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0) return errno;
    if (fd > 2) close(fd);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, run, NULL);
    pthread_attr_destroy(&attr);
    if (!rc) started = 1;
    return rc;
}

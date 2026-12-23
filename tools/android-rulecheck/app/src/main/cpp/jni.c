// UNBUILT: written without an Android NDK; never compiled.
#include <jni.h>

#include "rulecheck.h"

// rulecheck calls `out` on the calling thread only, so plain statics are enough.
static JNIEnv *g_env;
static jobject g_self;
static jmethodID g_on_line;

static void out(const char *line) {
    jstring s = (*g_env)->NewStringUTF(g_env, line);
    if (!s) {
        (*g_env)->ExceptionClear(g_env);
        return;
    }
    (*g_env)->CallVoidMethod(g_env, g_self, g_on_line, s);
    if ((*g_env)->ExceptionCheck(g_env)) (*g_env)->ExceptionClear(g_env);
    (*g_env)->DeleteLocalRef(g_env, s);
}

JNIEXPORT jint JNICALL Java_org_purplish_rulecheck_MainActivity_nativeRun(JNIEnv *env, jobject self, jstring jdir,
                                                                         jint threads) {
    const char *dir = (*env)->GetStringUTFChars(env, jdir, NULL);
    if (!dir) return -1;
    g_env = env;
    g_self = self;
    jclass cls = (*env)->GetObjectClass(env, self);
    g_on_line = (*env)->GetMethodID(env, cls, "onLine", "(Ljava/lang/String;)V");
    int fails = -1;
    if (g_on_line) {
        rulecheck_set_threads(threads);
        fails = rulecheck_run(dir, out);
    }
    (*env)->ReleaseStringUTFChars(env, jdir, dir);
    return fails;
}

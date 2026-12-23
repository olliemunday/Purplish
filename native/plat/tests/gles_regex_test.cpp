// The GRegex patterns gles/vendor uses, on GLSL that exercises them. The expected strings are what
// NSRegularExpression (the Apple build of mini-glib) gives; miniglib_regex.cpp must give the same.
// Prints one line per case; exit status = number of failures. Keep the patterns in step with
// gles/vendor/gles-host.c, gles-clip-distance.h and gles-framebuffer-fetch.h.
#include <cstdio>
#include <cstring>
#include <string>

#include "gles/compat/miniglib/glib.h"

namespace {

const char* kClipDecl =
    "(?m)^[ \\t]*(?:varying[ \\t]+)?(?:(?:lowp|mediump|highp)[ \\t]+)?float[ \\t]+gl_ClipDistance[ "
    "\\t]*\\[[^\\]]*\\][ \\t]*;[ \\t]*$";
const char* kClipExt = "(?m)^[ \\t]*#extension[ \\t]+GL_APPLE_clip_distance[^\\n]*";
const char* kFetchDecl =
    "(?m)^[ \\t]*(?:(?:lowp|mediump|highp)[ \\t]+)?vec4[ \\t]+gl_LastFragData[ \\t]*\\[[^\\]]+\\][ \\t]*;[ \\t]*$";
const char* kPrecision = "\\b(?:mediump|lowp)\\b";
const char* kWord = "\\bgl_ClipDistance\\b";

int fails, total;

std::string shown(const std::string& s) {
    std::string out;
    for (char c : s)
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    return out;
}

void check(const char* pattern, const std::string& in, const char* with, const std::string& want) {
    total++;
    GRegex* re = g_regex_new(pattern, 0, G_REGEX_MATCH_DEFAULT, nullptr);
    if (!re) {
        fails++;
        printf("FAIL %d: pattern refused\n", total);
        return;
    }
    gchar* got = g_regex_replace_literal(re, in.c_str(), -1, 0, with, G_REGEX_MATCH_DEFAULT, nullptr);
    bool ok = want == got;
    printf("%s %d: '%s' -> '%s'\n", ok ? "ok  " : "FAIL", total, shown(in).c_str(), shown(got).c_str());
    if (!ok) {
        fails++;
        printf("       want '%s'\n", shown(want).c_str());
    }
    g_free(got);
    g_regex_unref(re);
}

}  // namespace

int main() {
    check(kClipDecl, "varying highp float gl_ClipDistance[2];\nvoid main(){}\n", "", "\nvoid main(){}\n");
    check(kClipDecl, "a;\n  float gl_ClipDistance [ 1 ] ;  \nb;\n", "", "a;\n\nb;\n");
    check(kClipDecl, "float gl_ClipDistance[];\n", "", "\n");
    check(kClipDecl, "float gl_ClipDistance[1]; float x;\n", "", "float gl_ClipDistance[1]; float x;\n");
    check(kClipDecl, "x float gl_ClipDistance[1];", "", "x float gl_ClipDistance[1];");
    check(kClipDecl, "mediump float gl_ClipDistance[1];\r\nz", "", "\r\nz");
    check(kClipDecl, "lowp float gl_ClipDistance[\nN\n];", "", "");
    check(kClipExt, "#version 100\n  #extension GL_APPLE_clip_distance : enable\nvoid f();\n", "",
          "#version 100\n\nvoid f();\n");
    check(kClipExt, "x #extension GL_APPLE_clip_distance : enable", "", "x #extension GL_APPLE_clip_distance : enable");
    check(kFetchDecl, "lowp vec4 gl_LastFragData[1];\nvec4 gl_LastFragData[gl_MaxDrawBuffers] ;\nk", "", "\n\nk");
    check(kFetchDecl, "c = gl_LastFragData[0];\n", "", "c = gl_LastFragData[0];\n");
    check(kPrecision, "precision mediump float; lowp vec4 c; mediumpx xlowp lowp_ (lowp)", "highp",
          "precision highp float; highp vec4 c; mediumpx xlowp lowp_ (highp)");
    check(kPrecision, "mediump", "highp", "highp");
    check(kWord, "gl_ClipDistance[0] = d; my_gl_ClipDistance = gl_ClipDistances;", "q",
          "q[0] = d; my_gl_ClipDistance = gl_ClipDistances;");
    check("\\bGL_APPLE_clip_distance\\b", "#ifdef GL_APPLE_clip_distance\n", "Q", "#ifdef Q\n");
    check("\\bgl_MaxClipDistances\\b", "int n = gl_MaxClipDistances;", "8", "int n = 8;");

    // a long line must not cost stack
    std::string big = "#extension GL_APPLE_clip_distance " + std::string(2000000, 'a') + "\nz";
    total++;
    GRegex* re = g_regex_new(kClipExt, 0, G_REGEX_MATCH_DEFAULT, nullptr);
    gchar* got = g_regex_replace_literal(re, big.c_str(), -1, 0, "", G_REGEX_MATCH_DEFAULT, nullptr);
    bool ok = !strcmp(got, "\nz");
    printf("%s %d: 2 MB line\n", ok ? "ok  " : "FAIL", total);
    fails += !ok;
    g_free(got);
    g_regex_unref(re);

    printf("gles_regex_test: %d/%d passed\n", total - fails, total);
    return fails;
}

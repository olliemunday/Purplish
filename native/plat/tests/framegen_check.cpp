// host/framegen_gl.h against real frames: makes the picture between frames N and N+2 and compares it with N+1.
//   framegen_check <frames.raw> [first] [count] [--each] [--out <dir>] [--srgb]
// frames.raw: int32 width, height, count; then per frame int64 time and width x height x 4 bytes (B, G, R, x).
// Prints the mean PSNR of the made picture, of frame N shown again, and of a plain 50/50 mix.
#include <EGL/egl.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "host/framegen_gl.h"

using Picture = std::vector<uint8_t>;

static double psnr(const Picture& a, const Picture& b) {
    double sum = 0;
    for (size_t i = 0; i < a.size(); i++)
        if (i % 4 != 3) sum += (a[i] - b[i]) * (a[i] - b[i]);
    return sum ? 10 * log10(255.0 * 255 / (sum / (double)(a.size() / 4 * 3))) : 99;
}

int main(int argc, char** argv) {
    int first = 0, count = 1000, given = 0;
    const char *file = nullptr, *out = nullptr;
    GLint format = GL_RGBA;
    bool each = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--srgb")) format = GL_SRGB8_ALPHA8;
        else if (!strcmp(argv[i], "--each")) each = true;
        else if (!file) file = argv[i];
        else (given++ ? count : first) = atoi(argv[i]);
    }
    FILE* f = file ? fopen(file, "rb") : nullptr;
    int32_t head[3];
    if (!f || fread(head, 4, 3, f) != 3) return fprintf(stderr, "usage: framegen_check <frames.raw> [first] [count] [--out <dir>] [--srgb]\n"), 2;
    const int w = head[0], h = head[1];
    std::vector<Picture> frames((size_t)head[2], Picture((size_t)w * h * 4));
    for (Picture& p : frames)
        if (fseek(f, 8, SEEK_CUR) || fread(p.data(), 1, p.size(), f) != p.size()) return 2;
    fclose(f);

    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    const EGLint want[] = {EGL_RENDERABLE_TYPE, 0x40 /* ES3 */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    const EGLint size[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE}, es3[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig c;
    EGLint n = 0;
    if (!eglInitialize(d, nullptr, nullptr) || !eglChooseConfig(d, want, &c, 1, &n) || !n) return fprintf(stderr, "no EGL\n"), 2;
    EGLSurface s = eglCreatePbufferSurface(d, c, size);
    eglMakeCurrent(d, s, s, eglCreateContext(d, c, EGL_NO_CONTEXT, es3));
    printf("%s, %dx%d\n", glGetString(GL_RENDERER), w, h);

    std::vector<GLuint> tex(frames.size());
    glGenTextures((GLsizei)tex.size(), tex.data());
    for (size_t i = 0; i < tex.size(); i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, frames[i].data());
        for (GLenum k : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) glTexParameteri(GL_TEXTURE_2D, k, GL_LINEAR);
        for (GLenum k : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) glTexParameteri(GL_TEXTURE_2D, k, GL_CLAMP_TO_EDGE);
    }
    host::FramegenGl gen;
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    double made = 0, again = 0, mixed = 0, worst = 99, ms = 0;
    int shown = 0, better = 0;
    for (int i = first; i + 2 < (int)frames.size() && shown < count; i++, shown++) {
        glFinish();
        const auto t0 = std::chrono::steady_clock::now();
        const GLuint t = gen.between(tex[(size_t)i], (uint64_t)i + 1, tex[(size_t)i + 2], (uint64_t)i + 3, w, h, format);
        glFinish();
        if (!t) return fprintf(stderr, "no picture (GL 0x%x)\n", glGetError()), 1;
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        Picture got((size_t)w * h * 4), mix = got;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, got.data());
        const Picture &a = frames[(size_t)i], &b = frames[(size_t)i + 2], &real = frames[(size_t)i + 1];
        for (size_t k = 0; k < mix.size(); k++) mix[k] = (uint8_t)((a[k] + b[k] + 1) / 2);
        const double p = psnr(got, real), q = psnr(a, real), m = psnr(mix, real);
        made += p, again += q, mixed += m, worst = std::min(worst, p), better += p > std::max(q, m);
        if (each) printf("%d: made %.1f, again %.1f, 50/50 %.1f\n", i + 1, p, q, m);
        if (out) {
            char name[512];
            snprintf(name, sizeof name, "%s/made%03d.raw", out, i + 1);
            if (FILE* g = fopen(name, "wb")) fwrite(got.data(), 1, got.size(), g), fclose(g);
        }
    }
    if (GLenum e = glGetError()) printf("GL error 0x%x\n", e);
    printf("%d pictures: made %.2f dB (worst %.2f), frame again %.2f, 50/50 %.2f; made is the best in %d; %.2f ms each\n", shown,
           made / shown, worst, again / shown, mixed / shown, better, ms / shown);
}

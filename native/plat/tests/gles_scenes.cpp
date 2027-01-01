// Small GL scenes driven through gles::Host the way the guest's OpenGLES shim drives it, each written as the
// raw pixels the guest would see in its surface, so hosts can be compared pixel for pixel:
//
//   gles_scenes <outdir>                 render every scene to <outdir>/<name>.pix
//   gles_scenes --compare <dirA> <dirB>  per scene: largest channel difference, and how many pixels differ
//
// Dithering is off in every scene: macOS dithers into RGB565 and Mesa does not, a step of one in 5 or 6 bits
// that would hide everything else.
//
// "Inside" leaves out pixels on an edge of A's image (a 3x3 neighbourhood with a step over 8), where two
// rasterisers may rightly disagree. Exit status: GL errors and refused calls when rendering.
//
// Built by the main build (gles_scenes.cmake), or by hand against libios_user_gles.a with
// -Inative/gles -Inative/gles/vendor.
#include <cstdio>
#ifdef PURPLISH_NO_GLES
int main() {
    puts("gles_scenes: built without the GL host (IOS_USER_GLES=OFF); nothing to draw");
    return 0;
}
#else
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#include "gles_host.h"
#define OUT_OF_TREE_BUILD 1             // the wire only, none of the host declarations
#include "hw/arm/guest-services/gles.h"  // GLES_ID_*, GLES_OP_*, surface FourCCs

namespace {

// ---- fake guest memory: guest VA == offset into one host buffer ----
constexpr uint32_t kMemSize = 32u << 20;
std::vector<uint8_t> g_mem;
uint32_t g_brk = 0x10000;

int mem_rw(void*, uint32_t va, void* buf, size_t len, bool write) {
    if ((uint64_t)va + len > kMemSize || va < 0x1000) return -1;
    if (write) memcpy(&g_mem[va], buf, len);
    else memcpy(buf, &g_mem[va], len);
    return 0;
}
void* mem_translate(void*, uint32_t va, bool) { return va >= 0x1000 && va < kMemSize ? &g_mem[va] : nullptr; }

uint32_t galloc(uint32_t n, uint32_t align = 16) {
    g_brk = (g_brk + align - 1) & ~(align - 1);
    uint32_t a = g_brk;
    g_brk += n;
    if (g_brk > kMemSize) {
        fprintf(stderr, "guest heap full\n");
        exit(2);
    }
    return a;
}
uint32_t gdata(const void* p, size_t n) {
    uint32_t a = galloc((uint32_t)n);
    memcpy(&g_mem[a], p, n);
    return a;
}
template <class T, size_t N> uint32_t garr(const T (&v)[N]) { return gdata(v, sizeof v); }
uint32_t gstr(const char* s) { return gdata(s, strlen(s) + 1); }
uint32_t rd32(uint32_t a) {
    uint32_t v;
    memcpy(&v, &g_mem[a], 4);
    return v;
}
uint32_t F(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

gles::Host* g_host;
gles::GuestMemory g_gm{nullptr, mem_rw, mem_translate};
uint32_t g_call, g_spill, g_ctx;
int g_errors;

int64_t qc(uint32_t slot, uint32_t ctx, std::initializer_list<uint32_t> a) {
    uint32_t w[8] = {slot, ctx, (uint32_t)a.size(), 0, 0, 0, 0, 0};
    if (a.size() <= 4) {
        uint32_t i = 0;
        for (uint32_t v : a) w[4 + i++] = v;
    } else {
        memcpy(&g_mem[g_spill], a.begin(), a.size() * 4);
        w[3] = g_spill;
    }
    uint32_t number = gles::kCallGles;
    memcpy(&g_mem[g_call], &number, 4);
    memcpy(&g_mem[g_call + 4], w, 32);
    if (!g_host->handle_call(g_gm, g_call)) g_errors++;
    int64_t r;
    memcpy(&r, &g_mem[g_call + 36], 8);
    return r;
}
int64_t gl(uint32_t id, std::initializer_list<uint32_t> a) { return qc(id, g_ctx, a); }

// ---- GL enums ----
enum : uint32_t {
    TEXTURE_2D = 0x0DE1, FRAMEBUFFER = 0x8D40, COLOR_ATTACHMENT0 = 0x8CE0, FRAMEBUFFER_COMPLETE = 0x8CD5,
    COLOR_BUFFER_BIT = 0x4000, TRIANGLES = 4, TRIANGLE_STRIP = 5, FLOAT = 0x1406, UBYTE = 0x1401,
    VERTEX_SHADER = 0x8B31, FRAGMENT_SHADER = 0x8B30, COMPILE_STATUS = 0x8B81, LINK_STATUS = 0x8B82,
    TEX_MIN = 0x2801, TEX_MAG = 0x2800, TEX_WRAP_S = 0x2802, TEX_WRAP_T = 0x2803, CLAMP = 0x812F,
    NEAREST = 0x2600, LINEAR = 0x2601, NEAREST_MIP_NEAREST = 0x2700, TEXTURE0 = 0x84C0, BLEND = 0x0BE2,
    SCISSOR = 0x0C11, DITHER = 0x0BD0, RGBA = 0x1908, BGRA = 0x80E1, UNPACK_ALIGNMENT = 0x0CF5,
    ONE = 1, SRC_ALPHA = 0x0302, ONE_MINUS_SRC_ALPHA = 0x0303, ONE_MINUS_DST_ALPHA = 0x0305,
    // ES 1.1
    MODELVIEW = 0x1700, PROJECTION = 0x1701, VERTEX_ARRAY = 0x8074, NORMAL_ARRAY = 0x8075, COLOR_ARRAY = 0x8076,
    TEXCOORD_ARRAY = 0x8078, TEXTURE_ENV = 0x2300, TEXTURE_ENV_MODE = 0x2200, TEXTURE_ENV_COLOR = 0x2201,
    MODULATE = 0x2100, DECAL = 0x2101, ADD = 0x0104, FOG = 0x0B60, FOG_START = 0x0B63, FOG_END = 0x0B64,
    FOG_MODE = 0x0B65, FOG_COLOR = 0x0B66, LIGHTING = 0x0B50, LIGHT0 = 0x4000, POSITION = 0x1203,
    DIFFUSE = 0x1201, AMBIENT = 0x1200, ALPHA_TEST = 0x0BC0, GREATER = 0x0204,
};

// ---- surfaces and output ----
struct Surf {
    uint32_t va, w, h, bpp, fmt;
};
Surf surface(uint32_t w, uint32_t h, uint32_t fmt = GLES_SURFACE_BGRA32) {
    uint32_t bpp = fmt == GLES_SURFACE_RGB565 ? 2 : 4;
    Surf s{galloc(w * h * bpp, 4096), w, h, bpp, fmt};
    memset(&g_mem[s.va], 0x55, w * h * bpp);
    return s;
}

std::string g_outdir;
void snapshot(const char* name, const Surf& s) {
    std::string path = g_outdir + "/" + name + ".pix";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        perror(path.c_str());
        exit(2);
    }
    fprintf(f, "PIX %u %u %u\n", s.w, s.h, s.bpp);
    fwrite(&g_mem[s.va], 1, (size_t)s.w * s.h * s.bpp, f);
    fclose(f);
}
void no_gl_error(const char* what) {
    int64_t e = gl(GLES_ID_glGetError, {});
    if (e) {
        printf("GL error 0x%llx in %s\n", (long long)e, what);
        g_errors++;
    }
}

uint32_t gen(uint32_t id) {
    uint32_t p = galloc(4);
    gl(id, {1, p});
    return rd32(p);
}
void filter(uint32_t f, uint32_t min = 0) {
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MIN, min ? min : f});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MAG, f});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_WRAP_S, CLAMP});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_WRAP_T, CLAMP});
}
uint32_t texture(uint32_t f = NEAREST) {
    uint32_t t = gen(GLES_ID_glGenTextures);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    filter(f);
    return t;
}
uint32_t g_surface_id = 100;
void bind_surface(const Surf& s) {
    if (gl(GLES_OP_BIND_SURFACE, {TEXTURE_2D, s.va, s.w * s.bpp, s.w, s.h, s.fmt, 0, 0, g_surface_id++}) != 0) {
        printf("BIND_SURFACE %ux%u 0x%x refused\n", s.w, s.h, s.fmt);
        g_errors++;
    }
}
// An FBO on a texture backed by the surface: glFinish writes the frame back into guest memory.
void render_to(const Surf& s) {
    texture();
    bind_surface(s);
    uint32_t p = galloc(4);
    gl(GLES_ID_glGetIntegerv, {0x8069 /* TEXTURE_BINDING_2D */, p});
    uint32_t t = rd32(p);
    uint32_t fbo = gen(GLES_ID_glGenFramebuffers);
    gl(GLES_ID_glBindFramebuffer, {FRAMEBUFFER, fbo});
    gl(GLES_ID_glFramebufferTexture2D, {FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, t, 0});
    if (gl(GLES_ID_glCheckFramebufferStatus, {FRAMEBUFFER}) != FRAMEBUFFER_COMPLETE) {
        printf("FBO on a %ux%u surface incomplete\n", s.w, s.h);
        g_errors++;
    }
    gl(GLES_ID_glViewport, {0, 0, s.w, s.h});
}
void clear(float r, float g, float b, float a) {
    gl(GLES_ID_glClearColor, {F(r), F(g), F(b), F(a)});
    gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
}

// ---- texel patterns ----
// Colour gradient, a checker in blue, alpha falling to the right.
std::vector<uint8_t> pattern(uint32_t w, uint32_t h, bool bgra, unsigned seed = 0) {
    std::vector<uint8_t> v((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = (uint8_t)(x * 255 / (w - 1)), g = (uint8_t)(y * 255 / (h - 1));
            uint8_t b = (uint8_t)((((x / 4) ^ (y / 4) ^ seed) & 1) ? 220 : 30 + seed * 40);
            uint8_t a = (uint8_t)(255 - x * 160 / (w - 1));
            uint8_t* p = &v[((size_t)y * w + x) * 4];
            p[0] = bgra ? b : r;
            p[1] = g;
            p[2] = bgra ? r : b;
            p[3] = a;
        }
    return v;
}

// ---- ES 2.0 drawing ----
struct Prog {
    uint32_t prog;
    int32_t tint, use_tex;
};
uint32_t shader(uint32_t type, const char* src) {
    uint32_t sh = (uint32_t)gl(GLES_ID_glCreateShader, {type});
    uint32_t text = gstr(src);
    uint32_t strs = gdata(&text, 4);
    gl(GLES_ID_glShaderSource, {sh, 1, strs, 0});
    gl(GLES_ID_glCompileShader, {sh});
    uint32_t st = galloc(4);
    gl(GLES_ID_glGetShaderiv, {sh, COMPILE_STATUS, st});
    if (rd32(st) != 1) {
        uint32_t log = galloc(1024);
        gl(GLES_ID_glGetShaderInfoLog, {sh, 1024, 0, log});
        printf("compile failed: %s\n", (char*)&g_mem[log]);
        g_errors++;
    }
    return sh;
}
Prog program() {
    uint32_t vs = shader(VERTEX_SHADER,
        "attribute vec2 a_pos;\nattribute vec2 a_uv;\nvarying mediump vec2 v_uv;\n"
        "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n");
    uint32_t fs = shader(FRAGMENT_SHADER,
        "precision mediump float;\nvarying mediump vec2 v_uv;\nuniform sampler2D u_tex;\nuniform lowp vec4 u_tint;\n"
        "uniform lowp float u_use_tex;\n"
        "void main() { gl_FragColor = mix(vec4(1.0), texture2D(u_tex, v_uv), u_use_tex) * u_tint; }\n");
    Prog p;
    p.prog = (uint32_t)gl(GLES_ID_glCreateProgram, {});
    gl(GLES_ID_glAttachShader, {p.prog, vs});
    gl(GLES_ID_glAttachShader, {p.prog, fs});
    gl(GLES_ID_glBindAttribLocation, {p.prog, 0, gstr("a_pos")});
    gl(GLES_ID_glBindAttribLocation, {p.prog, 1, gstr("a_uv")});
    gl(GLES_ID_glLinkProgram, {p.prog});
    uint32_t st = galloc(4);
    gl(GLES_ID_glGetProgramiv, {p.prog, LINK_STATUS, st});
    if (rd32(st) != 1) {
        printf("program does not link\n");
        g_errors++;
    }
    p.tint = (int32_t)gl(GLES_ID_glGetUniformLocation, {p.prog, gstr("u_tint")});
    p.use_tex = (int32_t)gl(GLES_ID_glGetUniformLocation, {p.prog, gstr("u_use_tex")});
    return p;
}
void use(const Prog& p, bool textured, float r = 1, float g = 1, float b = 1, float a = 1) {
    gl(GLES_ID_glUseProgram, {p.prog});
    gl(GLES_ID_glUniform4f, {(uint32_t)p.tint, F(r), F(g), F(b), F(a)});
    gl(GLES_ID_glUniform1f, {(uint32_t)p.use_tex, F(textured ? 1.0f : 0.0f)});
}
// A w x h rectangle (clip space) around (cx, cy), turned by angle; uv 0..1.
void quad(float cx, float cy, float w, float h, float angle = 0) {
    float c = cosf(angle), s = sinf(angle);
    float v[16];
    for (int i = 0; i < 4; i++) {
        float u = (float)(i & 1), t = (float)(i >> 1), x = (u - 0.5f) * w, y = (t - 0.5f) * h;
        float* d = v + i * 4;
        d[0] = cx + x * c - y * s;
        d[1] = cy + x * s + y * c;
        d[2] = u;
        d[3] = t;
    }
    uint32_t a = gdata(v, sizeof v);
    gl(GLES_ID_glEnableVertexAttribArray, {0});
    gl(GLES_ID_glEnableVertexAttribArray, {1});
    gl(GLES_ID_glVertexAttribPointer, {0, 2, FLOAT, 0, 16, a});
    gl(GLES_ID_glVertexAttribPointer, {1, 2, FLOAT, 0, 16, a + 8});
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
}
void finish() { gl(GLES_ID_glFinish, {}); }

// ---- scenes (ES 2.0) ----
void scene_clear() {
    Surf out = surface(64, 64);
    render_to(out);
    clear(0.25f, 0.5f, 0.75f, 0.6f);
    gl(GLES_ID_glEnable, {SCISSOR});
    gl(GLES_ID_glScissor, {4, 8, 20, 12});
    clear(1.0f, 0.2f, 0.1f, 1.0f);
    gl(GLES_ID_glDisable, {SCISSOR});
    finish();
    snapshot("clear", out);
    no_gl_error("clear");
}

void scene_quads(const Prog& p) {
    Surf src = surface(32, 32);
    auto texels = pattern(32, 32, true);
    memcpy(&g_mem[src.va], texels.data(), texels.size());
    uint32_t t = texture(LINEAR);
    bind_surface(src);
    Surf out = surface(200, 200);
    render_to(out);
    clear(0, 0, 0, 1);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    use(p, true);
    quad(-0.5f, 0.5f, 0.83f, 0.83f);
    quad(0.45f, 0.45f, 0.9f, 0.6f, 0.3f);
    quad(0.0f, -0.45f, 1.7f, 0.77f, -0.11f);
    finish();
    snapshot("textured_quads", out);
    no_gl_error("textured_quads");
}

// BGRA uploads: whole image, BGRA and RGBA sub-images of the same texture, an odd width.
void scene_upload(const Prog& p) {
    uint32_t t = texture(NEAREST);
    auto whole = pattern(31, 17, true);
    gl(GLES_ID_glPixelStorei, {UNPACK_ALIGNMENT, 4});
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, RGBA, 31, 17, 0, BGRA, UBYTE, gdata(whole.data(), whole.size())});
    auto part = pattern(7, 5, true, 1);
    gl(GLES_ID_glTexSubImage2D, {TEXTURE_2D, 0, 3, 2, 7, 5, BGRA, UBYTE, gdata(part.data(), part.size())});
    auto rgba = pattern(9, 6, false, 2);
    gl(GLES_ID_glTexSubImage2D, {TEXTURE_2D, 0, 19, 9, 9, 6, RGBA, UBYTE, gdata(rgba.data(), rgba.size())});
    uint32_t t2 = texture(NEAREST);
    auto other = pattern(8, 8, true, 3);
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, BGRA, 8, 8, 0, BGRA, UBYTE, gdata(other.data(), other.size())});
    Surf out = surface(31 * 4, 17 * 4);
    render_to(out);
    clear(0, 0, 0, 0);
    use(p, true);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    quad(0, 0, 2, 2);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t2});
    quad(0.5f, -0.5f, 16.0f * 2 / (31 * 4), 16.0f * 2 / (17 * 4));
    finish();
    snapshot("bgra_upload", out);
    no_gl_error("bgra_upload");
}

void scene_rgb565(const Prog& p) {
    // a BGRA surface sampled into an RGB565 one
    Surf src = surface(32, 32);
    auto texels = pattern(32, 32, true);
    memcpy(&g_mem[src.va], texels.data(), texels.size());
    uint32_t t = texture(NEAREST);
    bind_surface(src);
    Surf out = surface(96, 96, GLES_SURFACE_RGB565);
    render_to(out);
    clear(0.1f, 0.6f, 0.3f, 1);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    use(p, true);
    quad(0, 0, 1.5f, 1.5f);
    finish();
    snapshot("rgb565_target", out);
    no_gl_error("rgb565_target");
    // and an RGB565 surface sampled into a BGRA one
    Surf src565 = surface(32, 32, GLES_SURFACE_RGB565);
    for (uint32_t i = 0; i < 32 * 32; i++) {
        uint16_t v = (uint16_t)((i % 32) << 11 | (i / 32 * 2) << 5 | ((i * 7) % 32));
        memcpy(&g_mem[src565.va + i * 2], &v, 2);
    }
    uint32_t t565 = texture(LINEAR);
    bind_surface(src565);
    Surf out2 = surface(150, 150);
    render_to(out2);
    clear(0, 0, 0, 1);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t565});
    use(p, true);
    quad(0, 0, 1.8f, 1.8f, 0.2f);
    finish();
    snapshot("rgb565_source", out2);
    no_gl_error("rgb565_source");
}

void scene_blend(const Prog& p) {
    Surf out = surface(128, 128);
    render_to(out);
    uint32_t t = texture(LINEAR);
    auto texels = pattern(32, 32, false);
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, RGBA, 32, 32, 0, RGBA, UBYTE, gdata(texels.data(), texels.size())});
    clear(0.2f, 0.3f, 0.4f, 0.5f);
    gl(GLES_ID_glEnable, {BLEND});
    gl(GLES_ID_glBlendFunc, {SRC_ALPHA, ONE_MINUS_SRC_ALPHA});
    use(p, false, 1, 0, 0, 0.5f);
    quad(-0.3f, 0.3f, 1.0f, 1.0f);
    use(p, true);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    quad(0.2f, 0.1f, 1.2f, 1.2f);
    gl(GLES_ID_glBlendFunc, {ONE, ONE_MINUS_SRC_ALPHA});   // premultiplied
    use(p, false, 0, 0.4f, 0.1f, 0.4f);
    quad(0.3f, -0.4f, 1.1f, 0.9f);
    gl(GLES_ID_glBlendFunc, {ONE_MINUS_DST_ALPHA, ONE});
    use(p, false, 0.3f, 0.3f, 0.9f, 0.7f);
    quad(-0.4f, -0.4f, 0.8f, 0.8f, 0.5f);
    gl(GLES_ID_glDisable, {BLEND});
    finish();
    snapshot("blend_alpha", out);
    no_gl_error("blend_alpha");
}

// The EAGL drawable presented into a surface: rows come out top first, as CoreAnimation reads them.
void scene_drawable(const Prog& p, const char* name, uint32_t storage, uint32_t fmt) {
    const uint32_t W = 128, H = 96;
    if (gl(GLES_OP_DRAWABLE_STORAGE, {W, H, storage}) < 0) g_errors++;
    gl(GLES_ID_glBindFramebuffer, {FRAMEBUFFER, 0});
    gl(GLES_ID_glViewport, {0, 0, W, H});
    clear(1.0f, 0.5f, 0.0f, 1.0f);
    use(p, false, 0.1f, 0.2f, 0.9f, 1);
    quad(-0.55f, 0.55f, 0.7f, 0.5f);      // top left only: shows a flip
    use(p, false, 0.0f, 0.8f, 0.3f, 1);
    quad(0.4f, -0.3f, 0.6f, 0.6f, 0.4f);
    Surf out = surface(W, H, fmt);
    if (gl(GLES_OP_PRESENT_SURFACE, {out.va, W * out.bpp, W, H, fmt}) != 0) {
        printf("PRESENT_SURFACE refused (%s)\n", name);
        g_errors++;
    }
    snapshot(name, out);
    no_gl_error(name);
}

// Two contexts of one sharegroup on two threads, and one context moving between threads.
void scene_shared(uint32_t group) {
    uint32_t a = g_ctx;
    int64_t rb = qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    uint32_t b = (uint32_t)rb;
    if (rb <= 0) {
        printf("second context refused\n");
        g_errors++;
        return;
    }
    Surf out = surface(96, 64), out2 = surface(96, 64), out3 = surface(96, 64);
    uint32_t t = texture(NEAREST);
    auto red = pattern(16, 16, false, 1);
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, RGBA, 16, 16, 0, RGBA, UBYTE, gdata(red.data(), red.size())});
    gl(GLES_ID_glFlush, {});
    Prog pb{};
    std::thread([&] {       // context B, on its own thread, samples what A made
        g_ctx = b;
        gl(GLES_ID_glDisable, {DITHER});
        pb = program();
        render_to(out);
        clear(0, 0, 0, 1);
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
        use(pb, true);
        quad(0, 0, 1.47f, 1.43f);   // no texel centre falls on a pixel centre
        finish();
        no_gl_error("shared B");
    }).join();
    snapshot("shared_texture", out);
    g_ctx = a;              // A changes the texture; B sees it after binding it again
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    auto green = pattern(8, 8, false, 2);
    gl(GLES_ID_glTexSubImage2D, {TEXTURE_2D, 0, 4, 4, 8, 8, RGBA, UBYTE, gdata(green.data(), green.size())});
    gl(GLES_ID_glFlush, {});
    std::thread([&] {
        g_ctx = b;
        render_to(out2);
        clear(0, 0, 0, 1);
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, 0});
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
        use(pb, true);
        quad(0, 0, 1.47f, 1.43f);
        finish();
        no_gl_error("shared B again");
    }).join();
    snapshot("shared_texture_updated", out2);
    std::thread([&] {       // context A itself, moved to another thread
        g_ctx = a;
        Prog pa = program();
        render_to(out3);
        clear(0.3f, 0, 0.3f, 1);
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
        use(pa, true);
        quad(0, 0, 1.0f, 1.0f, 0.7f);
        finish();
        no_gl_error("moved context");
    }).join();
    snapshot("context_moved", out3);
    g_ctx = a;
    qc(GLES_OP_DELETE_CONTEXT, b, {});
}

void scene_pvrtc(const Prog& p) {
    struct Fmt {
        const char* name;
        uint32_t format, bpp;
    } const fmts[] = {{"pvrtc_rgb4", 0x8C00, 4}, {"pvrtc_rgb2", 0x8C01, 2},
                      {"pvrtc_rgba4", 0x8C02, 4}, {"pvrtc_rgba2", 0x8C03, 2}};
    uint32_t seed = 12345;
    for (const Fmt& f : fmts) {
        const uint32_t S = 64;
        uint32_t t = texture(NEAREST);
        std::vector<uint8_t> first;
        for (uint32_t level = 0, s = S; s; level++, s /= 2) {
            uint32_t side = std::max(s, f.bpp == 4 ? 8u : 16u), tall = std::max(s, 8u);
            uint32_t n = side * tall * f.bpp / 8;
            std::vector<uint8_t> blocks(n);
            for (uint8_t& b : blocks) {
                seed = seed * 1103515245u + 12345u;
                b = (uint8_t)(seed >> 16);
            }
            gl(GLES_ID_glCompressedTexImage2D, {TEXTURE_2D, level, f.format, s, s, 0, n, gdata(blocks.data(), n)});
        }
        Surf out = surface(S, S);
        render_to(out);
        clear(0.5f, 0.5f, 0.5f, 1);
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
        use(p, true);
        quad(0, 0, 2, 2);
        finish();
        snapshot(f.name, out);
        Surf small = surface(16, 16);      // a mip level
        render_to(small);
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
        filter(NEAREST, NEAREST_MIP_NEAREST);
        use(p, true);
        quad(0, 0, 2, 2);
        finish();
        snapshot((std::string(f.name) + "_mip").c_str(), small);
        no_gl_error(f.name);
    }
}

// ---- ES 1.1 fixed function ----
void matrix(uint32_t mode) {
    gl(GLES_ID_glMatrixMode, {mode});
    gl(GLES_ID_glLoadIdentity, {});
}
void es1_square(float x, float y, float size, const uint8_t* colors4 = nullptr, bool textured = false) {
    float v[8] = {x, y, x + size, y, x, y + size, x + size, y + size};
    static const float uv[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    gl(GLES_ID_glEnableClientState, {VERTEX_ARRAY});
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, gdata(v, sizeof v)});
    if (colors4) {
        gl(GLES_ID_glEnableClientState, {COLOR_ARRAY});
        gl(GLES_ID_glColorPointer, {4, UBYTE, 0, gdata(colors4, 16)});
    } else {
        gl(GLES_ID_glDisableClientState, {COLOR_ARRAY});
    }
    if (textured) {
        gl(GLES_ID_glEnableClientState, {TEXCOORD_ARRAY});
        gl(GLES_ID_glTexCoordPointer, {2, FLOAT, 0, garr(uv)});
    } else {
        gl(GLES_ID_glDisableClientState, {TEXCOORD_ARRAY});
    }
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
}

void scenes_es1() {
    Surf out = surface(128, 128);
    render_to(out);
    matrix(PROJECTION);
    gl(GLES_ID_glOrthof, {F(0), F(128), F(0), F(128), F(-10), F(10)});
    matrix(MODELVIEW);
    clear(0.1f, 0.1f, 0.2f, 1);
    static const uint8_t corners[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255};
    es1_square(4, 4, 50, corners);                        // smooth colour array
    gl(GLES_ID_glColor4f, {F(0.2f), F(0.9f), F(0.8f), F(1)});
    gl(GLES_ID_glPushMatrix, {});
    gl(GLES_ID_glTranslatef, {F(92), F(36), F(0)});
    gl(GLES_ID_glRotatef, {F(27), F(0), F(0), F(1)});
    es1_square(-20, -20, 40);                             // matrices and the current colour
    gl(GLES_ID_glPopMatrix, {});
    uint32_t t = texture(NEAREST);
    auto texels = pattern(16, 16, true);
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, RGBA, 16, 16, 0, BGRA, UBYTE, gdata(texels.data(), texels.size())});
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    gl(GLES_ID_glTexEnvi, {TEXTURE_ENV, TEXTURE_ENV_MODE, MODULATE});
    gl(GLES_ID_glColor4f, {F(1), F(0.6f), F(0.6f), F(1)});
    es1_square(4, 68, 48, nullptr, true);
    gl(GLES_ID_glTexEnvi, {TEXTURE_ENV, TEXTURE_ENV_MODE, DECAL});
    es1_square(64, 68, 48, nullptr, true);
    gl(GLES_ID_glTexEnvi, {TEXTURE_ENV, TEXTURE_ENV_MODE, MODULATE});
    gl(GLES_ID_glColor4f, {F(1), F(1), F(1), F(1)});
    gl(GLES_ID_glEnable, {ALPHA_TEST});
    gl(GLES_ID_glAlphaFunc, {GREATER, F(0.65f)});
    es1_square(80, 4, 32, nullptr, true);
    gl(GLES_ID_glDisable, {ALPHA_TEST});
    finish();
    snapshot("es1_basic", out);
    no_gl_error("es1_basic");

    Surf out2 = surface(128, 128);
    render_to(out2);
    clear(0, 0, 0, 1);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    float fog[4] = {0.8f, 0.8f, 0.9f, 1};
    gl(GLES_ID_glEnable, {FOG});
    gl(GLES_ID_glFogf, {FOG_MODE, F((float)LINEAR)});
    gl(GLES_ID_glFogf, {FOG_START, F(0)});
    gl(GLES_ID_glFogf, {FOG_END, F(10)});
    gl(GLES_ID_glFogfv, {FOG_COLOR, garr(fog)});
    for (int i = 0; i < 4; i++) {                          // further away, more fog
        gl(GLES_ID_glPushMatrix, {});
        gl(GLES_ID_glTranslatef, {F(0), F(0), F(-2.5f * i)});
        gl(GLES_ID_glColor4f, {F(0.9f), F(0.2f), F(0.1f), F(1)});
        es1_square(4 + 31.0f * i, 90, 28);
        gl(GLES_ID_glPopMatrix, {});
    }
    gl(GLES_ID_glDisable, {FOG});
    float pos[4] = {0.3f, 0.5f, 1.0f, 0}, diffuse[4] = {0.9f, 0.8f, 0.4f, 1}, ambient[4] = {0.15f, 0.15f, 0.2f, 1};
    gl(GLES_ID_glEnable, {LIGHTING});
    gl(GLES_ID_glEnable, {LIGHT0});
    gl(GLES_ID_glLightfv, {LIGHT0, POSITION, garr(pos)});
    gl(GLES_ID_glLightfv, {LIGHT0, DIFFUSE, garr(diffuse)});
    gl(GLES_ID_glLightfv, {LIGHT0, AMBIENT, garr(ambient)});
    gl(GLES_ID_glNormal3f, {F(0), F(0), F(1)});
    es1_square(10, 20, 50);
    gl(GLES_ID_glPushMatrix, {});
    gl(GLES_ID_glTranslatef, {F(96), F(44), F(0)});
    gl(GLES_ID_glRotatef, {F(55), F(0), F(1), F(0)});      // the normal turns away from the light
    es1_square(-22, -22, 44);
    gl(GLES_ID_glPopMatrix, {});
    gl(GLES_ID_glDisable, {LIGHTING});
    finish();
    snapshot("es1_fog_light", out2);
    no_gl_error("es1_fog_light");
}

// ---- ES 1.1, what es1_basic and es1_fog_light miss ----
// The expected pictures are the Mac's: its host runs the same calls on the desktop GL's own fixed function.
enum : uint32_t {
    ALPHA = 0x1906, RGB = 0x1907, LUMINANCE = 0x1909, LUMINANCE_ALPHA = 0x190A, REPLACE = 0x1E01,
    TEX_BLEND = 0x0BE2, COMBINE = 0x8570, COMBINE_RGB = 0x8571, COMBINE_ALPHA = 0x8572, RGB_SCALE = 0x8573,
    ADD_SIGNED = 0x8574, INTERPOLATE = 0x8575, SUBTRACT = 0x84E7, DOT3_RGB = 0x86AE, CONSTANT = 0x8576,
    PRIMARY_COLOR = 0x8577, PREVIOUS = 0x8578, SRC0_RGB = 0x8580, SRC0_ALPHA = 0x8588, OPERAND0_RGB = 0x8590,
    TEXTURE = 0x1702, SRC_COLOR = 0x0300, ONE_MINUS_SRC_COLOR = 0x0301, POINTS = 0, LINES = 1,
    LESS = 0x0201, LEQUAL = 0x0203, GEQUAL = 0x0206, NOTEQUAL = 0x0205, FOG_DENSITY = 0x0B62, EXP = 0x0800,
    EXP2 = 0x0801, SPECULAR = 0x1202, SHININESS = 0x1601, EMISSION = 0x1600, FRONT_AND_BACK = 0x0408,
    SPOT_DIRECTION = 0x1204, SPOT_EXPONENT = 0x1205, SPOT_CUTOFF = 0x1206, LINEAR_ATTENUATION = 0x1208,
    QUADRATIC_ATTENUATION = 0x1209, TWO_SIDE = 0x0B52, COLOR_MATERIAL = 0x0B57, NORMALIZE = 0x0BA1,
    RESCALE_NORMAL = 0x803A, FLAT = 0x1D00, SMOOTH = 0x1D01, CULL_FACE = 0x0B44, CLIP_PLANE0 = 0x3000,
    POINT_SMOOTH = 0x0B10, POINT_SPRITE = 0x8861, COORD_REPLACE = 0x8862, CROP_RECT = 0x8B9D,
    FIXED = 0x140C, SHORT = 0x1402, BYTE = 0x1400, USHORT = 0x1403, DEPTH_TEST = 0x0B71,
};

void env_i(uint32_t pname, uint32_t value) { gl(GLES_ID_glTexEnvi, {TEXTURE_ENV, pname, value}); }

uint32_t texels(uint32_t fmt, uint32_t bpp) {
    uint32_t t = texture(NEAREST);
    std::vector<uint8_t> v(8 * 8 * bpp);
    for (uint32_t y = 0; y < 8; y++)
        for (uint32_t x = 0; x < 8; x++) {
            uint8_t* p = &v[(y * 8 + x) * bpp];
            p[0] = (uint8_t)(x * 36);
            if (bpp == 2) p[1] = (uint8_t)(y * 36);
            if (bpp >= 3) p[1] = (uint8_t)(y * 36), p[2] = (x ^ y) & 1 ? 200 : 40;
            if (bpp == 4) p[3] = (uint8_t)(255 - x * 30);
        }
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, fmt, 8, 8, 0, fmt, UBYTE, gdata(v.data(), v.size())});
    return t;
}

Surf es1_surface(float r, float g, float b) {
    Surf out = surface(128, 128);
    render_to(out);
    matrix(PROJECTION);
    gl(GLES_ID_glOrthof, {F(0), F(128), F(0), F(128), F(-20), F(20)});
    matrix(MODELVIEW);
    clear(r, g, b, 1);
    return out;
}

void es1_done(const char* name, const Surf& s) {
    finish();
    snapshot(name, s);
    no_gl_error(name);
}

// Squares of 24 pixels for the 8 texels of texels(): 3 to a texel, so no pixel centre falls between two.
void cell(int i, const uint8_t* colors4 = nullptr) {     // 4 x 4 cells
    es1_square(4 + 32.0f * (i % 4), 4 + 32.0f * (i / 4), 24, colors4, true);
}

void scene_es1_env() {
    Surf out = es1_surface(0.3f, 0.3f, 0.35f);
    const uint32_t rgba = texels(RGBA, 4), rgb = texels(RGB, 3), a = texels(ALPHA, 1), l = texels(LUMINANCE, 1),
                   la = texels(LUMINANCE_ALPHA, 2);
    float cc[4] = {0.9f, 0.3f, 0.6f, 0.5f};
    gl(GLES_ID_glTexEnvfv, {TEXTURE_ENV, TEXTURE_ENV_COLOR, garr(cc)});
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    gl(GLES_ID_glEnable, {BLEND});
    gl(GLES_ID_glBlendFunc, {SRC_ALPHA, ONE_MINUS_SRC_ALPHA});
    gl(GLES_ID_glColor4f, {F(0.8f), F(0.9f), F(0.5f), F(0.8f)});
    auto with = [&](int i, uint32_t tex, uint32_t mode) {
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
        env_i(TEXTURE_ENV_MODE, mode);
        cell(i);
    };
    with(0, a, MODULATE);
    with(1, a, REPLACE);
    with(2, l, MODULATE);
    with(3, la, REPLACE);
    with(4, rgb, TEX_BLEND);
    with(5, rgba, ADD);
    with(6, rgba, DECAL);
    with(7, rgb, DECAL);
    // Combiners.
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, rgba});
    env_i(TEXTURE_ENV_MODE, COMBINE);
    env_i(COMBINE_RGB, INTERPOLATE);
    env_i(SRC0_RGB, TEXTURE);
    env_i(SRC0_RGB + 1, CONSTANT);
    env_i(SRC0_RGB + 2, PRIMARY_COLOR);
    env_i(OPERAND0_RGB + 2, SRC_ALPHA);
    env_i(COMBINE_ALPHA, REPLACE);
    env_i(SRC0_ALPHA, PREVIOUS);
    cell(8);
    env_i(COMBINE_RGB, DOT3_RGB);
    cell(9);
    env_i(COMBINE_RGB, ADD_SIGNED);
    env_i(RGB_SCALE, 2);
    cell(10);
    env_i(COMBINE_RGB, SUBTRACT);
    env_i(RGB_SCALE, 1);
    env_i(OPERAND0_RGB + 1, ONE_MINUS_SRC_COLOR);
    cell(11);
    env_i(OPERAND0_RGB + 1, SRC_COLOR);
    // Two units, the second with its own coordinates.
    env_i(TEXTURE_ENV_MODE, MODULATE);
    gl(GLES_ID_glActiveTexture, {TEXTURE0 + 1});
    gl(GLES_ID_glClientActiveTexture, {TEXTURE0 + 1});
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, l});
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    env_i(TEXTURE_ENV_MODE, ADD);
    static const float uv2[8] = {1, 1, 0, 1, 1, 0, 0, 0};
    gl(GLES_ID_glEnableClientState, {TEXCOORD_ARRAY});
    gl(GLES_ID_glTexCoordPointer, {2, FLOAT, 0, garr(uv2)});
    gl(GLES_ID_glClientActiveTexture, {TEXTURE0});
    cell(12);
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    gl(GLES_ID_glClientActiveTexture, {TEXTURE0 + 1});
    gl(GLES_ID_glDisableClientState, {TEXCOORD_ARRAY});
    gl(GLES_ID_glClientActiveTexture, {TEXTURE0});
    gl(GLES_ID_glActiveTexture, {TEXTURE0});
    // A texture matrix.
    matrix(TEXTURE);
    gl(GLES_ID_glScalef, {F(1.5f), F(0.5f), F(1)});
    cell(13);
    gl(GLES_ID_glLoadIdentity, {});
    gl(GLES_ID_glMatrixMode, {MODELVIEW});
    // Incomplete (the default filter wants mipmaps): the unit is as if disabled.
    uint32_t bad = gen(GLES_ID_glGenTextures);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, bad});
    static const uint8_t red[16] = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255};
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, RGBA, 2, 2, 0, RGBA, UBYTE, garr(red)});
    // Expected from the specification and devices, not the Mac: its desktop GL is given a level limit that makes
    // such a texture complete (gles-host-eagl2.c.inc), so there the unit is turned off by hand.
#ifdef __APPLE__
    gl(GLES_ID_glDisable, {TEXTURE_2D});
#endif
    cell(14);
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    // Level 0 alone with a filter that wants no more is complete.
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, rgb});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MIN, LINEAR});
    cell(15);
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    gl(GLES_ID_glDisable, {BLEND});
    es1_done("es1_env", out);
}

// A square of n x n quads with a dome's normals, as indexed triangles.
void es1_dome(float x, float y, float size, int n = 10) {
    std::vector<float> v, nr;
    std::vector<uint16_t> idx;
    for (int j = 0; j <= n; j++)
        for (int i = 0; i <= n; i++) {
            const float u = (float)i / n * 2 - 1, w = (float)j / n * 2 - 1;
            v.insert(v.end(), {x + size * i / n, y + size * j / n});
            const float nx = u * 0.6f, ny = w * 0.6f, nz = std::sqrt(1 - nx * nx - ny * ny);
            nr.insert(nr.end(), {nx, ny, nz});
        }
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            const uint16_t a = (uint16_t)(j * (n + 1) + i), b = (uint16_t)(a + n + 1);
            idx.insert(idx.end(), {a, (uint16_t)(a + 1), b, b, (uint16_t)(a + 1), (uint16_t)(b + 1)});
        }
    gl(GLES_ID_glEnableClientState, {VERTEX_ARRAY});
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, gdata(v.data(), v.size() * 4)});
    gl(GLES_ID_glEnableClientState, {NORMAL_ARRAY});
    gl(GLES_ID_glNormalPointer, {FLOAT, 0, gdata(nr.data(), nr.size() * 4)});
    gl(GLES_ID_glDisableClientState, {TEXCOORD_ARRAY});
    gl(GLES_ID_glDrawElements, {TRIANGLES, (uint32_t)idx.size(), USHORT, gdata(idx.data(), idx.size() * 2)});
    gl(GLES_ID_glDisableClientState, {NORMAL_ARRAY});
}

void light_v(uint32_t pname, float a, float b, float c, float d, uint32_t light = LIGHT0) {
    float v[4] = {a, b, c, d};
    gl(GLES_ID_glLightfv, {light, pname, garr(v)});
}
void material_v(uint32_t pname, float a, float b, float c, float d) {
    float v[4] = {a, b, c, d};
    gl(GLES_ID_glMaterialfv, {FRONT_AND_BACK, pname, garr(v)});
}

void scene_es1_light() {
    Surf out = es1_surface(0, 0, 0);
    gl(GLES_ID_glColor4f, {F(1), F(1), F(1), F(1)});
    gl(GLES_ID_glEnable, {LIGHTING});
    gl(GLES_ID_glEnable, {LIGHT0});
    // Positional, attenuated, with a highlight.
    light_v(POSITION, 30, 100, 14, 1);
    gl(GLES_ID_glLightf, {LIGHT0, LINEAR_ATTENUATION, F(0.02f)});
    gl(GLES_ID_glLightf, {LIGHT0, QUADRATIC_ATTENUATION, F(0.0004f)});
    material_v(SPECULAR, 0.8f, 0.8f, 0.8f, 1);
    gl(GLES_ID_glMaterialf, {FRONT_AND_BACK, SHININESS, F(12)});
    material_v(EMISSION, 0.05f, 0, 0.08f, 1);
    es1_dome(2, 66, 60);
    // A spot.
    gl(GLES_ID_glLightf, {LIGHT0, LINEAR_ATTENUATION, F(0)});
    gl(GLES_ID_glLightf, {LIGHT0, QUADRATIC_ATTENUATION, F(0)});
    light_v(POSITION, 96, 96, 40, 1);
    light_v(SPOT_DIRECTION, 0, 0, -1, 0);
    gl(GLES_ID_glLightf, {LIGHT0, SPOT_CUTOFF, F(30)});
    gl(GLES_ID_glLightf, {LIGHT0, SPOT_EXPONENT, F(4)});
    es1_dome(66, 66, 60);
    gl(GLES_ID_glLightf, {LIGHT0, SPOT_CUTOFF, F(180)});
    // Colour material, two lights, a scaled modelview with rescaled and with renormalised normals.
    light_v(POSITION, -0.5f, 0.3f, 1, 0);
    gl(GLES_ID_glEnable, {LIGHT0 + 1});
    light_v(POSITION, 1, 0, 0.3f, 0, LIGHT0 + 1);
    light_v(DIFFUSE, 0, 0.2f, 0.8f, 1, LIGHT0 + 1);
    gl(GLES_ID_glEnable, {COLOR_MATERIAL});
    gl(GLES_ID_glColor4f, {F(0.9f), F(0.6f), F(0.2f), F(1)});
    gl(GLES_ID_glPushMatrix, {});
    gl(GLES_ID_glScalef, {F(3), F(3), F(3)});
    gl(GLES_ID_glEnable, {RESCALE_NORMAL});
    es1_dome(2.0f / 3, 2.0f / 3, 40.0f / 3);
    gl(GLES_ID_glDisable, {RESCALE_NORMAL});
    gl(GLES_ID_glEnable, {NORMALIZE});
    es1_dome(44.0f / 3, 2.0f / 3, 40.0f / 3);
    gl(GLES_ID_glDisable, {NORMALIZE});
    gl(GLES_ID_glPopMatrix, {});
    gl(GLES_ID_glDisable, {COLOR_MATERIAL});
    gl(GLES_ID_glDisable, {LIGHT0 + 1});
    // Two-sided: a back face lit with its normal turned round.
    float two[1] = {1};
    gl(GLES_ID_glLightModelfv, {TWO_SIDE, garr(two)});
    light_v(POSITION, 0, 0, 1, 0);
    material_v(EMISSION, 0, 0, 0, 1);
    gl(GLES_ID_glNormal3f, {F(0), F(0), F(-1)});
    static const float back[6] = {90, 4, 100, 40, 124, 6};
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, garr(back)});
    gl(GLES_ID_glDrawArrays, {TRIANGLES, 0, 3});
    two[0] = 0;
    gl(GLES_ID_glLightModelfv, {TWO_SIDE, garr(two)});
    // Flat shading takes the last vertex.
    gl(GLES_ID_glDisable, {LIGHTING});
    gl(GLES_ID_glShadeModel, {FLAT});
    static const uint8_t corners[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255};
    es1_square(4, 46, 16, corners);
    gl(GLES_ID_glShadeModel, {SMOOTH});
    es1_done("es1_light", out);
}

void scene_es1_misc() {
    Surf out = es1_surface(0.1f, 0.1f, 0.1f);
    const uint32_t rgba = texels(RGBA, 4);
    // Alpha functions against the texture's alpha.
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    env_i(TEXTURE_ENV_MODE, REPLACE);
    gl(GLES_ID_glEnable, {ALPHA_TEST});
    const uint32_t funcs[4] = {LESS, LEQUAL, GEQUAL, NOTEQUAL};
    for (int i = 0; i < 4; i++) {
        gl(GLES_ID_glAlphaFunc, {funcs[i], F(165.0f / 255)});
        es1_square(4 + 32.0f * i, 4, 24, nullptr, true);
    }
    gl(GLES_ID_glDisable, {ALPHA_TEST});
    // glDrawTex with a crop rectangle, and a flipped one.
    int32_t crop[4] = {2, 2, 4, 4};
    gl(GLES_ID_glTexParameteriv, {TEXTURE_2D, CROP_RECT, garr(crop)});
    gl(GLES_ID_glDrawTexiOES, {4, 36, 0, 24, 24});
    int32_t flip[4] = {0, 8, 8, -8};
    gl(GLES_ID_glTexParameteriv, {TEXTURE_2D, CROP_RECT, garr(flip)});
    gl(GLES_ID_glDrawTexiOES, {36, 36, 0, 24, 24});
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    // A clip plane cuts a square on a slant.
    float plane[4] = {1, 1, 0, -112};
    gl(GLES_ID_glClipPlanef, {CLIP_PLANE0, garr(plane)});
    gl(GLES_ID_glEnable, {CLIP_PLANE0});
    gl(GLES_ID_glColor4f, {F(0.2f), F(0.8f), F(0.3f), F(1)});
    es1_square(66, 34, 28);
    gl(GLES_ID_glDisable, {CLIP_PLANE0});
    // Fog by density.
    float fog[4] = {0.8f, 0.8f, 0.9f, 1};
    gl(GLES_ID_glEnable, {FOG});
    gl(GLES_ID_glFogfv, {FOG_COLOR, garr(fog)});
    gl(GLES_ID_glFogf, {FOG_DENSITY, F(0.12f)});
    gl(GLES_ID_glColor4f, {F(0.9f), F(0.2f), F(0.1f), F(1)});
    for (int m = 0; m < 2; m++) {
        gl(GLES_ID_glFogf, {FOG_MODE, F((float)(m ? EXP2 : EXP))});
        for (int i = 0; i < 4; i++) {
            gl(GLES_ID_glPushMatrix, {});
            gl(GLES_ID_glTranslatef, {F(2 + 16.0f * i), F(66 + 16.0f * m), F(-4.0f * i)});
            es1_square(0, 0, 14);
            gl(GLES_ID_glPopMatrix, {});
        }
    }
    gl(GLES_ID_glDisable, {FOG});
    // Points: square, smooth, and a sprite.
    gl(GLES_ID_glColor4f, {F(1), F(1), F(0.4f), F(1)});
    static const float pts[4] = {76, 74, 92, 74};
    gl(GLES_ID_glDisableClientState, {TEXCOORD_ARRAY});
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, garr(pts)});
    gl(GLES_ID_glPointSize, {F(10)});
    gl(GLES_ID_glDrawArrays, {POINTS, 0, 1});
    gl(GLES_ID_glEnable, {POINT_SMOOTH});
    gl(GLES_ID_glDrawArrays, {POINTS, 1, 1});
    gl(GLES_ID_glDisable, {POINT_SMOOTH});
    static const float sprite[2] = {112, 80};
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, garr(sprite)});
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    gl(GLES_ID_glEnable, {POINT_SPRITE});
    gl(GLES_ID_glTexEnvi, {POINT_SPRITE, COORD_REPLACE, 1});
    gl(GLES_ID_glPointSize, {F(24)});
    gl(GLES_ID_glDrawArrays, {POINTS, 0, 1});
    gl(GLES_ID_glTexEnvi, {POINT_SPRITE, COORD_REPLACE, 0});
    gl(GLES_ID_glDisable, {POINT_SPRITE});
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    // Fixed-point, short and byte arrays, lines, and a perspective.
    static const int32_t fx[8] = {2 << 16, 100 << 16, 26 << 16, 100 << 16, 2 << 16, 124 << 16, 26 << 16, 124 << 16};
    static const int16_t sh[8] = {30, 100, 54, 100, 30, 124, 54, 124};
    static const int8_t by[8] = {58, 100, 82, 100, 58, 124, 82, 124};
    static const float ln[8] = {88, 100, 124, 124, 88, 124, 124, 104};
    gl(GLES_ID_glColor4ub, {80, 160, 250, 255});
    gl(GLES_ID_glVertexPointer, {2, FIXED, 0, garr(fx)});
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
    gl(GLES_ID_glVertexPointer, {2, SHORT, 0, garr(sh)});
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
    gl(GLES_ID_glVertexPointer, {2, BYTE, 0, garr(by)});
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, garr(ln)});
    gl(GLES_ID_glDrawArrays, {LINES, 0, 4});
    matrix(PROJECTION);
    gl(GLES_ID_glFrustumf, {F(-1), F(1), F(-1), F(1), F(1), F(10)});
    matrix(MODELVIEW);
    gl(GLES_ID_glTranslatef, {F(0.75f * 2), F(-0.15f * 2), F(-2)});
    gl(GLES_ID_glRotatef, {F(60), F(1), F(0), F(0)});
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    env_i(TEXTURE_ENV_MODE, MODULATE);
    gl(GLES_ID_glColor4f, {F(1), F(1), F(1), F(1)});
    es1_square(-0.45f, -0.45f, 0.9f, nullptr, true);
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    es1_done("es1_misc", out);
}

// ES 1.1's answers, not a picture: errors, stack depth, state read back. The Mac's are its desktop GL's, so only the
// layer's and an ES 1.1 driver's are checked.
void es1_answers() {
    auto check = [](const char* what, double got, double want) {
#ifndef __APPLE__
        if (std::fabs(got - want) > 0.01) {
            printf("ES 1.1 state: %s is %g, not %g\n", what, got, want);
            g_errors++;
        }
#else
        (void)what, (void)got, (void)want;
#endif
    };
    const uint32_t p = galloc(64);
    auto get_i = [&](uint32_t name) {
        gl(GLES_ID_glGetIntegerv, {name, p});
        return (int32_t)rd32(p);
    };
    auto get_f = [&](uint32_t name, int i) {
        gl(GLES_ID_glGetFloatv, {name, p});
        float f;
        const uint32_t u = rd32(p + 4 * i);
        memcpy(&f, &u, 4);
        return f;
    };
    auto error = [] { return (double)gl(GLES_ID_glGetError, {}); };
    matrix(MODELVIEW);
    const int depth = get_i(0x0D36 /* MAX_MODELVIEW_STACK_DEPTH */);
    check("MAX_MODELVIEW_STACK_DEPTH at least 16", depth >= 16, 1);
    for (int i = 1; i < depth; i++) gl(GLES_ID_glPushMatrix, {});
    check("error of a full stack", error(), 0);
    check("MODELVIEW_STACK_DEPTH", get_i(0x0BA3), depth);
    for (int i = 1; i < depth; i++) gl(GLES_ID_glPopMatrix, {});
    gl(GLES_ID_glTranslatef, {F(2), F(3), F(4)});
    check("MODELVIEW_MATRIX[13]", get_f(0x0BA6, 13), 3);
    gl(GLES_ID_glLoadIdentity, {});
    gl(GLES_ID_glColor4f, {F(0.25f), F(0.5f), F(0.75f), F(1)});
    check("CURRENT_COLOR green", get_f(0x0B00, 1), 0.5);
    gl(GLES_ID_glEnable, {0x1234});
    check("error of a bad capability", error(), 0x0500 /* INVALID_ENUM */);
    gl(GLES_ID_glLightf, {LIGHT0, SPOT_CUTOFF, F(100)});
    check("error of a bad cutoff", error(), 0x0501 /* INVALID_VALUE */);
    gl(GLES_ID_glMatrixMode, {0x1234});
    check("error of a bad matrix mode", error(), 0x0500);
    check("MATRIX_MODE", get_i(0x0BA0), MODELVIEW);
    check("MAX_LIGHTS", get_i(0x0D31), 8);
    check("MAX_TEXTURE_UNITS at least 2", get_i(0x84E2) >= 2, 1);
    check("BLEND_SRC", get_i(0x0BE1), 1);
    check("error after the queries", error(), 0);
}

// Textures the fixed function did not upload itself (surfaces, as CoreAnimation and video use them: not a power of
// two, no mipmaps), a generated mipmap chain, and points that shrink with distance.
void scene_es1_surface() {
    Surf out = es1_surface(0.2f, 0.2f, 0.2f);
    Surf a = surface(24, 20), b = surface(24, 20, GLES_SURFACE_RGB565);
    const std::vector<uint8_t> px = pattern(24, 20, true);
    memcpy(&g_mem[a.va], px.data(), px.size());
    for (uint32_t i = 0; i < 24 * 20; i++) {
        const uint16_t v = (uint16_t)((i % 24) << 11 | (i / 24 * 3) << 5 | 12);
        memcpy(&g_mem[b.va + i * 2], &v, 2);
    }
    texture(NEAREST);
    bind_surface(a);
    gl(GLES_ID_glEnable, {TEXTURE_2D});
    env_i(TEXTURE_ENV_MODE, REPLACE);
    es1_square(4, 4, 48, nullptr, true);
    texture(NEAREST);
    bind_surface(b);
    es1_square(68, 4, 48, nullptr, true);
    // A chain made by GENERATE_MIPMAP, under the default filter that wants one.
    uint32_t t = gen(GLES_ID_glGenTextures);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, 0x8191 /* GENERATE_MIPMAP */, 1});
    const std::vector<uint8_t> flat = [] {
        std::vector<uint8_t> v(16 * 16 * 4, 255);
        for (size_t i = 0; i < v.size(); i += 4) v[i] = 30, v[i + 1] = 200, v[i + 2] = 90;
        return v;
    }();
    gl(GLES_ID_glTexImage2D, {TEXTURE_2D, 0, RGBA, 16, 16, 0, RGBA, UBYTE, gdata(flat.data(), flat.size())});
    es1_square(4, 60, 8, nullptr, true);
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    // Attenuation: size / sqrt(c d^2), d the distance to the eye.
    float att[3] = {0, 0, 0.0004f};
    gl(GLES_ID_glPointParameterfv, {0x8129 /* POINT_DISTANCE_ATTENUATION */, garr(att)});
    gl(GLES_ID_glPointSize, {F(16)});
    gl(GLES_ID_glColor4f, {F(1), F(0.8f), F(0.2f), F(1)});
    for (int i = 0; i < 4; i++) {
        float pt[3] = {20 + 28.0f * i, 96, -(float)(10 + 5 * i)};
        gl(GLES_ID_glEnableClientState, {VERTEX_ARRAY});
        gl(GLES_ID_glDisableClientState, {TEXCOORD_ARRAY});
        gl(GLES_ID_glVertexPointer, {3, FLOAT, 0, garr(pt)});
        gl(GLES_ID_glDrawArrays, {POINTS, 0, 1});
    }
    es1_done("es1_surface", out);
    es1_answers();
}

// Two vertex array objects recorded once and drawn by binding alone, as Where's My Water draws its water: each
// must bring back its own ES 1.1 arrays, and the default object its own.
void scene_es1_vao() {
    Surf out = es1_surface(0, 0, 0);
    const uint8_t colors[2][16] = {{255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255},
                                   {0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255}};
    uint32_t vao[2];
    gl(GLES_ID_glDisable, {TEXTURE_2D});
    gl(GLES_ID_glColor4f, {F(0), F(0), F(1), F(1)});
    for (int i = 0; i < 2; i++) {
        vao[i] = gen(GLES_ID_glGenVertexArraysOES);
        gl(GLES_ID_glBindVertexArrayOES, {vao[i]});
        const float x = 4 + 40.0f * i, v[] = {x, 4, x + 32, 4, x, 36, x + 32, 36};
        uint32_t vbo = gen(GLES_ID_glGenBuffers);
        gl(GLES_ID_glBindBuffer, {0x8892, vbo});
        gl(GLES_ID_glBufferData, {0x8892, sizeof v + 16, 0, 0x88E8});
        gl(GLES_ID_glBufferSubData, {0x8892, 0, sizeof v, garr(v)});
        gl(GLES_ID_glBufferSubData, {0x8892, sizeof v, 16, garr(colors[i])});
        gl(GLES_ID_glEnableClientState, {VERTEX_ARRAY});
        gl(GLES_ID_glEnableClientState, {COLOR_ARRAY});
        gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, 0});
        gl(GLES_ID_glColorPointer, {4, UBYTE, 0, sizeof v});
    }
    gl(GLES_ID_glBindBuffer, {0x8892, 0});
    gl(GLES_ID_glBindVertexArrayOES, {0});
    const float v[] = {84, 4, 116, 4, 84, 36, 116, 36};
    gl(GLES_ID_glEnableClientState, {VERTEX_ARRAY});
    gl(GLES_ID_glVertexPointer, {2, FLOAT, 0, garr(v)});
    for (uint32_t name : {vao[0], vao[1], 0u}) {
        gl(GLES_ID_glBindVertexArrayOES, {name});
        gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
    }
    es1_done("es1_vao", out);
    const uint32_t want[] = {0xFF0000, 0x00FF00, 0x0000FF};
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t seen = 0;
        for (uint32_t y : {20u, out.h - 1 - 20u}) seen |= rd32(out.va + (y * out.w + 20 + 40 * i) * 4) & 0xFFFFFF;
        if (seen != want[i]) printf("es1_vao: square %u is %06x, not %06x\n", i, seen, want[i]), g_errors++;
    }
}

int render(const char* dir) {
    g_outdir = dir;
    g_mem.assign(kMemSize, 0);
    g_call = galloc(gles::kCallSize);
    g_spill = galloc(64);
    gles::Host host({});
    g_host = &host;

    uint32_t group = (uint32_t)qc(GLES_OP_NEW_SHAREGROUP, 0, {});   // handles may have the top bit set
    int64_t ctx = qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    g_ctx = (uint32_t)ctx;
    if (ctx <= 0) {
        printf("no ES 2.0 context\n");
        return 2;
    }
    gl(GLES_ID_glDisable, {DITHER});
    Prog p = program();
    scene_clear();
    scene_quads(p);
    scene_upload(p);
    scene_rgb565(p);
    scene_blend(p);
    scene_drawable(p, "drawable_bgra", 0x8058 /* RGBA8 */, GLES_SURFACE_BGRA32);
    scene_drawable(p, "drawable_rgb565", 0x8D62 /* RGB565 */, GLES_SURFACE_RGB565);
    scene_shared(group);
    scene_pvrtc(p);
    qc(GLES_OP_DELETE_CONTEXT, g_ctx, {});
    qc(GLES_OP_DELETE_SHAREGROUP, 0, {group});

    int64_t rg1 = qc(GLES_OP_NEW_SHAREGROUP, 0, {});
    uint32_t g1 = (uint32_t)rg1;
    int64_t c1 = rg1 > 0 ? qc(GLES_OP_NEW_CONTEXT, 0, {g1, 1}) : -1;
    if (c1 > 0) {
        g_ctx = (uint32_t)c1;
        gl(GLES_ID_glDisable, {DITHER});
        scenes_es1();
        // Each on a context of its own, so none starts with another's state.
        for (auto* scene : {scene_es1_env, scene_es1_light, scene_es1_misc, scene_es1_surface, scene_es1_vao}) {
            qc(GLES_OP_DELETE_CONTEXT, g_ctx, {});
            g_ctx = (uint32_t)qc(GLES_OP_NEW_CONTEXT, 0, {g1, 1});
            gl(GLES_ID_glDisable, {DITHER});
            scene();
        }
        qc(GLES_OP_DELETE_CONTEXT, g_ctx, {});
    } else {
        printf("ES 1.1: no context on this host, scenes es1_* skipped\n");
    }
    if (rg1 > 0) qc(GLES_OP_DELETE_SHAREGROUP, 0, {g1});
    printf("rendered into %s, %d errors\n", dir, g_errors);
    return g_errors ? 1 : 0;
}

// ---- comparison ----
struct Image {
    uint32_t w = 0, h = 0, bpp = 0;
    std::vector<uint8_t> px;
    bool load(const std::string& path) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        bool ok = fscanf(f, "PIX %u %u %u", &w, &h, &bpp) == 3 && fgetc(f) == '\n' && w < 4096 && h < 4096 &&
                  (bpp == 2 || bpp == 4);
        if (ok) {
            px.resize((size_t)w * h * bpp);
            ok = fread(px.data(), 1, px.size(), f) == px.size();
        }
        fclose(f);
        return ok;
    }
    // channel c of 4, on a 0..255 scale (RGB565 has three)
    int at(uint32_t x, uint32_t y, int c) const {
        const uint8_t* p = &px[((size_t)y * w + x) * bpp];
        if (bpp == 4) return p[c];
        uint16_t v;
        memcpy(&v, p, 2);
        if (c == 0) return (v & 31) * 255 / 31;
        if (c == 1) return (v >> 5 & 63) * 255 / 63;
        if (c == 2) return (v >> 11) * 255 / 31;
        return 255;
    }
    bool edge(uint32_t x, uint32_t y) const {
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                int nx = (int)x + dx, ny = (int)y + dy;
                if (nx < 0 || ny < 0 || nx >= (int)w || ny >= (int)h) continue;
                for (int c = 0; c < 4; c++)
                    if (abs(at(x, y, c) - at(nx, ny, c)) > 8) return true;
            }
        return false;
    }
};

const char* const kScenes[] = {
    "clear", "textured_quads", "bgra_upload", "rgb565_target", "rgb565_source", "blend_alpha", "drawable_bgra",
    "drawable_rgb565", "shared_texture", "shared_texture_updated", "context_moved", "pvrtc_rgb4", "pvrtc_rgb4_mip",
    "pvrtc_rgb2", "pvrtc_rgb2_mip", "pvrtc_rgba4", "pvrtc_rgba4_mip", "pvrtc_rgba2", "pvrtc_rgba2_mip",
    "es1_basic", "es1_fog_light", "es1_env", "es1_light", "es1_misc", "es1_surface"};

int compare(const std::string& da, const std::string& db) {
    printf("%-24s %9s %7s %9s %14s\n", "scene", "size", "maxdiff", "differing", "inside maxdiff");
    int missing = 0;
    for (const char* name : kScenes) {
        Image a, b;
        bool ha = a.load(da + "/" + name + ".pix"), hb = b.load(db + "/" + name + ".pix");
        if (!ha || !hb || a.w != b.w || a.h != b.h || a.bpp != b.bpp) {
            printf("%-24s missing in %s\n", name, !ha ? (!hb ? "both" : "A") : !hb ? "B" : "neither (sizes differ)");
            missing++;
            continue;
        }
        int most = 0, inside = 0;
        unsigned n = 0;
        for (uint32_t y = 0; y < a.h; y++)
            for (uint32_t x = 0; x < a.w; x++) {
                int d = 0;
                for (int c = 0; c < 4; c++) d = std::max(d, abs(a.at(x, y, c) - b.at(x, y, c)));
                if (!d) continue;
                n++;
                most = std::max(most, d);
                if (!a.edge(x, y)) inside = std::max(inside, d);
            }
        char size[16];
        snprintf(size, sizeof size, "%ux%u", a.w, a.h);
        printf("%-24s %9s %7d %9u %14d\n", name, size, most, n, inside);
    }
    return missing ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && !strcmp(argv[1], "--compare")) return compare(argv[2], argv[3]);
    if (argc != 2) {
        fprintf(stderr, "usage: gles_scenes <outdir> | gles_scenes --compare <dirA> <dirB>\n");
        return 2;
    }
    return render(argv[1]);
}
#endif  // PURPLISH_NO_GLES

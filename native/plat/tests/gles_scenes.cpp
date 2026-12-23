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
    "es1_basic", "es1_fog_light"};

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

// What PVRTC textures cost and look like on a host that cannot sample them (they are decoded), driven through
// gles::Host the way the guest's OpenGLES shim drives it.
//
//   gles_pvrtc <outdir> [file.pvr ...]   draw each texture 1:1 and at a quarter (its mips) into <outdir>/*.pix,
//                                        then measure the memory of 32 1024x1024 PVRTC textures
//   gles_pvrtc --budget                  check the per-app 16-bit budget off Apple (a second or two)
//   gles_pvrtc --compare <dirA> <dirB>   PSNR and largest channel difference per picture
//
// PURPLISH_GL_PVRTC_16BIT is read once, so run it once with 0 and once with 1 and compare. Without files the
// textures are four made here (2 and 4 bits, opaque and with alpha): smooth gradients, where banding shows.
// Memory needs /proc/self/smaps_rollup (Linux, Android). Exit status: GL errors and refused calls.
//
// Built by the main build (gles_pvrtc.cmake); `ninja gles_pvrtc`.
#include <cstdio>
#ifdef PURPLISH_NO_GLES
int main() {
    puts("gles_pvrtc: built without the GL host (IOS_USER_GLES=OFF)");
    return 0;
}
#else
#include <dirent.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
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
uint32_t gstr(const char* s) { return gdata(s, strlen(s) + 1); }
uint32_t rd32(uint32_t a) {
    uint32_t v;
    memcpy(&v, &g_mem[a], 4);
    return v;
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

enum : uint32_t {
    TEXTURE_2D = 0x0DE1, FRAMEBUFFER = 0x8D40, COLOR_ATTACHMENT0 = 0x8CE0, FRAMEBUFFER_COMPLETE = 0x8CD5,
    TRIANGLE_STRIP = 5, FLOAT = 0x1406, VERTEX_SHADER = 0x8B31, FRAGMENT_SHADER = 0x8B30,
    TEX_MIN = 0x2801, TEX_MAG = 0x2800, TEX_WRAP_S = 0x2802, TEX_WRAP_T = 0x2803, CLAMP = 0x812F,
    NEAREST = 0x2600, NEAREST_MIP_NEAREST = 0x2700, DITHER = 0x0BD0,
    PVRTC_RGB_4 = 0x8C00, PVRTC_RGB_2 = 0x8C01, PVRTC_RGBA_4 = 0x8C02, PVRTC_RGBA_2 = 0x8C03,
};

// ---- PVRTC textures ----
struct Texture {
    std::string name;
    uint32_t format, w, h;
    std::vector<std::vector<uint8_t>> levels;
};

size_t level_size(uint32_t format, uint32_t w, uint32_t h) {
    bool two = format == PVRTC_RGB_2 || format == PVRTC_RGBA_2;
    return (size_t)std::max(w, two ? 16u : 8u) * std::max(h, 8u) * (two ? 2 : 4) / 8;
}

// The blocks' order: y bits on the even places, x bits on the odd ones, then the longer side's rest.
uint32_t twiddle(uint32_t x, uint32_t y, uint32_t bw, uint32_t bh) {
    uint32_t small = std::min(bw, bh), out = 0, bit = 0;
    for (; (1u << bit) < small; bit++) out |= (y >> bit & 1) << (2 * bit) | (x >> bit & 1) << (2 * bit + 1);
    return out | ((bw > bh ? x : y) >> bit) << (2 * bit);
}

// One level of smooth colour: each block's two colours follow its position, the texels step between them
// left to right. u, v and alpha run 0..1.
std::vector<uint8_t> gradient(uint32_t format, uint32_t w, uint32_t h) {
    bool two = format == PVRTC_RGB_2 || format == PVRTC_RGBA_2;
    bool alpha = format == PVRTC_RGBA_2 || format == PVRTC_RGBA_4;
    std::vector<uint8_t> out(level_size(format, w, h));
    uint32_t bw = std::max(w / (two ? 8 : 4), 2u), bh = std::max(h / 4, 2u);
    for (uint32_t y = 0; y < bh; y++)
        for (uint32_t x = 0; x < bw; x++) {
            float u = (float)x / (float)(bw - 1), v = (float)y / (float)(bh - 1);
            auto q = [](float f, int bits) { return (uint32_t)lrintf(std::min(1.f, std::max(0.f, f)) * ((1 << bits) - 1)); };
            uint32_t a, b;
            if (alpha) {   // translucent words: A3 R4 G4 B3 and A3 R4 G4 B4
                a = q(1 - 0.8f * u, 3) << 12 | q(u * 0.7f, 4) << 8 | q(v * 0.7f, 4) << 4 | q(0.3f * (1 - u), 3) << 1;
                b = q(1 - 0.8f * u, 3) << 12 | q(0.3f + u * 0.7f, 4) << 8 | q(0.3f + v * 0.7f, 4) << 4 |
                    q(0.6f * (1 - u) + 0.2f, 4);
            } else {       // opaque words: R5 G5 B4 and R5 G5 B5
                a = 0x8000 | q(u * 0.7f, 5) << 10 | q(v * 0.7f, 5) << 5 | q(0.3f * (1 - u), 4) << 1;
                b = 0x8000 | q(0.3f + u * 0.7f, 5) << 10 | q(0.3f + v * 0.7f, 5) << 5 | q(0.6f * (1 - u) + 0.2f, 5);
            }
            uint32_t mod = two ? 0xf0f0f0f0u : 0xe4e4e4e4u;   // 2bpp: A A A A B B B B; 4bpp: 0 1 2 3
            uint32_t words[2] = {mod, a | b << 16};
            memcpy(&out[(size_t)twiddle(x, y, bw, bh) * 8], words, 8);
        }
    return out;
}

Texture made(const char* name, uint32_t format, uint32_t side) {
    Texture t{name, format, side, side, {}};
    for (uint32_t s = side; s; s >>= 1) t.levels.push_back(gradient(format, s, s));
    return t;
}

// A .pvr file, version 2 or 3, holding 2D PVRTC. False for anything else.
bool load(const char* path, Texture* t) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> d;
    uint8_t buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f));) d.insert(d.end(), buf, buf + n);
    fclose(f);
    if (d.size() < 52) return false;
    auto u32 = [&](size_t at) { uint32_t v; memcpy(&v, &d[at], 4); return v; };
    size_t data;
    uint32_t mips;
    if (!memcmp(d.data(), "PVR\3", 4)) {
        uint32_t fmt = u32(8);
        if (u32(12) || fmt > 3) return false;
        const uint32_t formats[] = {PVRTC_RGB_2, PVRTC_RGBA_2, PVRTC_RGB_4, PVRTC_RGBA_4};
        t->format = formats[fmt];
        t->h = u32(24);
        t->w = u32(28);
        mips = u32(44);
        data = 52 + u32(48);
    } else if (!memcmp(&d[44], "PVR!", 4)) {
        uint32_t fmt = u32(16) & 0xff;
        bool alpha = u32(40) != 0;
        if (fmt != 0x18 && fmt != 0x19) return false;
        t->format = fmt == 0x18 ? (alpha ? PVRTC_RGBA_2 : PVRTC_RGB_2) : (alpha ? PVRTC_RGBA_4 : PVRTC_RGB_4);
        t->h = u32(4);
        t->w = u32(8);
        mips = u32(12) + 1;
        data = u32(0);
    } else {
        return false;
    }
    if (!t->w || !t->h || t->w > 2048 || t->h > 2048 || (t->w & (t->w - 1)) || (t->h & (t->h - 1))) return false;
    for (uint32_t l = 0; l < mips && (t->w >> l || t->h >> l); l++) {
        size_t n = level_size(t->format, std::max(t->w >> l, 1u), std::max(t->h >> l, 1u));
        if (data + n > d.size()) break;
        t->levels.emplace_back(d.begin() + (long)data, d.begin() + (long)(data + n));
        data += n;
    }
    const char* slash = strrchr(path, '/');
    t->name = slash ? slash + 1 : path;
    return !t->levels.empty();
}

// ---- drawing ----
uint32_t shader(uint32_t type, const char* src) {
    uint32_t sh = (uint32_t)gl(GLES_ID_glCreateShader, {type});
    uint32_t text = gstr(src);
    uint32_t strs = gdata(&text, 4);
    gl(GLES_ID_glShaderSource, {sh, 1, strs, 0});
    gl(GLES_ID_glCompileShader, {sh});
    return sh;
}
void program() {
    uint32_t vs = shader(VERTEX_SHADER,
        "attribute vec2 a_pos;\nvarying mediump vec2 v_uv;\n"
        "void main() { gl_Position = vec4(a_pos * 2.0 - 1.0, 0.0, 1.0); v_uv = a_pos; }\n");
    uint32_t fs = shader(FRAGMENT_SHADER,
        "precision mediump float;\nvarying mediump vec2 v_uv;\nuniform sampler2D u_tex;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n");
    uint32_t prog = (uint32_t)gl(GLES_ID_glCreateProgram, {});
    gl(GLES_ID_glAttachShader, {prog, vs});
    gl(GLES_ID_glAttachShader, {prog, fs});
    gl(GLES_ID_glBindAttribLocation, {prog, 0, gstr("a_pos")});
    gl(GLES_ID_glLinkProgram, {prog});
    gl(GLES_ID_glUseProgram, {prog});
    static const float unit[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    gl(GLES_ID_glEnableVertexAttribArray, {0});
    gl(GLES_ID_glVertexAttribPointer, {0, 2, FLOAT, 0, 8, gdata(unit, sizeof unit)});
}
uint32_t gen(uint32_t id) {
    uint32_t p = galloc(4);
    gl(id, {1, p});
    return rd32(p);
}
void expect_no_error(const char* what, const std::string& name) {
    int64_t e = gl(GLES_ID_glGetError, {});
    if (e) {
        printf("GL error 0x%llx in %s of %s\n", (long long)e, what, name.c_str());
        g_errors++;
    }
}

// Upload every level of `t` into a new texture, sampled with nearest and the mips. `at` is the upload buffer.
uint32_t upload(const Texture& t, uint32_t at) {
    uint32_t tex = gen(GLES_ID_glGenTextures);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MIN, t.levels.size() > 1 ? NEAREST_MIP_NEAREST : NEAREST});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MAG, NEAREST});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_WRAP_S, CLAMP});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_WRAP_T, CLAMP});
    for (uint32_t l = 0; l < t.levels.size(); l++) {
        const std::vector<uint8_t>& d = t.levels[l];
        memcpy(&g_mem[at], d.data(), d.size());
        gl(GLES_ID_glCompressedTexImage2D, {TEXTURE_2D, l, t.format, std::max(t.w >> l, 1u), std::max(t.h >> l, 1u),
                                            0, (uint32_t)d.size(), at});
    }
    expect_no_error("the upload", t.name);
    return tex;
}

struct Target {
    uint32_t va, fbo, w, h;
};
Target target(uint32_t va, uint32_t w, uint32_t h) {
    static uint32_t id = 100;
    uint32_t tex = gen(GLES_ID_glGenTextures);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MIN, NEAREST});
    memset(&g_mem[va], 0x55, (size_t)w * h * 4);
    if (gl(GLES_OP_BIND_SURFACE, {TEXTURE_2D, va, w * 4, w, h, GLES_SURFACE_BGRA32, 0, 0, id++}) != 0) g_errors++;
    uint32_t fbo = gen(GLES_ID_glGenFramebuffers);
    gl(GLES_ID_glBindFramebuffer, {FRAMEBUFFER, fbo});
    gl(GLES_ID_glFramebufferTexture2D, {FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, tex, 0});
    if (gl(GLES_ID_glCheckFramebufferStatus, {FRAMEBUFFER}) != FRAMEBUFFER_COMPLETE) g_errors++;
    return {va, fbo, w, h};
}
void draw(const Target& s, uint32_t tex) {
    gl(GLES_ID_glBindFramebuffer, {FRAMEBUFFER, s.fbo});
    gl(GLES_ID_glViewport, {0, 0, s.w, s.h});
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
    gl(GLES_ID_glFinish, {});
}

double footprint_mb() {
    FILE* f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) return -1;
    char line[128];
    double kb = 0;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "Pss_Anon:", 9) || !strncmp(line, "Pss_Shmem:", 10)) kb += atof(strchr(line, ':') + 1);
    fclose(f);
    return kb / 1024;
}

void save(const std::string& dir, const std::string& name, const Target& s) {
    FILE* f = fopen((dir + "/" + name + ".pix").c_str(), "wb");
    if (!f) {
        perror(dir.c_str());
        exit(2);
    }
    fprintf(f, "PIX %u %u 4\n", s.w, s.h);
    fwrite(&g_mem[s.va], 1, (size_t)s.w * s.h * 4, f);
    fclose(f);
}

int render(const std::string& dir, const std::vector<Texture>& textures) {
    g_mem.assign(kMemSize, 0);
    g_call = galloc(gles::kCallSize);
    g_spill = galloc(64);
    gles::Host host({});
    g_host = &host;
    uint32_t group = (uint32_t)qc(GLES_OP_NEW_SHAREGROUP, 0, {});
    int64_t ctx = qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    if (ctx <= 0) {
        printf("no ES 2.0 context\n");
        return 2;
    }
    g_ctx = (uint32_t)ctx;
    gl(GLES_ID_glDisable, {DITHER});
    program();
    uint32_t at = galloc(4u << 20), pixels = galloc(2048 * 2048 * 4, 4096), brk = g_brk;
    for (const Texture& t : textures) {
        g_brk = brk;
        uint32_t tex = upload(t, at);
        Target full = target(pixels, t.w, t.h);
        draw(full, tex);
        save(dir, t.name, full);
        if (t.levels.size() > 2) {
            Target quarter = target(pixels, std::max(t.w / 4, 1u), std::max(t.h / 4, 1u));
            draw(quarter, tex);
            save(dir, t.name + "-quarter", quarter);
        }
        expect_no_error("drawing", t.name);
    }
    // Memory: textures of one size, each sampled once. The first is not counted (it grows the scratch buffers).
    Texture big = made("big", PVRTC_RGBA_4, 1024);
    big.levels.resize(1);
    g_brk = brk;
    Target small = target(pixels, 64, 64);
    constexpr int kCount = 32;
    draw(small, upload(big, at));
    double before = footprint_mb();
    for (int i = 0; i < kCount; i++) {
        g_brk = brk;
        draw(small, upload(big, at));
    }
    double after = footprint_mb();
    if (before >= 0)
        printf("memory: %d 1024x1024 4bpp textures (%d MB compressed) take %.0f MB, %.2f bytes a texel\n", kCount,
               kCount / 2, after - before, (after - before) * 1048576 / (kCount * 1048576.0));
    else
        printf("memory: not measured on this host\n");
    // The 16-bit budget off Apple: mipmapped textures until well past it, a full replacement of the first (made
    // under it) and of the last (made past it), then all deleted and one more. Run with PURPLISH_GL_PVRTC_LOG=1 to
    // see the form each level took. A texture whose levels took two forms would sample black.
    Texture chain = made("chain", PVRTC_RGBA_4, 1024);
    std::vector<uint32_t> filled;
    int black = 0;
    auto sample = [&](uint32_t tex) {
        draw(small, tex);
        const uint8_t* p = &g_mem[small.va + (32 * 64 + 20) * 4];
        if (!p[0] && !p[1] && !p[2]) black++;
    };
    fprintf(stderr, "phase fill\n");
    for (int i = 0; i < 48; i++) {
        g_brk = brk + 64 * 64 * 4;
        filled.push_back(upload(chain, at));
        sample(filled.back());
    }
    fprintf(stderr, "phase replace\n");
    for (uint32_t tex : {filled.front(), filled.back()}) {
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
        memcpy(&g_mem[at], chain.levels[0].data(), chain.levels[0].size());
        gl(GLES_ID_glCompressedTexSubImage2D,
           {TEXTURE_2D, 0, 0, 0, 1024, 1024, chain.format, (uint32_t)chain.levels[0].size(), at});
        expect_no_error("the replacement", chain.name);
        sample(tex);
    }
    fprintf(stderr, "phase freed\n");
    for (uint32_t tex : filled) {
        uint32_t name = galloc(4);
        memcpy(&g_mem[name], &tex, 4);
        gl(GLES_ID_glDeleteTextures, {1, name});
    }
    sample(upload(chain, at));
    printf("budget: %d of the sampled textures black\n", black);
    if (black) g_errors++;
    printf("%d errors\n", g_errors);
    return g_errors ? 1 : 0;
}

// --budget: which form textures take under a PURPLISH_GL_PVRTC_BUDGET_MB of 16, told from the picture: a 16-bit
// RGBA4444 texture samples to multiples of 17 in every channel, a gradient in RGBA8 does not. Two "apps" are two guest
// memory owners.
struct App {
    void* owner;
    uint32_t group, ctx;
    Target screen;
    std::vector<uint32_t> textures;
};

void use(App& a) {
    g_gm.opaque = a.owner;
    g_ctx = a.ctx;
}

void start(App& a, uint32_t pixels) {
    g_gm.opaque = a.owner;
    a.group = (uint32_t)qc(GLES_OP_NEW_SHAREGROUP, 0, {});
    a.ctx = (uint32_t)qc(GLES_OP_NEW_CONTEXT, 0, {a.group, 2});
    a.textures.clear();
    use(a);
    gl(GLES_ID_glDisable, {DITHER});
    program();
    a.screen = target(pixels, 64, 64);
}

int budget() {
    setenv("PURPLISH_GL_PVRTC_BUDGET_MB", "16", 1);
    unsetenv("PURPLISH_GL_PVRTC_16BIT");
    g_mem.assign(kMemSize, 0);
    g_call = galloc(gles::kCallSize);
    g_spill = galloc(64);
    gles::Host host({});
    g_host = &host;
    Texture chain = made("chain", PVRTC_RGBA_4, 1024);
    uint32_t at = galloc(4u << 20), shown = galloc(64 * 64 * 4, 4096), other = galloc(64 * 64 * 4, 4096);
    App a{(void*)1, 0, 0, {}, {}}, b{(void*)2, 0, 0, {}, {}};
    start(a, shown);
    start(b, other);
    uint32_t brk = g_brk;
    int failed = 0;

    auto add = [&](App& app, bool storage) {
        use(app);
        g_brk = brk;
        uint32_t tex;
        if (!storage) {
            tex = upload(chain, at);
        } else {
            tex = gen(GLES_ID_glGenTextures);
            gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
            gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MIN, NEAREST_MIP_NEAREST});
            gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MAG, NEAREST});
            gl(GLES_ID_glTexStorage2DEXT, {TEXTURE_2D, (uint32_t)chain.levels.size(), chain.format, chain.w, chain.h});
            for (uint32_t l = 0; l < chain.levels.size(); l++) {
                memcpy(&g_mem[at], chain.levels[l].data(), chain.levels[l].size());
                gl(GLES_ID_glCompressedTexSubImage2D,
                   {TEXTURE_2D, l, 0, 0, std::max(chain.w >> l, 1u), std::max(chain.h >> l, 1u), chain.format,
                    (uint32_t)chain.levels[l].size(), at});
            }
            expect_no_error("the storage upload", chain.name);
        }
        app.textures.push_back(tex);
        return tex;
    };
    auto expect = [&](const char* when, App& app, uint32_t tex, bool want16) {
        use(app);
        draw(app.screen, tex);
        bool is16 = true, black = true;
        for (uint32_t i = 0; i < 64 * 64 * 4; i++) {
            uint8_t v = g_mem[app.screen.va + i];
            if (v % 17) is16 = false;
            if ((i & 3) != 3 && v) black = false;
        }
        bool ok = !black && is16 == want16;
        printf("budget: %-58s %s %s\n", when, black ? "black" : is16 ? "16-bit" : "RGBA8 ", ok ? "ok" : "FAIL");
        if (!ok) failed++;
    };
    auto fill = [&](App& app, bool storage) {   // 5.3 MiB each in RGBA8: the fifth is past 16 MiB
        uint32_t tex = 0;
        for (int i = 0; i < 6; i++) tex = add(app, storage);
        return tex;
    };
    auto remove_all = [&](App& app) {
        use(app);
        for (uint32_t tex : app.textures) {
            g_brk = brk;
            uint32_t name = galloc(4);
            memcpy(&g_mem[name], &tex, 4);
            gl(GLES_ID_glDeleteTextures, {1, name});
        }
        app.textures.clear();
    };

    for (bool storage : {false, true}) {
        const char* how = storage ? "glTexStorage2D" : "glCompressedTexImage2D";
        printf("budget: textures made with %s\n", how);
        uint32_t last = fill(a, storage);
        expect("an app's first texture", a, a.textures.front(), false);
        expect("its texture past the budget", a, last, true);
        expect("another app's texture meanwhile", b, add(b, storage), false);
        expect("the first app's next one", a, add(a, storage), true);
        remove_all(a);
        expect("after the app deleted its textures", a, add(a, storage), false);
        remove_all(a);

        fill(a, storage);
        use(a);
        g_brk = brk;
        qc(GLES_OP_DELETE_CONTEXT, a.ctx, {});
        qc(GLES_OP_DELETE_SHAREGROUP, 0, {a.group});
        g_brk = brk;
        start(a, shown);
        brk = g_brk;
        expect("after its context and share group went", a, add(a, storage), false);
        remove_all(a);

        fill(a, storage);
        host.drop_owner(a.owner);       // the app exited
        g_brk = brk;
        start(a, shown);
        brk = g_brk;
        expect("after it exited", a, add(a, storage), false);
        remove_all(a);
        remove_all(b);
    }
    printf("budget: %d wrong, %d errors\n", failed, g_errors);
    return failed || g_errors ? 1 : 0;
}

bool read_pix(const std::string& path, uint32_t* w, uint32_t* h, std::vector<uint8_t>* v) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint32_t bpp = 0;
    bool ok = fscanf(f, "PIX %u %u %u", w, h, &bpp) == 3 && fgetc(f) == '\n' && bpp == 4 && *w <= 4096 && *h <= 4096;
    if (ok) {
        v->resize((size_t)*w * *h * 4);
        ok = fread(v->data(), 1, v->size(), f) == v->size();
    }
    fclose(f);
    return ok;
}

int compare(const std::string& a, const std::string& b) {
    DIR* d = opendir(a.c_str());
    if (!d) {
        perror(a.c_str());
        return 2;
    }
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 4 && !n.compare(n.size() - 4, 4, ".pix")) names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    int bad = names.empty() ? 1 : 0;
    printf("%-52s %9s %9s %5s %5s\n", "picture", "PSNR rgb", "PSNR a", "max", "max a");
    for (const std::string& n : names) {
        uint32_t aw, ah, bw, bh;
        std::vector<uint8_t> x, y;
        if (!read_pix(a + "/" + n, &aw, &ah, &x) || !read_pix(b + "/" + n, &bw, &bh, &y) || aw != bw || ah != bh) {
            printf("%-52s missing or another size\n", n.c_str());
            bad = 1;
            continue;
        }
        double se[2] = {0, 0};
        int max[2] = {0, 0};
        for (size_t i = 0; i < x.size(); i++) {
            int k = i % 4 == 3, diff = abs((int)x[i] - (int)y[i]);
            se[k] += (double)diff * diff;
            max[k] = std::max(max[k], diff);
        }
        auto psnr = [&](int k) {
            double mse = se[k] / ((double)aw * ah * (k ? 1 : 3));
            return mse ? 10 * log10(255.0 * 255.0 / mse) : 99.0;
        };
        printf("%-52s %9.1f %9.1f %5d %5d\n", n.c_str(), psnr(0), psnr(1), max[0], max[1]);
    }
    return bad;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--budget")) {
#ifdef __APPLE__
        printf("budget: the 16-bit budget is for EGL hosts, not here\n");
        return 0;
#else
        return budget();
#endif
    }
    if (argc == 4 && !strcmp(argv[1], "--compare")) return compare(argv[2], argv[3]);
    if (argc < 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: gles_pvrtc <outdir> [file.pvr ...] | gles_pvrtc --compare <dirA> <dirB>\n");
        return 2;
    }
    std::vector<Texture> textures;
    for (int i = 2; i < argc; i++) {
        Texture t;
        if (load(argv[i], &t)) textures.push_back(t);
        else printf("%s: not a 2D PVRTC .pvr, left out\n", argv[i]);
    }
    if (textures.empty())
        textures = {made("gradient-rgb-4bpp", PVRTC_RGB_4, 256), made("gradient-rgba-4bpp", PVRTC_RGBA_4, 256),
                    made("gradient-rgb-2bpp", PVRTC_RGB_2, 256), made("gradient-rgba-2bpp", PVRTC_RGBA_2, 256)};
    return render(argv[1], textures);
}
#endif

// The guest's picture scaled to the window: host/upscale.mm's passes in GLSL ES 3.0, for host/display_android.cpp.
//   Bigger than the picture, and "sharp": AMD FSR 1.0 on the gamma-encoded picture. EASU (edge-adaptive upsample) into
//   a texture of the window's size, then RCAS (sharpen) into the window.
//   Else: one bilinear pass in linear light, so that thin bright text is not darkened. It wants the picture in an sRGB
//   texture, where the hardware decodes before it filters; EASU wants the stored values. Hence two texture formats.
// Port of ffx_fsr1.h (MIT, Advanced Micro Devices) with direct texel reads.
#pragma once
#include <GLES3/gl3.h>

#include <cmath>
#include <cstdio>
#include <string>

namespace host {

class UpscaleGl {
public:
    // The names died with their context.
    void lost() { easu_ = rcas_ = linear_ = mid_ = fbo_ = 0, mid_w_ = mid_h_ = 0, failed_ = false; }

    // In the context that draws. false: this driver cannot, draw the plain way.
    bool ready() {
        if (failed_) return false;
        if (rcas_) return true;
        easu_ = program(kEasu), linear_ = program(kLinear), rcas_ = program(kRcas);
        failed_ = !easu_ || !rcas_ || !linear_;
        if (failed_) rcas_ = 0;
        return !failed_;
    }

    static bool wants_sharp(bool sharp, int w, int h, int to_w, int to_h) { return sharp && (to_w > w || to_h > h); }
    static GLint format(bool sharp) { return sharp ? GL_RGBA : GL_SRGB8_ALPHA8; }

    // tex: the picture, w x h, made with format(sharp), its red and blue swapped. stops: 0 is the sharpest.
    void draw(GLuint tex, int w, int h, int to_w, int to_h, bool sharp, float stops) {
        glActiveTexture(GL_TEXTURE0);
        glViewport(0, 0, to_w, to_h);
        if (!sharp || !target(to_w, to_h)) {
            glUseProgram(linear_);
            glBindTexture(GL_TEXTURE_2D, tex);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            return;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        pass(easu_, tex, w, h, to_w, to_h, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        pass(rcas_, mid_, w, h, to_w, to_h, std::exp2(-stops));
        glBindTexture(GL_TEXTURE_2D, tex);
    }

private:
    static void pass(GLuint p, GLuint tex, int w, int h, int to_w, int to_h, float sharp) {
        glUseProgram(p);
        glUniform2f(glGetUniformLocation(p, "src"), (float)w, (float)h);
        glUniform2f(glGetUniformLocation(p, "dst"), (float)to_w, (float)to_h);
        glUniform1f(glGetUniformLocation(p, "sharp"), sharp);
        glBindTexture(GL_TEXTURE_2D, tex);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    // EASU's result. Ten bits a colour: more than the window shows, and every ES 3 driver can draw into it.
    bool target(int w, int h) {
        if (mid_ && mid_w_ == w && mid_h_ == h) return true;
        if (mid_) glDeleteTextures(1, &mid_);
        if (!fbo_) glGenFramebuffers(1, &fbo_);
        glGenTextures(1, &mid_);
        glBindTexture(GL_TEXTURE_2D, mid_);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGB10_A2, w, h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mid_, 0);
        const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        mid_w_ = ok ? w : 0, mid_h_ = ok ? h : 0;
        return ok;
    }
    static GLuint program(const char* body) {
        static const char* const vs = "#version 300 es\nout vec2 uv;\nvoid main() {\n"
            "vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
            "uv = vec2(p.x, 1.0 - p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
        const std::string fs = std::string("#version 300 es\nprecision highp float;\nprecision highp int;\n"
            "uniform highp sampler2D t;\nuniform vec2 src, dst;\nuniform float sharp;\nin vec2 uv;\nout vec4 o;\n") + body;
        const GLuint p = glCreateProgram();
        const char* const sources[] = {vs, fs.c_str()};
        for (int i = 0; i < 2; i++) {
            const GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
            glShaderSource(s, 1, &sources[i], nullptr);
            glCompileShader(s);
            glAttachShader(p, s);
            glDeleteShader(s);
        }
        glLinkProgram(p);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (ok) return p;
        char log[512] = "";
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        fprintf(stderr, "[screen] a scaling shader failed: %s\n", log);
        glDeleteProgram(p);
        return 0;
    }

    static constexpr const char* kLinear = R"(
void main() {
    vec3 l = texture(t, uv).bgr;
    o = vec4(mix(1.055 * pow(l, vec3(1.0 / 2.4)) - 0.055, l * 12.92, lessThanEqual(l, vec3(0.0031308))), 1.0);
}
)";
    // Rows from the top, as in the picture: the target's first row is the picture's.
    static constexpr const char* kEasu = R"(
vec2 at() { return gl_FragCoord.xy; }
vec3 tx(ivec2 p, ivec2 m) { return texelFetch(t, clamp(p, ivec2(0), m), 0).rgb; }
float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }

void easuSet(inout vec2 dir, inout float len, float w,
                    float lA, float lB, float lC, float lD, float lE) {
    float dc = lD - lC, cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    float dirX = lD - lB;
    lenX = clamp(abs(dirX) / max(lenX, 1e-5), 0.0, 1.0);
    lenX *= lenX;
    float ec = lE - lC, ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    float dirY = lE - lA;
    lenY = clamp(abs(dirY) / max(lenY, 1e-5), 0.0, 1.0);
    lenY *= lenY;
    dir += vec2(dirX, dirY) * w;
    len += (lenX + lenY) * w;
}

void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2,
                    float lob, float clp, vec3 c) {
    vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0, wA = lob * d2 - 1.0;
    wB *= wB; wA *= wA;
    wB = 1.5625 * wB - 0.5625;
    float w = wB * wA;
    aC += c * w; aW += w;
}
void main() {
    vec2 scale = src / dst;
    vec2 pp = floor(at()) * scale + (0.5 * scale - 0.5);   // output pixel centre in input texel space
    vec2 fp = floor(pp);
    pp -= fp;
    ivec2 f0 = ivec2(fp), m = ivec2(src) - 1;
    //    b c
    //  e f g h
    //  i j k l
    //    n o
    vec3 bC = tx(f0 + ivec2(0, -1), m), cC = tx(f0 + ivec2(1, -1), m);
    vec3 eC = tx(f0 + ivec2(-1, 0), m), fC = tx(f0, m);
    vec3 gC = tx(f0 + ivec2(1, 0), m),  hC = tx(f0 + ivec2(2, 0), m);
    vec3 iC = tx(f0 + ivec2(-1, 1), m), jC = tx(f0 + ivec2(0, 1), m);
    vec3 kC = tx(f0 + ivec2(1, 1), m),  lC = tx(f0 + ivec2(2, 1), m);
    vec3 nC = tx(f0 + ivec2(0, 2), m),  oC = tx(f0 + ivec2(1, 2), m);
    float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);
    float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);

    vec2 dir = vec2(0.0); float len = 0.0;
    easuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    easuSet(dir, len, pp.x * (1.0 - pp.y),         cL, fL, gL, hL, kL);
    easuSet(dir, len, (1.0 - pp.x) * pp.y,         fL, iL, jL, kL, nL);
    easuSet(dir, len, pp.x * pp.y,                 gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0 / 32768.0);
    dirR = zro ? 1.0 : inversesqrt(dirR);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;
    len = len * 0.5; len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;

    vec3 aC = vec3(0.0); float aW = 0.0;
    easuTap(aC, aW, vec2( 0, -1) - pp, dir, len2, lob, clp, bC);
    easuTap(aC, aW, vec2( 1, -1) - pp, dir, len2, lob, clp, cC);
    easuTap(aC, aW, vec2(-1,  1) - pp, dir, len2, lob, clp, iC);
    easuTap(aC, aW, vec2( 0,  1) - pp, dir, len2, lob, clp, jC);
    easuTap(aC, aW, vec2( 0,  0) - pp, dir, len2, lob, clp, fC);
    easuTap(aC, aW, vec2(-1,  0) - pp, dir, len2, lob, clp, eC);
    easuTap(aC, aW, vec2( 1,  1) - pp, dir, len2, lob, clp, kC);
    easuTap(aC, aW, vec2( 2,  1) - pp, dir, len2, lob, clp, lC);
    easuTap(aC, aW, vec2( 2,  0) - pp, dir, len2, lob, clp, hC);
    easuTap(aC, aW, vec2( 1,  0) - pp, dir, len2, lob, clp, gC);
    easuTap(aC, aW, vec2( 1,  2) - pp, dir, len2, lob, clp, oC);
    easuTap(aC, aW, vec2( 0,  2) - pp, dir, len2, lob, clp, nC);
    vec3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));
    o = vec4(clamp(aC / aW, mn, mx), 1.0);
}
)";
    // The window's rows go up, the target's down.
    static constexpr const char* kRcas = R"(
vec2 at() { return vec2(gl_FragCoord.x, dst.y - gl_FragCoord.y); }
vec3 tx(ivec2 p, ivec2 m) { return texelFetch(t, clamp(p, ivec2(0), m), 0).rgb; }
void main() {
    ivec2 p = ivec2(at()), m = ivec2(dst) - 1;
    //    b
    //  d e f
    //    h
    vec3 b = tx(p + ivec2(0, -1), m), d = tx(p + ivec2(-1, 0), m), e = tx(p, m);
    vec3 f = tx(p + ivec2(1, 0), m),  h = tx(p + ivec2(0, 1), m);
    vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    vec3 hitMin = mn4 / (4.0 * mx4 + 1e-5);
    vec3 hitMax = (1.0 - mx4) / (4.0 * mn4 - 4.0 - 1e-5);
    vec3 lobeRGB = max(-hitMin, hitMax);
    const float limit = 0.25 - 1.0 / 16.0;
    float lobe = max(-limit, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * sharp;
    vec3 c = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    o = vec4(clamp(c.bgr, 0.0, 1.0), 1.0);
}
)";

    GLuint easu_ = 0, rcas_ = 0, linear_ = 0, mid_ = 0, fbo_ = 0;
    int mid_w_ = 0, mid_h_ = 0;
    bool failed_ = false;
};

}  // namespace host

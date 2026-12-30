// The picture between two of the guest's frames, for host/display_android.cpp: motion search and warp in GLSL ES 3.0.
//   1. Both pictures as brightness at half size, with mipmaps.
//   2. A field of motion vectors, coarse to fine, seen from the middle: where a point between the frames comes from in
//      the older picture (x - v/2) and goes to in the newer one (x + v/2). Each step tries the vectors around it from the
//      step before and "still", then looks close by the best.
//   3. A median takes out lone wrong vectors.
//   4. Each pixel takes the best of the vectors around it, or "still" (text and controls over a moving scene), and is
//      the mean of its two ends.
// After a cut the newer picture comes out as it is.
#pragma once
#include <GLES3/gl3.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace host {

class FramegenGl {
public:
    // The names died with their context.
    void lost() { *this = FramegenGl(); }

    // In the context that draws. false: this driver cannot.
    bool ready() {
        if (failed_) return false;
        if (warp_) return true;
        luma_ = program(kLuma, false), search_ = program(kSearch, false), median_ = program(kMedian, false);
        warp_ = program(kWarp, true);
        failed_ = !luma_ || !search_ || !median_ || !warp_;
        if (failed_) warp_ = 0;
        return !failed_;
    }

    // The picture between a and b: textures of w x h and of `format` (GL_RGBA or GL_SRGB8_ALPHA8) with linear filter and
    // clamped edges; a_id and b_id tell the frames apart. 0: not possible. The result is good until the next call.
    GLuint between(GLuint a, uint64_t a_id, GLuint b, uint64_t b_id, int w, int h, GLint format) {
        if (!ready() || !targets(w, h, format)) return 0;
        glDisableVertexAttribArray(0);
        const bool srgb = format != GL_RGBA;
        int ia = -1, ib = -1;
        for (int i = 0; i < 2; i++) {
            if (gray_id_[i] == a_id) ia = i;
            if (gray_id_[i] == b_id) ib = i;
        }
        if (ia < 0) make_gray(ia = ib == 0 ? 1 : 0, a, a_id, srgb);
        if (ib < 0) make_gray(ib = 1 - ia, b, b_id, srgb);

        glUseProgram(search_);
        bind(0, gray_[ia]), bind(1, gray_[ib]);
        glUniform2f(u(search_, "size"), (float)w, (float)h);
        int from = 0;
        for (int i = 0; i < kSteps; i++) {
            const int to = i;
            into(field_[to], cells(w, i), cells(h, i));
            bind(2, field_[from]);
            glUniform1i(u(search_, "first"), i == 0);
            glUniform1f(u(search_, "cell"), (float)kCell[i]);
            glUniform1f(u(search_, "texel"), (float)kTexel[i]);
            glUniform1f(u(search_, "lod"), (float)kLod[i]);
            glUniform1i(u(search_, "ratio"), i ? kCell[i - 1] / kCell[i] : 1);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            from = to;
        }
        glUseProgram(median_);
        into(smooth_, cells(w, kSteps - 1), cells(h, kSteps - 1));
        bind(2, field_[from]);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glUseProgram(warp_);
        into(out_, w, h);
        bind(0, gray_[ia]), bind(1, gray_[ib]), bind(2, smooth_), bind(3, a), bind(4, b);
        glUniform2f(u(warp_, "size"), (float)w, (float)h);
        glUniform1f(u(warp_, "cell"), (float)kCell[kSteps - 1]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glActiveTexture(GL_TEXTURE0);
        return out_;
    }

private:
    // Per step: pixels per texel looked at, the mip level that has them, and pixels per vector.
    static constexpr int kSteps = 5;
    static constexpr int kTexel[kSteps] = {32, 16, 8, 4, 2}, kLod[kSteps] = {4, 3, 2, 1, 0}, kCell[kSteps] = {64, 32, 16, 8, 8};
    static int cells(int n, int step) { return (n + kCell[step] - 1) / kCell[step]; }

    static void bind(int unit, GLuint tex) {
        glActiveTexture((GLenum)(GL_TEXTURE0 + unit));
        glBindTexture(GL_TEXTURE_2D, tex);
    }
    static GLint u(GLuint p, const char* name) { return glGetUniformLocation(p, name); }
    void into(GLuint tex, int w, int h) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        const GLenum all = GL_COLOR_ATTACHMENT0;
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &all);
        glViewport(0, 0, w, h);
    }
    void make_gray(int i, GLuint tex, uint64_t id, bool srgb) {
        glUseProgram(luma_);
        into(gray_[i], (w_ + 1) / 2, (h_ + 1) / 2);
        bind(0, tex);
        glUniform1i(u(luma_, "linear_light"), srgb);
        glUniform2f(u(luma_, "size"), (float)w_, (float)h_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        bind(0, gray_[i]);
        glGenerateMipmap(GL_TEXTURE_2D);
        gray_id_[i] = id;
    }
    GLuint texture(GLint format, int w, int h, int levels, bool smooth) {
        GLuint t = 0;
        glGenTextures(1, &t);
        bind(0, t);
        glTexStorage2D(GL_TEXTURE_2D, levels, (GLenum)format, w, h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, !smooth ? GL_NEAREST : levels > 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return t;
    }
    bool targets(int w, int h, GLint format) {
        if (w == w_ && h == h_ && format == format_) return true;
        if (w < 64 || h < 64) return false;
        if (!fbo_) glGenFramebuffers(1, &fbo_);
        glDeleteTextures(2, gray_), glDeleteTextures(kSteps, field_), glDeleteTextures(1, &smooth_), glDeleteTextures(1, &out_);
        while (glGetError() != GL_NO_ERROR) {}
        for (int i = 0; i < 2; i++) gray_[i] = texture(GL_R8, (w + 1) / 2, (h + 1) / 2, 5, true), gray_id_[i] = 0;
        for (int i = 0; i < kSteps; i++) field_[i] = texture(GL_RGBA16I, cells(w, i), cells(h, i), 1, false);
        smooth_ = texture(GL_RGBA16I, cells(w, kSteps - 1), cells(h, kSteps - 1), 1, false);
        out_ = texture(format == GL_RGBA ? GL_RGBA8 : format, w, h, 1, true);
        w_ = w, h_ = h, format_ = format;
        bool ok = glGetError() == GL_NO_ERROR;
        for (GLuint t : {gray_[0], field_[0], out_}) {
            into(t, 1, 1);
            ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (!ok) failed_ = true, warp_ = 0;
        return ok;
    }
    static GLuint program(const char* body, bool cut) {
        const std::string vs = std::string("#version 300 es\nprecision highp float; precision highp int; precision highp isampler2D;\n") +
                               (cut ? kCutVertex : "void main() {\n") +
                               "  gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n";
        const std::string fs = std::string("#version 300 es\nprecision highp float; precision highp int;\n"
                                           "precision highp sampler2D; precision highp isampler2D;\n") + body;
        const GLuint p = glCreateProgram();
        for (int i = 0; i < 2; i++) {
            const GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
            const char* text = i ? fs.c_str() : vs.c_str();
            glShaderSource(s, 1, &text, nullptr);
            glCompileShader(s);
            GLint ok = 0;
            glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[600] = "";
                glGetShaderInfoLog(s, sizeof log, nullptr, log);
                fprintf(stderr, "[framegen] shader: %s\n", log);
            }
            glAttachShader(p, s);
            glDeleteShader(s);
        }
        glLinkProgram(p);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(p);
            return 0;
        }
        glUseProgram(p);
        const char* const names[] = {"older", "newer", "field", "older_picture", "newer_picture"};
        for (int i = 0; i < 5; i++) glUniform1i(glGetUniformLocation(p, names[i]), i);
        return p;
    }

    // Red and blue are swapped in the pictures.
    static constexpr const char* kLuma = R"(
uniform sampler2D older; uniform vec2 size; uniform bool linear_light; out vec4 o;
void main() {
  vec3 c = texture(older, gl_FragCoord.xy * 2.0 / size).bgr;
  if (linear_light) c = sqrt(c);
  o = vec4(dot(c, vec3(0.3, 0.55, 0.15)));
})";

    // Vectors are in 1/8 pixel, the cost in 1/8192 of full brightness per texel looked at.
    static constexpr const char* kSearch = R"(
uniform sampler2D older, newer; uniform isampler2D field; uniform vec2 size;
uniform bool first; uniform float cell, texel, lod; uniform int ratio; out ivec4 o;
vec2 at;
float inside(vec2 p) { vec2 q = step(vec2(0.0), p) * step(p, size); return q.x * q.y; }
float cost(vec2 v) {
  float sum = 0.0, n = 0.0;
  for (int j = -2; j <= 2; j++) for (int i = -2; i <= 2; i++) {
    vec2 p = at + vec2(i, j) * texel, a = p - v * 0.5, b = p + v * 0.5;
    float w = max(inside(a) * inside(b), 0.05);
    sum += w * abs(textureLod(older, a / size, lod).r - textureLod(newer, b / size, lod).r);
    n += w;
  }
  return sum / n + (n < 8.0 ? 0.05 : 0.0);
}
void main() {
  at = floor(gl_FragCoord.xy) * cell + cell * 0.5;
  vec2 best = vec2(0.0);
  float least = cost(best) - 0.002;
  if (first) {
    for (int j = -3; j <= 3; j++) for (int i = -3; i <= 3; i++) {
      vec2 v = vec2(i, j) * texel;
      float c = cost(v) + 0.0004 * length(vec2(i, j));
      if (c < least) least = c, best = v;
    }
  } else {
    ivec2 own = ivec2(gl_FragCoord.xy) / ratio, last = textureSize(field, 0) - 1;
    for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
      vec2 v = vec2(texelFetch(field, clamp(own + ivec2(i, j), ivec2(0), last), 0).xy) / 8.0;
      float c = cost(v) + (i == 0 && j == 0 ? 0.0 : 0.001);
      if (c < least) least = c, best = v;
    }
  }
  vec2 middle = best;
  for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
    if (i == 0 && j == 0) continue;
    vec2 v = middle + vec2(i, j) * texel * 0.5;
    float c = cost(v) + 0.0003;
    if (c < least) least = c, best = v;
  }
  o = ivec4(ivec2(round(best * 8.0)), int(clamp(least, 0.0, 1.0) * 8192.0), 0);
})";

    static constexpr const char* kMedian = R"(
uniform isampler2D field; out ivec4 o;
void main() {
  ivec2 own = ivec2(gl_FragCoord.xy), last = textureSize(field, 0) - 1;
  ivec4 f[9];
  for (int i = 0; i < 9; i++) f[i] = texelFetch(field, clamp(own + ivec2(i % 3, i / 3) - 1, ivec2(0), last), 0);
  float least = 1e9;
  for (int i = 0; i < 9; i++) {
    float d = 0.0;
    for (int j = 0; j < 9; j++) d += distance(vec2(f[i].xy), vec2(f[j].xy));
    if (i == 4) d *= 0.8;
    if (d < least) least = d, o = f[i];
  }
  o.z = f[4].z;
})";

    // cut: how much of the picture found no match, 0 to 1
    static constexpr const char* kCutVertex = R"(
uniform isampler2D field; flat out float cut;
void main() {
  float sum = 0.0;
  ivec2 n = textureSize(field, 0);
  for (int j = 0; j < 12; j++) for (int i = 0; i < 12; i++)
    sum += min(float(texelFetch(field, ivec2(i * 2 + 1, j * 2 + 1) * n / 24, 0).z) / 8192.0, 0.25);
  cut = smoothstep(0.07, 0.09, sum / 144.0);
)";
    static constexpr const char* kWarp = R"(
uniform sampler2D older, newer, older_picture, newer_picture; uniform isampler2D field; uniform vec2 size; uniform float cell;
flat in float cut; out vec4 o;
vec2 at;
float inside(vec2 p) { vec2 q = step(vec2(0.0), p) * step(p, size); return q.x * q.y; }
float cost(vec2 v) {
  float sum = 0.0;
  for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
    vec2 p = at + vec2(i, j) * 2.0;
    sum += abs(textureLod(older, (p - v * 0.5) / size, 0.0).r - textureLod(newer, (p + v * 0.5) / size, 0.0).r);
  }
  return sum / 9.0;
}
void main() {
  at = gl_FragCoord.xy;
  ivec2 near = ivec2(floor(at / cell - 0.5)), last = textureSize(field, 0) - 1;
  vec2 part = fract(at / cell - 0.5), best = vec2(0.0);
  float least = cost(best) + 0.004;
  for (int i = 0; i < 4; i++) {
    ivec2 k = ivec2(i & 1, i >> 1);
    vec2 v = vec2(texelFetch(field, clamp(near + k, ivec2(0), last), 0).xy) / 8.0, d = abs(vec2(k) - part);
    float c = cost(v) + 0.01 * (d.x + d.y);
    if (c < least) least = c, best = v;
  }
  vec2 a = at - best * 0.5, b = at + best * 0.5;
  float ia = inside(a), ib = inside(b);
  float t = ia == ib ? 0.5 : ib;
  o = mix(texture(older_picture, a / size), texture(newer_picture, b / size), t);
  if (cut > 0.0) o = mix(o, texture(newer_picture, at / size), step(0.5, cut));
  o.a = 1.0;
})";

    bool failed_ = false;
    GLuint luma_ = 0, search_ = 0, median_ = 0, warp_ = 0, fbo_ = 0;
    GLuint gray_[2] = {}, field_[kSteps] = {}, smooth_ = 0, out_ = 0;
    uint64_t gray_id_[2] = {};   // which frame is in gray_, 0: none
    int w_ = 0, h_ = 0;
    GLint format_ = 0;
};

}  // namespace host

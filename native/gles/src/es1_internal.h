/*
 * The ES 1.1 layer's state (es1_gl.h): es1_state.cpp keeps it, es1_draw.cpp draws with it.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#pragma once

#include <GLES/gl.h>
#include <GLES/glext.h>
#include <GLES3/gl3.h>

#include <cstdint>
#include <cstring>
#include <unordered_map>

#include "es1_gl.h"

namespace es1 {

constexpr int kUnits = 8;          // as iOS devices report
constexpr int kLights = 8;
constexpr int kPlanes = 6;
constexpr int kModelviewDepth = 32, kProjectionDepth = 4, kTextureDepth = 4;
// The bridge pushes the modelview itself around skinned (matrix palette) draws, on top of the guest's.
constexpr int kStackSlack = 4;

/* One log line per process for what the layer does not do, so that a wrong picture can be traced. */
void missing(const char *what, unsigned value = 0);

struct Mat4 {
    float m[16];    // column-major, as GL
};
void identity(Mat4 &m);
Mat4 mul(const Mat4 &a, const Mat4 &b);
void transform(const Mat4 &m, const float in[4], float out[4]);
bool invert(const Mat4 &in, Mat4 &out);

struct MatrixStack {
    Mat4 m[kModelviewDepth + kStackSlack];
    int top = 0;
    int limit = kTextureDepth;
};

struct Array {
    bool on = false;
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLsizei stride = 0;
    const void *pointer = nullptr;
};

struct Env {
    GLenum mode = GL_MODULATE;
    float color[4] = {0, 0, 0, 0};
    GLenum combine_rgb = GL_MODULATE, combine_alpha = GL_MODULATE;
    GLenum src_rgb[3] = {GL_TEXTURE, GL_PREVIOUS, GL_CONSTANT};
    GLenum src_alpha[3] = {GL_TEXTURE, GL_PREVIOUS, GL_CONSTANT};
    GLenum operand_rgb[3] = {GL_SRC_COLOR, GL_SRC_COLOR, GL_SRC_ALPHA};
    GLenum operand_alpha[3] = {GL_SRC_ALPHA, GL_SRC_ALPHA, GL_SRC_ALPHA};
    float rgb_scale = 1, alpha_scale = 1;
    float lod_bias = 0;
    bool coord_replace = false;
};

struct Unit {
    bool enabled_2d = false;
    GLuint bound = 0;
    Env env;
    MatrixStack matrix;
    float texcoord[4] = {0, 0, 0, 1};
    Array array;
};

struct Light {
    bool on = false;
    float ambient[4] = {0, 0, 0, 1};
    float diffuse[4] = {0, 0, 0, 1};
    float specular[4] = {0, 0, 0, 1};
    float position[4] = {0, 0, 1, 0};      // eye coordinates, as the rest
    float direction[3] = {0, 0, -1};
    float exponent = 0, cutoff = 180;
    float attenuation[3] = {1, 0, 0};
};

struct Material {
    float ambient[4] = {0.2f, 0.2f, 0.2f, 1};
    float diffuse[4] = {0.8f, 0.8f, 0.8f, 1};
    float specular[4] = {0, 0, 0, 1};
    float emission[4] = {0, 0, 0, 1};
    float shininess = 0;
};

/* What a texture name holds, as far as the fixed function cares. */
enum BaseFormat : uint8_t { kAlpha, kLuminance, kLuminanceAlpha, kRGB, kRGBA };

struct Texture {
    BaseFormat base = kRGBA;
    uint32_t levels = 0;            // bit n: level n has an image
    int width = 0, height = 0;      // level 0
    GLenum min_filter = GL_NEAREST_MIPMAP_LINEAR;
    bool generate_mipmap = false;
    bool complete() const;          // ES 1.1 treats a unit with an incomplete texture as disabled
};

/* Groups of uniforms. A group's version changes with its values; a program remembers what it was given. */
enum Group { kMatrices, kTexMatrices, kLighting, kFogState, kFragment, kPoints, kClip, kEnvState, kGroups };

/* Everything the shaders' text depends on. Compared as bytes. */
struct Key {
    uint32_t bits;              // KeyBits
    uint32_t lights;            // on 0..7, positional 8..15, spot 16..23
    uint32_t unit[kUnits][3];   // [0]: on, base format, env mode, flags; [1], [2]: combine
    bool operator==(const Key &o) const { return !std::memcmp(this, &o, sizeof(Key)); }
};
enum KeyBits : uint32_t {
    kKeyLighting = 1u << 0, kKeyTwoSide = 1u << 1, kKeyColorMaterial = 1u << 2, kKeyNormalize = 1u << 3,
    kKeyRescale = 1u << 4, kKeyFlat = 1u << 5, kKeyFogShift = 6 /* 2 bits: off, linear, exp, exp2 */,
    kKeyAlphaShift = 8 /* 3 bits: func - GL_NEVER */, kKeyPoints = 1u << 11, kKeyPointSmooth = 1u << 12,
    kKeyPointSprite = 1u << 13, kKeyClipShift = 14 /* 6 bits */, kKeyAttenuate = 1u << 20,
};
enum UnitBits : uint32_t {
    kUnitOn = 1u << 0, kUnitBaseShift = 1 /* 3 */, kUnitModeShift = 4 /* 3 */, kUnitReplaceCoord = 1u << 7,
    kUnitBias = 1u << 8,
};
struct KeyHash {
    size_t operator()(const Key &k) const {
        const unsigned char *p = reinterpret_cast<const unsigned char *>(&k);
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < sizeof(Key); i++) h = (h ^ p[i]) * 1099511628211ull;
        return static_cast<size_t>(h);
    }
};

struct Program {
    GLuint id = 0;              // 0: it did not build, and draws with this key are dropped
    uint64_t seen[kGroups] = {};
    uint64_t used = 0;          // for eviction
    uint32_t attribs = 0;       // the locations its vertex shader reads
    GLint mvp, mv, normal, rescale, texmatrix[kUnits];
    GLint scene, mat_ambient, mat_diffuse, mat_specular, mat_emission, shininess;
    GLint light_ambient[kLights], light_diffuse[kLights], light_specular[kLights], light_position[kLights],
        light_direction[kLights], light_spot[kLights], light_attenuation[kLights];
    GLint fog_color, fog_params;
    GLint alpha_ref;
    GLint point, point_attenuation;
    GLint plane[kPlanes];
    GLint env_color[kUnits], env_scale[kUnits], lod_bias[kUnits];
};

constexpr int kAttribPosition = 0, kAttribNormal = 1, kAttribColor = 2, kAttribTexcoord = 3;
constexpr int kAttribs = kAttribTexcoord + kUnits;

}  // namespace es1

struct es1_share {
    std::unordered_map<GLuint, es1::Texture> textures;
    uint64_t version = 1;       // any texture's description changed
};

struct es1_context {
    es1_share *share = nullptr;
    GLenum error = GL_NO_ERROR;

    GLenum matrix_mode = GL_MODELVIEW;
    es1::MatrixStack modelview, projection;
    int active = 0, client_active = 0;
    es1::Unit unit[es1::kUnits];

    float color[4] = {1, 1, 1, 1};
    float normal[3] = {0, 0, 1};
    es1::Array vertex, color_array, normal_array;

    bool lighting = false, color_material = false, normalize = false, rescale = false;
    bool two_side = false;
    float scene_ambient[4] = {0.2f, 0.2f, 0.2f, 1};
    es1::Light light[es1::kLights];
    es1::Material material;
    GLenum shade_model = GL_SMOOTH;

    bool fog = false;
    GLenum fog_mode = GL_EXP;
    float fog_density = 1, fog_start = 0, fog_end = 1;
    float fog_color[4] = {0, 0, 0, 0};

    bool alpha_test = false;
    GLenum alpha_func = GL_ALWAYS;
    float alpha_ref = 0;

    float point_size = 1, point_min = 0, point_max = 1024, point_fade = 1;
    float point_attenuation[3] = {1, 0, 0};
    bool point_smooth = false, point_sprite = false, line_smooth = false;

    unsigned clip_on = 0;
    float plane[es1::kPlanes][4] = {};

    bool logic_op = false;
    GLenum logic_opcode = GL_COPY;
    bool multisample = true, sample_alpha_to_one = false;

    // What the host context holds of ours.
    uint64_t version[es1::kGroups] = {};
    bool key_dirty = true;
    uint64_t seen_share = 0;
    es1::Key key{};
    bool key_points = false;
    es1::Program *program = nullptr;     // of key
    GLuint bound_program = 0;
    uint32_t enabled_attribs = 0;
    float constant[es1::kAttribs][4] = {};
    uint32_t constant_known = 0;
    std::unordered_map<es1::Key, es1::Program, es1::KeyHash> programs;
    uint64_t stamp = 0;
    uint64_t draws = 0;
    unsigned id = 0;            // for the log
};

namespace es1 {

/* The one source of uniform versions, unique across contexts. */
uint64_t next_version();
inline void touch(es1_context *c, Group g) { c->version[g] = next_version(); }
void set_error(es1_context *c, GLenum error);
MatrixStack &current_stack(es1_context *c);

}  // namespace es1

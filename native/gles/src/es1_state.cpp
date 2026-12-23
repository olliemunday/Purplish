/*
 * OpenGL ES 1.1 drawn with ES 3 (es1_gl.h): the fixed function's state, its errors and its queries, and the
 * descriptions of the textures. Drawing is es1_draw.cpp. Written from the OpenGL ES 1.1.12 specification.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <string>

#include "es1_internal.h"

__thread struct es1_context *gles_es1;

namespace es1 {

void missing(const char *what, unsigned value) {
    static std::set<std::string> said;   // calls come one at a time (the bridge's lock)
    if (said.insert(what).second)
        fprintf(stderr, "[gles-es1] not done by the ES 1.1 layer: %s (0x%x)\n", what, value);
}

uint64_t next_version() {
    static uint64_t v;
    return ++v;
}

void set_error(es1_context *c, GLenum error) {
    if (c->error == GL_NO_ERROR) c->error = error;
}

void identity(Mat4 &m) {
    for (int i = 0; i < 16; i++) m.m[i] = i % 5 == 0;
}

Mat4 mul(const Mat4 &a, const Mat4 &b) {
    Mat4 r;
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++)
            r.m[col * 4 + row] = a.m[row] * b.m[col * 4] + a.m[4 + row] * b.m[col * 4 + 1] +
                                 a.m[8 + row] * b.m[col * 4 + 2] + a.m[12 + row] * b.m[col * 4 + 3];
    return r;
}

void transform(const Mat4 &m, const float in[4], float out[4]) {
    for (int row = 0; row < 4; row++)
        out[row] = m.m[row] * in[0] + m.m[4 + row] * in[1] + m.m[8 + row] * in[2] + m.m[12 + row] * in[3];
}

// Gauss-Jordan with partial pivoting.
bool invert(const Mat4 &in, Mat4 &out) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) {
            a[r][k] = in.m[k * 4 + r];
            a[r][4 + k] = r == k;
        }
    for (int col = 0; col < 4; col++) {
        int pivot = col;
        for (int r = col + 1; r < 4; r++)
            if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) pivot = r;
        if (a[pivot][col] == 0) return false;
        if (pivot != col)
            for (int k = 0; k < 8; k++) std::swap(a[pivot][k], a[col][k]);
        const double d = 1 / a[col][col];
        for (int k = 0; k < 8; k++) a[col][k] *= d;
        for (int r = 0; r < 4; r++) {
            if (r == col) continue;
            const double f = a[r][col];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[col][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) out.m[k * 4 + r] = static_cast<float>(a[r][4 + k]);
    return true;
}

bool Texture::complete() const {
    if (!(levels & 1) || width <= 0 || height <= 0) return false;
    if (min_filter == GL_NEAREST || min_filter == GL_LINEAR) return true;
    int last = 0;
    for (int s = std::max(width, height); s > 1; s >>= 1) last++;
    const uint32_t need = (2u << last) - 1;
    return (levels & need) == need;
}

MatrixStack &current_stack(es1_context *c) {
    if (c->matrix_mode == GL_PROJECTION) return c->projection;
    if (c->matrix_mode == GL_TEXTURE) return c->unit[c->active].matrix;
    return c->modelview;
}

namespace {

inline es1_context *ctx() { return gles_es1; }

float clamp01(float v) { return v > 0 ? v < 1 ? v : 1 : 0; }

void copy4(float *to, const float *from) { std::memcpy(to, from, 4 * sizeof(float)); }

// ---- matrices ----
void matrix_changed(es1_context *c) {
    touch(c, c->matrix_mode == GL_TEXTURE ? kTexMatrices : kMatrices);
}

Mat4 &top(es1_context *c) {
    MatrixStack &s = current_stack(c);
    return s.m[s.top];
}

void multiply(const Mat4 &m) {
    es1_context *c = ctx();
    top(c) = mul(top(c), m);
    matrix_changed(c);
}

// ---- color material ----
// With GL_COLOR_MATERIAL the ambient and diffuse material follow the current colour, and keep it after.
void track_color(es1_context *c) {
    if (!c->color_material) return;
    copy4(c->material.ambient, c->color);
    copy4(c->material.diffuse, c->color);
    touch(c, kLighting);
}

// ---- textures ----
Texture &texture(es1_context *c, GLuint name) { return c->share->textures[name]; }

void texture_changed(es1_context *c) {
    c->share->version++;
    c->key_dirty = true;
}

BaseFormat base_of(GLenum internalformat) {
    switch (internalformat) {
    case GL_ALPHA: case 0x803C /* ALPHA8 */: return kAlpha;
    case GL_LUMINANCE: case 0x8040 /* LUMINANCE8 */: return kLuminance;
    case GL_LUMINANCE_ALPHA: case 0x8045 /* LUMINANCE8_ALPHA8 */: return kLuminanceAlpha;
    case GL_RGB: case 0x8D62 /* RGB565 */: case 0x8051 /* RGB8 */:
    case 0x8D64 /* ETC1_RGB8 */: case 0x8C00: case 0x8C01 /* PVRTC RGB */:
    case 0x83F0 /* S3TC RGB */: return kRGB;
    default: return kRGBA;
    }
}

// A level of the texture bound at `target` has an image (none when a side is 0).
void image_specified(es1_context *c, GLenum target, GLint level, GLenum internalformat, GLsizei w, GLsizei h) {
    if (target != GL_TEXTURE_2D || level < 0 || level > 31) return;
    Texture &t = texture(c, c->unit[c->active].bound);
    if (w <= 0 || h <= 0) {
        t.levels &= ~(1u << level);
        if (!level) t.width = t.height = 0;
    } else {
        t.levels |= 1u << level;
        if (!level) {
            t.width = w;
            t.height = h;
        }
        t.base = base_of(internalformat);
    }
    texture_changed(c);
}

// GL_GENERATE_MIPMAP: a new level 0 makes the other levels.
void regenerate(es1_context *c, GLenum target) {
    if (target != GL_TEXTURE_2D) return;
    Texture &t = texture(c, c->unit[c->active].bound);
    if (!t.generate_mipmap || !(t.levels & 1)) return;
    glGenerateMipmap(GL_TEXTURE_2D);
    t.levels = ~0u;
    texture_changed(c);
}

// The texture parameters ES 3 does not have or that completeness needs. True: nothing for the host.
bool tex_parameter(es1_context *c, GLenum target, GLenum pname, GLint value) {
    if (pname == GL_GENERATE_MIPMAP) {
        if (target == GL_TEXTURE_2D) texture(c, c->unit[c->active].bound).generate_mipmap = value != 0;
        return true;
    }
    if (pname == GL_TEXTURE_CROP_RECT_OES) return true;   // the bridge keeps it (es1_DrawTexf)
    if (pname == GL_TEXTURE_MIN_FILTER && target == GL_TEXTURE_2D) {
        switch (value) {
        case GL_NEAREST: case GL_LINEAR: case GL_NEAREST_MIPMAP_NEAREST: case GL_NEAREST_MIPMAP_LINEAR:
        case GL_LINEAR_MIPMAP_NEAREST: case GL_LINEAR_MIPMAP_LINEAR:
            texture(c, c->unit[c->active].bound).min_filter = value;
            texture_changed(c);
            break;
        default: break;   // the host reports it
        }
    }
    return false;
}

// ---- enables ----
void set_cap(GLenum cap, bool on) {
    es1_context *c = ctx();
    auto flag = [&](bool &f) {
        if (f != on) {
            f = on;
            c->key_dirty = true;
        }
    };
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + kLights) {
        flag(c->light[cap - GL_LIGHT0].on);
        return;
    }
    if (cap >= GL_CLIP_PLANE0 && cap < GL_CLIP_PLANE0 + kPlanes) {
        const unsigned bit = 1u << (cap - GL_CLIP_PLANE0);
        const unsigned now = on ? c->clip_on | bit : c->clip_on & ~bit;
        if (now != c->clip_on) c->key_dirty = true;
        c->clip_on = now;
        return;
    }
    switch (cap) {
    case GL_TEXTURE_2D: flag(c->unit[c->active].enabled_2d); break;
    case GL_ALPHA_TEST: flag(c->alpha_test); break;
    case GL_LIGHTING: flag(c->lighting); break;
    case GL_FOG: flag(c->fog); break;
    case GL_COLOR_MATERIAL:
        flag(c->color_material);
        track_color(c);
        break;
    case GL_NORMALIZE: flag(c->normalize); break;
    case GL_RESCALE_NORMAL: flag(c->rescale); break;
    case GL_POINT_SMOOTH: flag(c->point_smooth); break;
    case GL_POINT_SPRITE_OES: flag(c->point_sprite); break;
    case GL_LINE_SMOOTH:
        if (on) missing("GL_LINE_SMOOTH (lines are not antialiased)", cap);
        c->line_smooth = on;
        break;
    case GL_COLOR_LOGIC_OP:
        c->logic_op = on;
        if (on && c->logic_opcode != GL_COPY) missing("glLogicOp", c->logic_opcode);
        break;
    case GL_MULTISAMPLE: c->multisample = on; break;
    case GL_SAMPLE_ALPHA_TO_ONE:
        if (on) missing("GL_SAMPLE_ALPHA_TO_ONE", cap);
        c->sample_alpha_to_one = on;
        break;
    case GL_TEXTURE_CUBE_MAP_OES:
        if (on) missing("cube map textures (OES_texture_cube_map)", cap);
        break;
    case GL_TEXTURE_GEN_STR_OES:
        if (on) missing("texture coordinate generation (OES_texture_cube_map)", cap);
        break;
    // The host's own.
    case GL_BLEND: case GL_CULL_FACE: case GL_DEPTH_TEST: case GL_DITHER: case GL_POLYGON_OFFSET_FILL:
    case GL_SAMPLE_ALPHA_TO_COVERAGE: case GL_SAMPLE_COVERAGE: case GL_SCISSOR_TEST: case GL_STENCIL_TEST:
        if (on) glEnable(cap);
        else glDisable(cap);
        break;
    default: set_error(c, GL_INVALID_ENUM);
    }
}

// 1 or 0 for a capability the layer keeps, -1 for the host's and unknown ones.
int own_cap(es1_context *c, GLenum cap) {
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + kLights) return c->light[cap - GL_LIGHT0].on;
    if (cap >= GL_CLIP_PLANE0 && cap < GL_CLIP_PLANE0 + kPlanes) return c->clip_on >> (cap - GL_CLIP_PLANE0) & 1;
    switch (cap) {
    case GL_TEXTURE_2D: return c->unit[c->active].enabled_2d;
    case GL_ALPHA_TEST: return c->alpha_test;
    case GL_LIGHTING: return c->lighting;
    case GL_FOG: return c->fog;
    case GL_COLOR_MATERIAL: return c->color_material;
    case GL_NORMALIZE: return c->normalize;
    case GL_RESCALE_NORMAL: return c->rescale;
    case GL_POINT_SMOOTH: return c->point_smooth;
    case GL_POINT_SPRITE_OES: return c->point_sprite;
    case GL_LINE_SMOOTH: return c->line_smooth;
    case GL_COLOR_LOGIC_OP: return c->logic_op;
    case GL_MULTISAMPLE: return c->multisample;
    case GL_SAMPLE_ALPHA_TO_ONE: return c->sample_alpha_to_one;
    case GL_TEXTURE_CUBE_MAP_OES: case GL_TEXTURE_GEN_STR_OES: return 0;
    case GL_VERTEX_ARRAY: return c->vertex.on;
    case GL_NORMAL_ARRAY: return c->normal_array.on;
    case GL_COLOR_ARRAY: return c->color_array.on;
    case GL_TEXTURE_COORD_ARRAY: return c->unit[c->client_active].array.on;
    default: return -1;
    }
}

void client_state(GLenum array, bool on) {
    es1_context *c = ctx();
    switch (array) {
    case GL_VERTEX_ARRAY: c->vertex.on = on; break;
    case GL_NORMAL_ARRAY: c->normal_array.on = on; break;
    case GL_COLOR_ARRAY: c->color_array.on = on; break;
    case GL_TEXTURE_COORD_ARRAY: c->unit[c->client_active].array.on = on; break;
    default: set_error(c, GL_INVALID_ENUM);
    }
}

void array_pointer(Array &a, GLint size, GLenum type, GLsizei stride, const void *pointer) {
    if (stride < 0) {
        set_error(ctx(), GL_INVALID_VALUE);
        return;
    }
    a.size = size;
    a.type = type;
    a.stride = stride;
    a.pointer = pointer;
}

// ---- queries ----
// How glGetIntegerv converts a value: rounded, or mapped from [-1, 1] as colours and normals are.
enum Kind { kInteger, kReal, kNormalized };

// The value of a name the layer answers itself: its count, 0 when the host is to be asked.
int query(es1_context *c, GLenum pname, double *v, Kind *kind) {
    Kind k = kInteger;
    int n = 1;
    const Unit &u = c->unit[c->active];
    const Unit &cu = c->unit[c->client_active];
    auto floats = [&](const float *f, int count, Kind what) {
        for (int i = 0; i < count; i++) v[i] = f[i];
        n = count;
        k = what;
    };
    auto stack = [&](const MatrixStack &s) {
        for (int i = 0; i < 16; i++) v[i] = s.m[s.top].m[i];
        n = 16;
        k = kReal;
    };
    const int cap = own_cap(c, pname);
    if (cap >= 0) {
        v[0] = cap;
    } else switch (pname) {
    case GL_MATRIX_MODE: v[0] = c->matrix_mode; break;
    case GL_MODELVIEW_MATRIX: stack(c->modelview); break;
    case GL_PROJECTION_MATRIX: stack(c->projection); break;
    case GL_TEXTURE_MATRIX: stack(u.matrix); break;
    case GL_MODELVIEW_STACK_DEPTH: v[0] = c->modelview.top + 1; break;
    case GL_PROJECTION_STACK_DEPTH: v[0] = c->projection.top + 1; break;
    case GL_TEXTURE_STACK_DEPTH: v[0] = u.matrix.top + 1; break;
    case GL_MAX_MODELVIEW_STACK_DEPTH: v[0] = kModelviewDepth; break;
    case GL_MAX_PROJECTION_STACK_DEPTH: v[0] = kProjectionDepth; break;
    case GL_MAX_TEXTURE_STACK_DEPTH: v[0] = kTextureDepth; break;
    case GL_MAX_TEXTURE_UNITS: v[0] = kUnits; break;
    case GL_MAX_LIGHTS: v[0] = kLights; break;
    case GL_MAX_CLIP_PLANES: v[0] = kPlanes; break;
    case GL_ACTIVE_TEXTURE: v[0] = GL_TEXTURE0 + c->active; break;
    case GL_CLIENT_ACTIVE_TEXTURE: v[0] = GL_TEXTURE0 + c->client_active; break;
    case GL_TEXTURE_BINDING_2D: v[0] = u.bound; break;
    case GL_TEXTURE_BINDING_CUBE_MAP_OES: v[0] = 0; break;
    case GL_CURRENT_COLOR: floats(c->color, 4, kNormalized); break;
    case GL_CURRENT_NORMAL: floats(c->normal, 3, kNormalized); break;
    case GL_CURRENT_TEXTURE_COORDS: floats(u.texcoord, 4, kReal); break;
    case GL_VERTEX_ARRAY_SIZE: v[0] = c->vertex.size; break;
    case GL_VERTEX_ARRAY_TYPE: v[0] = c->vertex.type; break;
    case GL_VERTEX_ARRAY_STRIDE: v[0] = c->vertex.stride; break;
    case GL_NORMAL_ARRAY_TYPE: v[0] = c->normal_array.type; break;
    case GL_NORMAL_ARRAY_STRIDE: v[0] = c->normal_array.stride; break;
    case GL_COLOR_ARRAY_SIZE: v[0] = c->color_array.size; break;
    case GL_COLOR_ARRAY_TYPE: v[0] = c->color_array.type; break;
    case GL_COLOR_ARRAY_STRIDE: v[0] = c->color_array.stride; break;
    case GL_TEXTURE_COORD_ARRAY_SIZE: v[0] = cu.array.size; break;
    case GL_TEXTURE_COORD_ARRAY_TYPE: v[0] = cu.array.type; break;
    case GL_TEXTURE_COORD_ARRAY_STRIDE: v[0] = cu.array.stride; break;
    case GL_VERTEX_ARRAY_BUFFER_BINDING: case GL_NORMAL_ARRAY_BUFFER_BINDING: case GL_COLOR_ARRAY_BUFFER_BINDING:
    case GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING: v[0] = 0; break;
    case GL_SHADE_MODEL: v[0] = c->shade_model; break;
    case GL_LIGHT_MODEL_AMBIENT: floats(c->scene_ambient, 4, kNormalized); break;
    case GL_LIGHT_MODEL_TWO_SIDE: v[0] = c->two_side; break;
    case GL_FOG_MODE: v[0] = c->fog_mode; break;
    case GL_FOG_DENSITY: floats(&c->fog_density, 1, kReal); break;
    case GL_FOG_START: floats(&c->fog_start, 1, kReal); break;
    case GL_FOG_END: floats(&c->fog_end, 1, kReal); break;
    case GL_FOG_COLOR: floats(c->fog_color, 4, kNormalized); break;
    case GL_ALPHA_TEST_FUNC: v[0] = c->alpha_func; break;
    case GL_ALPHA_TEST_REF: floats(&c->alpha_ref, 1, kNormalized); break;
    case GL_POINT_SIZE: floats(&c->point_size, 1, kReal); break;
    case GL_POINT_SIZE_MIN: floats(&c->point_min, 1, kReal); break;
    case GL_POINT_SIZE_MAX: floats(&c->point_max, 1, kReal); break;
    case GL_POINT_FADE_THRESHOLD_SIZE: floats(&c->point_fade, 1, kReal); break;
    case GL_POINT_DISTANCE_ATTENUATION: floats(c->point_attenuation, 3, kReal); break;
    case GL_LOGIC_OP_MODE: v[0] = c->logic_opcode; break;
    case GL_POINT_SMOOTH_HINT: case GL_LINE_SMOOTH_HINT: case GL_PERSPECTIVE_CORRECTION_HINT: case GL_FOG_HINT:
        v[0] = GL_DONT_CARE;
        break;
    case GL_SMOOTH_POINT_SIZE_RANGE: case GL_SMOOTH_LINE_WIDTH_RANGE: {
        float r[2] = {1, 1};
        glGetFloatv(pname == GL_SMOOTH_POINT_SIZE_RANGE ? GL_ALIASED_POINT_SIZE_RANGE : GL_ALIASED_LINE_WIDTH_RANGE, r);
        floats(r, 2, kReal);
        break;
    }
    case GL_CURRENT_PROGRAM: case GL_ARRAY_BUFFER_BINDING: case GL_ELEMENT_ARRAY_BUFFER_BINDING: v[0] = 0; break;
    default: return 0;
    }
    *kind = k;
    return n;
}

// ES 1.1's names that ES 3 spells differently.
GLenum host_name(GLenum pname) {
    return pname == GL_BLEND_SRC ? GL_BLEND_SRC_RGB : pname == GL_BLEND_DST ? GL_BLEND_DST_RGB : pname;
}

GLint to_int(double v, Kind k) {
    if (k == kNormalized) v = (4294967295.0 * v - 1) / 2;
    return static_cast<GLint>(std::llround(std::max(-2147483648.0, std::min(2147483647.0, v))));
}

// ---- lights and materials ----
bool light_index(GLenum light, int *i) {
    if (light < GL_LIGHT0 || light >= GL_LIGHT0 + kLights) {
        set_error(ctx(), GL_INVALID_ENUM);
        return false;
    }
    *i = static_cast<int>(light - GL_LIGHT0);
    return true;
}

void light_param(GLenum light, GLenum pname, const float *p, bool vector) {
    es1_context *c = ctx();
    int i;
    if (!light_index(light, &i)) return;
    Light &l = c->light[i];
    const bool was_positional = l.position[3] != 0, was_spot = l.cutoff != 180;
    const Mat4 &mv = c->modelview.m[c->modelview.top];
    switch (pname) {
    case GL_AMBIENT: case GL_DIFFUSE: case GL_SPECULAR: case GL_POSITION: case GL_SPOT_DIRECTION:
        if (!vector) return set_error(c, GL_INVALID_ENUM);
        if (pname == GL_AMBIENT) copy4(l.ambient, p);
        else if (pname == GL_DIFFUSE) copy4(l.diffuse, p);
        else if (pname == GL_SPECULAR) copy4(l.specular, p);
        else if (pname == GL_POSITION) transform(mv, p, l.position);
        else
            for (int r = 0; r < 3; r++) l.direction[r] = mv.m[r] * p[0] + mv.m[4 + r] * p[1] + mv.m[8 + r] * p[2];
        break;
    case GL_SPOT_EXPONENT:
        if (!(p[0] >= 0 && p[0] <= 128)) return set_error(c, GL_INVALID_VALUE);
        l.exponent = p[0];
        break;
    case GL_SPOT_CUTOFF:
        if (!(p[0] == 180 || (p[0] >= 0 && p[0] <= 90))) return set_error(c, GL_INVALID_VALUE);
        l.cutoff = p[0];
        break;
    case GL_CONSTANT_ATTENUATION: case GL_LINEAR_ATTENUATION: case GL_QUADRATIC_ATTENUATION:
        if (!(p[0] >= 0)) return set_error(c, GL_INVALID_VALUE);
        l.attenuation[pname - GL_CONSTANT_ATTENUATION] = p[0];
        break;
    default: return set_error(c, GL_INVALID_ENUM);
    }
    if (was_positional != (l.position[3] != 0) || was_spot != (l.cutoff != 180)) c->key_dirty = true;
    touch(c, kLighting);
}

void material_param(GLenum face, GLenum pname, const float *p, bool vector) {
    es1_context *c = ctx();
    Material &m = c->material;
    if (face != GL_FRONT_AND_BACK) return set_error(c, GL_INVALID_ENUM);
    if (pname == GL_SHININESS) {
        if (!(p[0] >= 0 && p[0] <= 128)) return set_error(c, GL_INVALID_VALUE);
        m.shininess = p[0];
    } else {
        if (!vector) return set_error(c, GL_INVALID_ENUM);
        switch (pname) {
        case GL_AMBIENT: copy4(m.ambient, p); break;
        case GL_DIFFUSE: copy4(m.diffuse, p); break;
        case GL_AMBIENT_AND_DIFFUSE: copy4(m.ambient, p); copy4(m.diffuse, p); break;
        case GL_SPECULAR: copy4(m.specular, p); break;
        case GL_EMISSION: copy4(m.emission, p); break;
        default: return set_error(c, GL_INVALID_ENUM);
        }
        track_color(c);
    }
    touch(c, kLighting);
}

void light_model(GLenum pname, const float *p, bool vector) {
    es1_context *c = ctx();
    if (pname == GL_LIGHT_MODEL_TWO_SIDE) {
        const bool on = p[0] != 0;
        if (on != c->two_side) c->key_dirty = true;
        c->two_side = on;
    } else if (pname == GL_LIGHT_MODEL_AMBIENT && vector) {
        copy4(c->scene_ambient, p);
        touch(c, kLighting);
    } else {
        set_error(c, GL_INVALID_ENUM);
    }
}

void fog_param(GLenum pname, const float *p, bool vector) {
    es1_context *c = ctx();
    switch (pname) {
    case GL_FOG_MODE: {
        const GLenum mode = static_cast<GLenum>(p[0]);
        if (mode != GL_LINEAR && mode != GL_EXP && mode != GL_EXP2) return set_error(c, GL_INVALID_ENUM);
        if (mode != c->fog_mode) c->key_dirty = true;
        c->fog_mode = mode;
        break;
    }
    case GL_FOG_DENSITY:
        if (!(p[0] >= 0)) return set_error(c, GL_INVALID_VALUE);
        c->fog_density = p[0];
        break;
    case GL_FOG_START: c->fog_start = p[0]; break;
    case GL_FOG_END: c->fog_end = p[0]; break;
    case GL_FOG_COLOR:
        if (!vector) return set_error(c, GL_INVALID_ENUM);
        for (int i = 0; i < 4; i++) c->fog_color[i] = clamp01(p[i]);
        break;
    default: return set_error(c, GL_INVALID_ENUM);
    }
    touch(c, kFogState);
}

void point_param(GLenum pname, const float *p, bool vector) {
    es1_context *c = ctx();
    if (pname == GL_POINT_DISTANCE_ATTENUATION) {
        if (!vector) return set_error(c, GL_INVALID_ENUM);
        std::memcpy(c->point_attenuation, p, sizeof c->point_attenuation);
        c->key_dirty = true;
    } else {
        if (pname != GL_POINT_SIZE_MIN && pname != GL_POINT_SIZE_MAX && pname != GL_POINT_FADE_THRESHOLD_SIZE)
            return set_error(c, GL_INVALID_ENUM);
        if (!(p[0] >= 0)) return set_error(c, GL_INVALID_VALUE);
        (pname == GL_POINT_SIZE_MIN ? c->point_min : pname == GL_POINT_SIZE_MAX ? c->point_max : c->point_fade) = p[0];
    }
    touch(c, kPoints);
}

// ---- texture environment ----
bool source_ok(GLenum s) {
    return s == GL_TEXTURE || s == GL_CONSTANT || s == GL_PRIMARY_COLOR || s == GL_PREVIOUS ||
           (s >= GL_TEXTURE0 && s < GL_TEXTURE0 + kUnits);   // OES_texture_env_crossbar
}

void tex_env(GLenum target, GLenum pname, const float *p, bool vector) {
    es1_context *c = ctx();
    Env &e = c->unit[c->active].env;
    const GLenum value = static_cast<GLenum>(p[0]);
    if (target == GL_POINT_SPRITE_OES) {
        if (pname != GL_COORD_REPLACE_OES) return set_error(c, GL_INVALID_ENUM);
        if (e.coord_replace != (p[0] != 0)) c->key_dirty = true;
        e.coord_replace = p[0] != 0;
        return;
    }
    if (target == 0x8500 /* TEXTURE_FILTER_CONTROL_EXT */) {
        if (pname != 0x8501 /* TEXTURE_LOD_BIAS_EXT */) return set_error(c, GL_INVALID_ENUM);
        if ((e.lod_bias != 0) != (p[0] != 0)) c->key_dirty = true;
        e.lod_bias = p[0];
        touch(c, kEnvState);
        return;
    }
    if (target != GL_TEXTURE_ENV) return set_error(c, GL_INVALID_ENUM);
    if (pname == GL_TEXTURE_ENV_COLOR) {
        if (!vector) return set_error(c, GL_INVALID_ENUM);
        for (int i = 0; i < 4; i++) e.color[i] = clamp01(p[i]);
        touch(c, kEnvState);
        return;
    }
    if (pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE) {
        if (p[0] != 1 && p[0] != 2 && p[0] != 4) return set_error(c, GL_INVALID_VALUE);
        (pname == GL_RGB_SCALE ? e.rgb_scale : e.alpha_scale) = p[0];
        touch(c, kEnvState);
        return;
    }
    GLenum *field = nullptr;
    bool ok = false;
    switch (pname) {
    case GL_TEXTURE_ENV_MODE:
        field = &e.mode;
        ok = value == GL_MODULATE || value == GL_REPLACE || value == GL_DECAL || value == GL_BLEND ||
             value == GL_ADD || value == GL_COMBINE;
        break;
    case GL_COMBINE_RGB:
    case GL_COMBINE_ALPHA:
        field = pname == GL_COMBINE_RGB ? &e.combine_rgb : &e.combine_alpha;
        ok = value == GL_REPLACE || value == GL_MODULATE || value == GL_ADD || value == GL_ADD_SIGNED ||
             value == GL_INTERPOLATE || value == GL_SUBTRACT ||
             (pname == GL_COMBINE_RGB && (value == GL_DOT3_RGB || value == GL_DOT3_RGBA));
        break;
    case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB:
        field = &e.src_rgb[pname - GL_SRC0_RGB];
        ok = source_ok(value);
        break;
    case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
        field = &e.src_alpha[pname - GL_SRC0_ALPHA];
        ok = source_ok(value);
        break;
    case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
        field = &e.operand_rgb[pname - GL_OPERAND0_RGB];
        ok = value == GL_SRC_COLOR || value == GL_ONE_MINUS_SRC_COLOR || value == GL_SRC_ALPHA ||
             value == GL_ONE_MINUS_SRC_ALPHA;
        break;
    case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
        field = &e.operand_alpha[pname - GL_OPERAND0_ALPHA];
        ok = value == GL_SRC_ALPHA || value == GL_ONE_MINUS_SRC_ALPHA;
        break;
    default: break;
    }
    if (!field || !ok) return set_error(c, GL_INVALID_ENUM);
    if (*field != value) c->key_dirty = true;
    *field = value;
}

// The value glGetTexEnv reads; its count, 0 for a bad name.
int tex_env_get(GLenum target, GLenum pname, float *v, Kind *kind) {
    es1_context *c = ctx();
    const Env &e = c->unit[c->active].env;
    *kind = kInteger;
    if (target == GL_POINT_SPRITE_OES && pname == GL_COORD_REPLACE_OES) return v[0] = e.coord_replace, 1;
    if (target == 0x8500 && pname == 0x8501) return *kind = kReal, v[0] = e.lod_bias, 1;
    if (target == GL_TEXTURE_ENV) {
        switch (pname) {
        case GL_TEXTURE_ENV_MODE: return v[0] = e.mode, 1;
        case GL_TEXTURE_ENV_COLOR: return *kind = kNormalized, copy4(v, e.color), 4;
        case GL_RGB_SCALE: return *kind = kReal, v[0] = e.rgb_scale, 1;
        case GL_ALPHA_SCALE: return *kind = kReal, v[0] = e.alpha_scale, 1;
        case GL_COMBINE_RGB: return v[0] = e.combine_rgb, 1;
        case GL_COMBINE_ALPHA: return v[0] = e.combine_alpha, 1;
        case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB: return v[0] = e.src_rgb[pname - GL_SRC0_RGB], 1;
        case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
            return v[0] = e.src_alpha[pname - GL_SRC0_ALPHA], 1;
        case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
            return v[0] = e.operand_rgb[pname - GL_OPERAND0_RGB], 1;
        case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
            return v[0] = e.operand_alpha[pname - GL_OPERAND0_ALPHA], 1;
        default: break;
        }
    }
    set_error(c, GL_INVALID_ENUM);
    return 0;
}

}  // namespace
}  // namespace es1

using namespace es1;

extern "C" {

es1_share *es1_share_new(void) { return new es1_share; }
void es1_share_free(es1_share *share) { delete share; }

void *es1_proc(const char *name) {
    static const struct {
        const char *name;
        void *core;
    } map[] = {
#define ES1_OES(n) {#n "OES", reinterpret_cast<void *>(&n)}
        ES1_OES(glIsFramebuffer), ES1_OES(glIsRenderbuffer), ES1_OES(glGenFramebuffers),
        ES1_OES(glBindFramebuffer), ES1_OES(glFramebufferTexture2D), ES1_OES(glGenRenderbuffers),
        ES1_OES(glBindRenderbuffer), ES1_OES(glRenderbufferStorage), ES1_OES(glFramebufferRenderbuffer),
        ES1_OES(glCheckFramebufferStatus), ES1_OES(glDeleteFramebuffers), ES1_OES(glDeleteRenderbuffers),
        ES1_OES(glGetRenderbufferParameteriv), ES1_OES(glGetFramebufferAttachmentParameteriv),
        ES1_OES(glBlendEquation), ES1_OES(glBlendEquationSeparate), ES1_OES(glBlendFuncSeparate),
#undef ES1_OES
        {"glGenerateMipmapOES", reinterpret_cast<void *>(&es1_GenerateMipmap)},
    };
    for (const auto &e : map)
        if (!std::strcmp(e.name, name)) return e.core;
    return nullptr;
}

// ---- matrices ----
void es1_MatrixMode(GLenum mode) {
    es1_context *c = ctx();
    if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) {
        if (mode == 0x8840 /* MATRIX_PALETTE_OES */) missing("matrix palette outside the bridge", mode);
        return set_error(c, GL_INVALID_ENUM);
    }
    c->matrix_mode = mode;
}

void es1_LoadIdentity(void) {
    es1_context *c = ctx();
    identity(top(c));
    matrix_changed(c);
}

void es1_LoadMatrixf(const GLfloat *m) {
    es1_context *c = ctx();
    std::memcpy(top(c).m, m, sizeof(Mat4));
    matrix_changed(c);
}

void es1_MultMatrixf(const GLfloat *m) {
    Mat4 r;
    std::memcpy(r.m, m, sizeof r.m);
    multiply(r);
}

void es1_PushMatrix(void) {
    es1_context *c = ctx();
    MatrixStack &s = current_stack(c);
    // The slack above the reported depth is the bridge's (es1_internal.h).
    if (s.top + 1 >= s.limit + kStackSlack) return set_error(c, GL_STACK_OVERFLOW);
    s.m[s.top + 1] = s.m[s.top];
    s.top++;
}

void es1_PopMatrix(void) {
    es1_context *c = ctx();
    MatrixStack &s = current_stack(c);
    if (s.top == 0) return set_error(c, GL_STACK_UNDERFLOW);
    s.top--;
    matrix_changed(c);
}

void es1_Translatef(GLfloat x, GLfloat y, GLfloat z) {
    Mat4 m;
    identity(m);
    m.m[12] = x;
    m.m[13] = y;
    m.m[14] = z;
    multiply(m);
}

void es1_Scalef(GLfloat x, GLfloat y, GLfloat z) {
    Mat4 m;
    identity(m);
    m.m[0] = x;
    m.m[5] = y;
    m.m[10] = z;
    multiply(m);
}

void es1_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len == 0) return;
    x /= len;
    y /= len;
    z /= len;
    const float a = angle * 3.14159265358979323846f / 180, s = std::sin(a), co = std::cos(a), t = 1 - co;
    Mat4 m = {{x * x * t + co, y * x * t + z * s, x * z * t - y * s, 0,
               x * y * t - z * s, y * y * t + co, y * z * t + x * s, 0,
               x * z * t + y * s, y * z * t - x * s, z * z * t + co, 0,
               0, 0, 0, 1}};
    multiply(m);
}

void es1_Orthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {
    if (l == r || b == t || n == f) return set_error(ctx(), GL_INVALID_VALUE);
    Mat4 m = {{2 / (r - l), 0, 0, 0, 0, 2 / (t - b), 0, 0, 0, 0, -2 / (f - n), 0,
               -(r + l) / (r - l), -(t + b) / (t - b), -(f + n) / (f - n), 1}};
    multiply(m);
}

void es1_Frustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {
    if (l == r || b == t || n == f || n <= 0 || f <= 0) return set_error(ctx(), GL_INVALID_VALUE);
    Mat4 m = {{2 * n / (r - l), 0, 0, 0, 0, 2 * n / (t - b), 0, 0,
               (r + l) / (r - l), (t + b) / (t - b), -(f + n) / (f - n), -1, 0, 0, -2 * f * n / (f - n), 0}};
    multiply(m);
}

// ---- current values and arrays ----
void es1_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    es1_context *c = ctx();
    c->color[0] = r;
    c->color[1] = g;
    c->color[2] = b;
    c->color[3] = a;
    track_color(c);
}

void es1_Color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
    es1_Color4f(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}

void es1_Normal3f(GLfloat x, GLfloat y, GLfloat z) {
    es1_context *c = ctx();
    c->normal[0] = x;
    c->normal[1] = y;
    c->normal[2] = z;
}

void es1_MultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    es1_context *c = ctx();
    if (target < GL_TEXTURE0 || target >= GL_TEXTURE0 + kUnits) return set_error(c, GL_INVALID_ENUM);
    float *to = c->unit[target - GL_TEXTURE0].texcoord;
    to[0] = s;
    to[1] = t;
    to[2] = r;
    to[3] = q;
}

void es1_EnableClientState(GLenum array) { client_state(array, true); }
void es1_DisableClientState(GLenum array) { client_state(array, false); }

void es1_ClientActiveTexture(GLenum texture) {
    es1_context *c = ctx();
    if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + kUnits) return set_error(c, GL_INVALID_ENUM);
    c->client_active = static_cast<int>(texture - GL_TEXTURE0);
}

void es1_VertexPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
    array_pointer(ctx()->vertex, size, type, stride, pointer);
}
void es1_ColorPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
    array_pointer(ctx()->color_array, size, type, stride, pointer);
}
void es1_NormalPointer(GLenum type, GLsizei stride, const void *pointer) {
    array_pointer(ctx()->normal_array, 3, type, stride, pointer);
}
void es1_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
    es1_context *c = ctx();
    array_pointer(c->unit[c->client_active].array, size, type, stride, pointer);
}

// ---- lighting, fog, alpha, points, clip planes ----
void es1_Lightf(GLenum light, GLenum pname, GLfloat param) { light_param(light, pname, &param, false); }
void es1_Lightfv(GLenum light, GLenum pname, const GLfloat *params) { light_param(light, pname, params, true); }
void es1_Materialf(GLenum face, GLenum pname, GLfloat param) { material_param(face, pname, &param, false); }
void es1_Materialfv(GLenum face, GLenum pname, const GLfloat *params) { material_param(face, pname, params, true); }
void es1_LightModelf(GLenum pname, GLfloat param) { light_model(pname, &param, false); }
void es1_LightModelfv(GLenum pname, const GLfloat *params) { light_model(pname, params, true); }

void es1_GetLightfv(GLenum light, GLenum pname, GLfloat *params) {
    int i;
    if (!light_index(light, &i)) return;
    const Light &l = ctx()->light[i];
    switch (pname) {
    case GL_AMBIENT: copy4(params, l.ambient); break;
    case GL_DIFFUSE: copy4(params, l.diffuse); break;
    case GL_SPECULAR: copy4(params, l.specular); break;
    case GL_POSITION: copy4(params, l.position); break;
    case GL_SPOT_DIRECTION: std::memcpy(params, l.direction, sizeof l.direction); break;
    case GL_SPOT_EXPONENT: params[0] = l.exponent; break;
    case GL_SPOT_CUTOFF: params[0] = l.cutoff; break;
    case GL_CONSTANT_ATTENUATION: case GL_LINEAR_ATTENUATION: case GL_QUADRATIC_ATTENUATION:
        params[0] = l.attenuation[pname - GL_CONSTANT_ATTENUATION];
        break;
    default: set_error(ctx(), GL_INVALID_ENUM);
    }
}

void es1_GetMaterialfv(GLenum face, GLenum pname, GLfloat *params) {
    const Material &m = ctx()->material;
    if (face != GL_FRONT && face != GL_BACK) return set_error(ctx(), GL_INVALID_ENUM);
    switch (pname) {
    case GL_AMBIENT: copy4(params, m.ambient); break;
    case GL_DIFFUSE: copy4(params, m.diffuse); break;
    case GL_SPECULAR: copy4(params, m.specular); break;
    case GL_EMISSION: copy4(params, m.emission); break;
    case GL_SHININESS: params[0] = m.shininess; break;
    default: set_error(ctx(), GL_INVALID_ENUM);
    }
}

void es1_ShadeModel(GLenum mode) {
    es1_context *c = ctx();
    if (mode != GL_FLAT && mode != GL_SMOOTH) return set_error(c, GL_INVALID_ENUM);
    if (mode != c->shade_model) c->key_dirty = true;
    c->shade_model = mode;
}

void es1_Fogf(GLenum pname, GLfloat param) { fog_param(pname, &param, false); }
void es1_Fogfv(GLenum pname, const GLfloat *params) { fog_param(pname, params, true); }

void es1_AlphaFunc(GLenum func, GLfloat ref) {
    es1_context *c = ctx();
    if (func < GL_NEVER || func > GL_ALWAYS) return set_error(c, GL_INVALID_ENUM);
    if (func != c->alpha_func) c->key_dirty = true;
    c->alpha_func = func;
    c->alpha_ref = clamp01(ref);
    touch(c, kFragment);
}

void es1_PointSize(GLfloat size) {
    es1_context *c = ctx();
    if (!(size > 0)) return set_error(c, GL_INVALID_VALUE);
    c->point_size = size;
    touch(c, kPoints);
}

void es1_PointParameterf(GLenum pname, GLfloat param) { point_param(pname, &param, false); }
void es1_PointParameterfv(GLenum pname, const GLfloat *params) { point_param(pname, params, true); }

void es1_ClipPlanef(GLenum plane, const GLfloat *equation) {
    es1_context *c = ctx();
    if (plane < GL_CLIP_PLANE0 || plane >= GL_CLIP_PLANE0 + kPlanes) return set_error(c, GL_INVALID_ENUM);
    float *to = c->plane[plane - GL_CLIP_PLANE0];
    Mat4 inv;
    if (!invert(c->modelview.m[c->modelview.top], inv)) identity(inv);
    for (int k = 0; k < 4; k++)     // the equation as a row vector times the inverse: eye coordinates
        to[k] = equation[0] * inv.m[k * 4] + equation[1] * inv.m[k * 4 + 1] + equation[2] * inv.m[k * 4 + 2] +
                equation[3] * inv.m[k * 4 + 3];
    touch(c, kClip);
}

void es1_GetClipPlanef(GLenum plane, GLfloat *equation) {
    es1_context *c = ctx();
    if (plane < GL_CLIP_PLANE0 || plane >= GL_CLIP_PLANE0 + kPlanes) return set_error(c, GL_INVALID_ENUM);
    copy4(equation, c->plane[plane - GL_CLIP_PLANE0]);
}

void es1_LogicOp(GLenum opcode) {
    es1_context *c = ctx();
    if (opcode < GL_CLEAR || opcode > GL_SET) return set_error(c, GL_INVALID_ENUM);
    c->logic_opcode = opcode;
    if (c->logic_op && opcode != GL_COPY) missing("glLogicOp", opcode);
}

// ---- texture environment ----
void es1_TexEnvf(GLenum target, GLenum pname, GLfloat param) { tex_env(target, pname, &param, false); }
void es1_TexEnvfv(GLenum target, GLenum pname, const GLfloat *params) { tex_env(target, pname, params, true); }

void es1_TexEnviv(GLenum target, GLenum pname, const GLint *params) {
    float f[4] = {static_cast<float>(params[0]), 0, 0, 0};
    if (pname == GL_TEXTURE_ENV_COLOR)    // integer colours map to [-1, 1]
        for (int i = 0; i < 4; i++) f[i] = static_cast<float>((2.0 * params[i] + 1) / 4294967295.0);
    tex_env(target, pname, f, true);
}

void es1_GetTexEnvfv(GLenum target, GLenum pname, GLfloat *params) {
    Kind kind;
    float v[4];
    const int n = tex_env_get(target, pname, v, &kind);
    for (int i = 0; i < n; i++) params[i] = v[i];
}

void es1_GetTexEnviv(GLenum target, GLenum pname, GLint *params) {
    Kind kind;
    float v[4];
    const int n = tex_env_get(target, pname, v, &kind);
    for (int i = 0; i < n; i++) params[i] = to_int(v[i], kind);
}

// ---- enables and queries ----
void es1_Enable(GLenum cap) { set_cap(cap, true); }
void es1_Disable(GLenum cap) { set_cap(cap, false); }

GLboolean es1_IsEnabled(GLenum cap) {
    const int own = own_cap(ctx(), cap);
    return own >= 0 ? static_cast<GLboolean>(own) : glIsEnabled(cap);
}

GLenum es1_GetError(void) {
    es1_context *c = ctx();
    const GLenum e = c->error;
    if (e == GL_NO_ERROR) return glGetError();   // the host's, from the calls passed to it
    c->error = GL_NO_ERROR;
    return e;
}

void es1_GetFloatv(GLenum pname, GLfloat *data) {
    pname = host_name(pname);
    double v[16];
    Kind kind;
    const int n = query(ctx(), pname, v, &kind);
    if (!n) return glGetFloatv(pname, data);
    for (int i = 0; i < n; i++) data[i] = static_cast<GLfloat>(v[i]);
}

void es1_GetIntegerv(GLenum pname, GLint *data) {
    pname = host_name(pname);
    double v[16];
    Kind kind;
    const int n = query(ctx(), pname, v, &kind);
    if (!n) return glGetIntegerv(pname, data);
    for (int i = 0; i < n; i++) data[i] = to_int(v[i], kind);
}

void es1_GetBooleanv(GLenum pname, GLboolean *data) {
    pname = host_name(pname);
    double v[16];
    Kind kind;
    const int n = query(ctx(), pname, v, &kind);
    if (!n) return glGetBooleanv(pname, data);
    for (int i = 0; i < n; i++) data[i] = v[i] != 0;
}

const GLubyte *es1_GetString(GLenum name) {
    if (name == GL_VERSION) return reinterpret_cast<const GLubyte *>("OpenGL ES-CM 1.1 (on OpenGL ES 3)");
    if (name != GL_EXTENSIONS) return glGetString(name);
    static std::string extensions;   // the host's, for its texture formats, and what ES 3 made core
    if (extensions.empty()) {
        const char *host = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        extensions = host ? host : "";
        extensions += " GL_OES_framebuffer_object GL_OES_read_format GL_OES_point_sprite GL_OES_point_size_array"
                      " GL_OES_draw_texture GL_OES_matrix_palette";
    }
    return reinterpret_cast<const GLubyte *>(extensions.c_str());
}

// ---- textures ----
void es1_ActiveTexture(GLenum texture) {
    es1_context *c = ctx();
    if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + kUnits) return set_error(c, GL_INVALID_ENUM);
    c->active = static_cast<int>(texture - GL_TEXTURE0);
    glActiveTexture(texture);
}

void es1_BindTexture(GLenum target, GLuint name) {
    es1_context *c = ctx();
    if (target == GL_TEXTURE_2D) {
        if (c->unit[c->active].bound != name) c->key_dirty = true;
        c->unit[c->active].bound = name;
    }
    glBindTexture(target, name);
}

void es1_DeleteTextures(GLsizei n, const GLuint *textures) {
    es1_context *c = ctx();
    for (GLsizei i = 0; i < n; i++) {
        if (!textures[i]) continue;
        for (Unit &u : c->unit)
            if (u.bound == textures[i]) u.bound = 0;
        c->share->textures.erase(textures[i]);
    }
    texture_changed(c);
    glDeleteTextures(n, textures);
}

void es1_TexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border,
                    GLenum format, GLenum type, const void *pixels) {
    es1_context *c = ctx();
    glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels);
    image_specified(c, target, level, static_cast<GLenum>(internalformat), width, height);
    if (!level) regenerate(c, target);
}

void es1_TexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height,
                       GLenum format, GLenum type, const void *pixels) {
    glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, pixels);
    if (!level) regenerate(ctx(), target);
}

void es1_CompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
                              GLint border, GLsizei size, const void *data) {
    glCompressedTexImage2D(target, level, internalformat, width, height, border, size, data);
    image_specified(ctx(), target, level, internalformat, width, height);
}

void es1_CopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width,
                        GLsizei height, GLint border) {
    es1_context *c = ctx();
    glCopyTexImage2D(target, level, internalformat, x, y, width, height, border);
    image_specified(c, target, level, internalformat, width, height);
    if (!level) regenerate(c, target);
}

void es1_CopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
                           GLsizei width, GLsizei height) {
    glCopyTexSubImage2D(target, level, xoffset, yoffset, x, y, width, height);
    if (!level) regenerate(ctx(), target);
}

void es1_GenerateMipmap(GLenum target) {
    es1_context *c = ctx();
    glGenerateMipmap(target);
    if (target != GL_TEXTURE_2D) return;
    Texture &t = texture(c, c->unit[c->active].bound);
    if (t.levels & 1) t.levels = ~0u;
    texture_changed(c);
}

void es1_TexParameteri(GLenum target, GLenum pname, GLint param) {
    if (!tex_parameter(ctx(), target, pname, param)) glTexParameteri(target, pname, param);
}
void es1_TexParameterf(GLenum target, GLenum pname, GLfloat param) {
    if (!tex_parameter(ctx(), target, pname, static_cast<GLint>(param))) glTexParameterf(target, pname, param);
}
void es1_TexParameteriv(GLenum target, GLenum pname, const GLint *params) {
    if (!tex_parameter(ctx(), target, pname, params[0])) glTexParameteriv(target, pname, params);
}
void es1_TexParameterfv(GLenum target, GLenum pname, const GLfloat *params) {
    if (!tex_parameter(ctx(), target, pname, static_cast<GLint>(params[0]))) glTexParameterfv(target, pname, params);
}

void es1_GetTexParameteriv(GLenum target, GLenum pname, GLint *params) {
    if (pname == GL_GENERATE_MIPMAP && target == GL_TEXTURE_2D) {
        es1_context *c = ctx();
        params[0] = texture(c, c->unit[c->active].bound).generate_mipmap;
        return;
    }
    glGetTexParameteriv(target, pname, params);
}
void es1_GetTexParameterfv(GLenum target, GLenum pname, GLfloat *params) {
    if (pname == GL_GENERATE_MIPMAP && target == GL_TEXTURE_2D) {
        GLint v = 0;
        es1_GetTexParameteriv(target, pname, &v);
        params[0] = static_cast<GLfloat>(v);
        return;
    }
    glGetTexParameterfv(target, pname, params);
}

void es1_UseProgram(GLuint program) {
    // Not an ES 1.1 call; should one come, the next draw puts its own program back.
    ctx()->bound_program = program;
    glUseProgram(program);
}

}  // extern "C"

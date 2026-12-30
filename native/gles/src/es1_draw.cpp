/*
 * OpenGL ES 1.1 drawn with ES 3 (es1_gl.h): the shaders for the fixed function's state, their uniforms, and
 * the draws. A program is made for each combination of state that changes its text (es1::Key) and kept by the
 * context; values go in uniforms, sent to a program when they changed since it was last drawn with. Vertex
 * arrays stay client memory (vertex array object 0), as the bridge hands them over.
 *
 * Precision: highp in both shaders, which ES 3.0 guarantees for fragments too. Texture coordinates need it (a
 * 2048 texel atlas is past mediump's 10 bits of mantissa), and so do the eye distance of fog and of clip
 * planes. The colour sums would do with mediump; one precision keeps the alpha test's comparisons the same
 * on every driver.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "es1_internal.h"

namespace es1 {
namespace {

constexpr size_t kMaxPrograms = 256;    // per context; past it, the one drawn with longest ago goes

inline es1_context *ctx() { return gles_es1; }

// ---- the key ----
int source_code(GLenum s) {
    return s == GL_TEXTURE ? 0 : s == GL_CONSTANT ? 1 : s == GL_PRIMARY_COLOR ? 2 : s == GL_PREVIOUS ? 3 :
           4 + static_cast<int>(s - GL_TEXTURE0);
}
int func_code(GLenum f) {
    switch (f) {
    case GL_REPLACE: return 0;
    case GL_MODULATE: return 1;
    case GL_ADD: return 2;
    case GL_ADD_SIGNED: return 3;
    case GL_INTERPOLATE: return 4;
    case GL_SUBTRACT: return 5;
    case GL_DOT3_RGB: return 6;
    default: return 7;      // DOT3_RGBA
    }
}
int mode_code(GLenum m) {
    switch (m) {
    case GL_REPLACE: return 0;
    case GL_MODULATE: return 1;
    case GL_DECAL: return 2;
    case GL_BLEND: return 3;
    case GL_ADD: return 4;
    default: return 5;      // COMBINE
    }
}

// What a draw's program depends on. drawtex: glDrawTex's rectangle, which is not lit, clipped or a polygon.
void make_key(es1_context *c, bool points, bool drawtex, Key &k) {
    std::memset(&k, 0, sizeof k);
    uint32_t b = 0;
    const bool lit = c->lighting && !drawtex;
    if (lit) {
        b |= kKeyLighting;
        if (c->two_side) b |= kKeyTwoSide;
        if (c->color_material) b |= kKeyColorMaterial;
        if (c->normalize) b |= kKeyNormalize;
        if (c->rescale) b |= kKeyRescale;
        for (int i = 0; i < kLights; i++) {
            const Light &l = c->light[i];
            if (!l.on) continue;
            k.lights |= 1u << i;
            if (l.position[3] != 0) k.lights |= 1u << (8 + i);
            if (l.cutoff != 180) k.lights |= 1u << (16 + i);
        }
    }
    if (c->shade_model == GL_FLAT) b |= kKeyFlat;
    if (c->fog) b |= (c->fog_mode == GL_LINEAR ? 1u : c->fog_mode == GL_EXP ? 2u : 3u) << kKeyFogShift;
    b |= ((c->alpha_test ? c->alpha_func : GL_ALWAYS) - GL_NEVER) << kKeyAlphaShift;
    if (points) {
        b |= kKeyPoints;
        if (c->point_sprite) b |= kKeyPointSprite;
        else if (c->point_smooth) b |= kKeyPointSmooth;
        const float *a = c->point_attenuation;
        if (a[0] != 1 || a[1] != 0 || a[2] != 0) b |= kKeyAttenuate;
    }
    if (!drawtex) b |= c->clip_on << kKeyClipShift;
    k.bits = b;

    for (int i = 0; i < kUnits; i++) {
        const Unit &u = c->unit[i];
        if (!u.enabled_2d) continue;
        auto t = c->share->textures.find(u.bound);
        if (t == c->share->textures.end() || !t->second.complete()) continue;
        const Env &e = u.env;
        uint32_t v = kUnitOn | static_cast<uint32_t>(t->second.base) << kUnitBaseShift |
                     static_cast<uint32_t>(mode_code(e.mode)) << kUnitModeShift;
        if (points && c->point_sprite && e.coord_replace) v |= kUnitReplaceCoord;
        if (e.lod_bias != 0) v |= kUnitBias;
        k.unit[i][0] = v;
        if (e.mode != GL_COMBINE) continue;
        uint32_t rgb = func_code(e.combine_rgb), alpha = func_code(e.combine_alpha);
        for (int n = 0; n < 3; n++) {
            rgb |= source_code(e.src_rgb[n]) << (3 + 4 * n);
            const GLenum op = e.operand_rgb[n];
            rgb |= (op == GL_SRC_COLOR ? 0u : op == GL_ONE_MINUS_SRC_COLOR ? 1u : op == GL_SRC_ALPHA ? 2u : 3u)
                   << (15 + 2 * n);
            alpha |= source_code(e.src_alpha[n]) << (3 + 4 * n);
            alpha |= (e.operand_alpha[n] == GL_ONE_MINUS_SRC_ALPHA ? 1u : 0u) << (15 + n);
        }
        k.unit[i][1] = rgb;
        k.unit[i][2] = alpha;
    }
}

// ---- the shaders ----
std::string num(int i) { return std::to_string(i); }

struct Parts {
    bool lit, two_side, color_material, flat, points, sprite, smooth, attenuate, eye;
    unsigned fog, alpha, clip;
    explicit Parts(const Key &k)
        : lit(k.bits & kKeyLighting), two_side(k.bits & kKeyTwoSide), color_material(k.bits & kKeyColorMaterial),
          flat(k.bits & kKeyFlat), points(k.bits & kKeyPoints), sprite(k.bits & kKeyPointSprite),
          smooth(k.bits & kKeyPointSmooth), attenuate(k.bits & kKeyAttenuate),
          fog(k.bits >> kKeyFogShift & 3), alpha(k.bits >> kKeyAlphaShift & 7), clip(k.bits >> kKeyClipShift & 63) {
        eye = lit || fog || clip || attenuate;
    }
};

bool unit_on(const Key &k, int i) { return k.unit[i][0] & kUnitOn; }
bool unit_coord(const Key &k, int i) { return unit_on(k, i) && !(k.unit[i][0] & kUnitReplaceCoord); }
bool needs_color(const Parts &p) { return !p.lit || p.color_material; }

// The varyings, as the vertex shader writes them ("out") and the fragment shader reads them ("in").
std::string varyings(const Key &k, const Parts &p, const char *way) {
    std::string s;
    const std::string color = std::string(p.flat ? "flat " : "") + way + " vec4 ";
    s += color + "v_color;\n";
    if (p.two_side) s += color + "v_back;\n";
    for (int i = 0; i < kUnits; i++)
        if (unit_coord(k, i)) s += std::string(way) + " vec4 v_tc" + num(i) + ";\n";
    if (p.fog) s += std::string(way) + " float v_fog;\n";
    for (int i = 0; i < kPlanes; i++)
        if (p.clip >> i & 1) s += std::string(way) + " float v_clip" + num(i) + ";\n";
    if (p.smooth) s += std::string(way) + " float v_psize;\n";
    return s;
}

std::string vertex_shader(const Key &k) {
    const Parts p(k);
    std::string s = "#version 300 es\nprecision highp float;\n"
                    "layout(location = 0) in vec4 a_pos;\n"
                    "uniform mat4 u_mvp;\n"
                    // The same position from every program, for passes that test depth for equality.
                    "invariant gl_Position;\n";
    if (needs_color(p)) s += "layout(location = 2) in vec4 a_color;\n";
    for (int i = 0; i < kUnits; i++)
        if (unit_coord(k, i))
            s += "layout(location = " + num(kAttribTexcoord + i) + ") in vec4 a_tc" + num(i) + ";\n"
                 "uniform mat4 u_tm" + num(i) + ";\n";
    if (p.eye) s += "uniform mat4 u_mv;\n";
    if (p.points) {
        s += "uniform vec4 u_point;\n";     // size, min, max
        if (p.attenuate) s += "uniform vec3 u_patt;\n";
    }
    for (int i = 0; i < kPlanes; i++)
        if (p.clip >> i & 1) s += "uniform vec4 u_plane" + num(i) + ";\n";
    if (p.lit) {
        s += "layout(location = 1) in vec3 a_normal;\n"
             "uniform mat3 u_nm;\n"
             "uniform vec3 u_scene;\n"
             "uniform vec4 u_mamb, u_mdif;\n"
             "uniform vec3 u_mspec, u_memi;\n"
             "uniform float u_shin;\n";
        if (k.bits & kKeyRescale) s += "uniform float u_rescale;\n";
        for (int i = 0; i < kLights; i++) {
            if (!(k.lights >> i & 1)) continue;
            const std::string n = num(i);
            s += "uniform vec3 u_lamb" + n + ", u_ldif" + n + ", u_lspec" + n + ";\nuniform vec4 u_lpos" + n + ";\n";
            if (k.lights >> (8 + i) & 1) s += "uniform vec3 u_latt" + n + ";\n";
            if (k.lights >> (16 + i) & 1) s += "uniform vec3 u_ldir" + n + ";\nuniform vec2 u_lspot" + n + ";\n";
        }
    }
    s += varyings(k, p, "out");
    if (p.lit) {
        // One vertex lit from the side n faces. The viewer is at infinity, as ES 1.1 has it.
        s += "vec4 lit(vec3 n, vec3 v, vec4 amb, vec4 dif) {\n"
             "  vec3 c = u_memi + amb.rgb * u_scene;\n";
        for (int i = 0; i < kLights; i++) {
            if (!(k.lights >> i & 1)) continue;
            const std::string n = num(i);
            s += "  {\n";
            if (k.lights >> (8 + i) & 1) {
                s += "    vec3 to = u_lpos" + n + ".xyz / u_lpos" + n + ".w - v;\n"
                     "    float d = length(to);\n"
                     "    vec3 l = to / max(d, 1e-20);\n"
                     "    float att = 1.0 / (u_latt" + n + ".x + u_latt" + n + ".y * d + u_latt" + n + ".z * d * d);\n";
            } else {
                s += "    vec3 l = normalize(u_lpos" + n + ".xyz);\n"
                     "    float att = 1.0;\n";
            }
            if (k.lights >> (16 + i) & 1)     // u_lspot: cosine of the cutoff, exponent
                s += "    float sd = dot(-l, u_ldir" + n + ");\n"
                     "    att *= sd < u_lspot" + n + ".x ? 0.0 : u_lspot" + n + ".y == 0.0 ? 1.0 : "
                     "pow(max(sd, 0.0), u_lspot" + n + ".y);\n";
            s += "    float nl = dot(n, l);\n"
                 "    vec3 sum = amb.rgb * u_lamb" + n + " + max(nl, 0.0) * dif.rgb * u_ldif" + n + ";\n"
                 "    if (nl > 0.0) {\n"
                 "      float nh = max(dot(n, normalize(l + vec3(0.0, 0.0, 1.0))), 0.0);\n"
                 "      sum += (u_shin == 0.0 ? 1.0 : pow(nh, u_shin)) * u_mspec * u_lspec" + n + ";\n"
                 "    }\n"
                 "    c += att * sum;\n  }\n";
        }
        s += "  return clamp(vec4(c, dif.a), 0.0, 1.0);\n}\n";
    }
    s += "void main() {\n  gl_Position = u_mvp * a_pos;\n";
    if (p.eye) s += "  vec4 eye = u_mv * a_pos;\n";
    if (p.lit) {
        s += "  vec3 n = u_nm * a_normal;\n";
        if (k.bits & kKeyRescale) s += "  n *= u_rescale;\n";
        if (k.bits & kKeyNormalize) s += "  n = normalize(n);\n";
        s += "  vec3 v = eye.xyz / eye.w;\n";
        s += p.color_material ? "  vec4 amb = a_color, dif = a_color;\n" : "  vec4 amb = u_mamb, dif = u_mdif;\n";
        s += "  v_color = lit(n, v, amb, dif);\n";
        if (p.two_side) s += "  v_back = lit(-n, v, amb, dif);\n";
    } else {
        s += "  v_color = clamp(a_color, 0.0, 1.0);\n";
    }
    for (int i = 0; i < kUnits; i++)
        if (unit_coord(k, i)) s += "  v_tc" + num(i) + " = u_tm" + num(i) + " * a_tc" + num(i) + ";\n";
    if (p.fog) s += "  v_fog = abs(eye.z / eye.w);\n";     // the distance ES 1.1 allows for fog
    for (int i = 0; i < kPlanes; i++)
        if (p.clip >> i & 1) s += "  v_clip" + num(i) + " = dot(u_plane" + num(i) + ", eye);\n";
    if (p.points) {
        if (p.attenuate)
            s += "  float d = length(eye.xyz / eye.w);\n"
                 "  float size = u_point.x * inversesqrt(u_patt.x + u_patt.y * d + u_patt.z * d * d);\n";
        else
            s += "  float size = u_point.x;\n";
        s += "  size = clamp(size, u_point.y, u_point.z);\n";
        if (p.smooth)
            s += "  gl_PointSize = size;\n  v_psize = size;\n";
        else if (p.sprite)   // a sprite's square has the size as it is
            s += "  gl_PointSize = size;\n";
        else   // an aliased point is as wide as the nearest integer, which drivers leave to us
            s += "  gl_PointSize = max(floor(size + 0.5), 1.0);\n";
    }
    s += "}\n";
    return s;
}

// The value of a combine source.
std::string source(const Key &k, int code, int unit) {
    switch (code) {
    case 0: return "t" + num(unit);
    case 1: return "u_envc" + num(unit);
    case 2: return "primary";
    case 3: return "prev";
    default: return unit_on(k, code - 4) ? "t" + num(code - 4) : "vec4(1.0)";   // another unit's texture
    }
}

std::string combine(const std::string &func, const std::string *a) {
    switch (std::stoi(func)) {
    case 0: return a[0];
    case 1: return a[0] + " * " + a[1];
    case 2: return a[0] + " + " + a[1];
    case 3: return a[0] + " + " + a[1] + " - 0.5";
    case 4: return a[0] + " * " + a[2] + " + " + a[1] + " * (1.0 - " + a[2] + ")";
    default: return a[0] + " - " + a[1];
    }
}

// Unit i's texture environment: prev from prev, its texel and the constant colour (ES 1.1 tables 3.15 to 3.19).
std::string environment(const Key &k, int i) {
    const uint32_t v = k.unit[i][0];
    const int base = v >> kUnitBaseShift & 7, mode = v >> kUnitModeShift & 7;
    const std::string t = "t" + num(i);
    const bool color = base != kAlpha, alpha = base == kAlpha || base == kLuminanceAlpha || base == kRGBA;
    std::string s;
    switch (mode) {
    case 0:     // REPLACE
        if (color) s += "  prev.rgb = " + t + ".rgb;\n";
        if (alpha) s += "  prev.a = " + t + ".a;\n";
        break;
    case 1:     // MODULATE
        if (color) s += "  prev.rgb *= " + t + ".rgb;\n";
        if (alpha) s += "  prev.a *= " + t + ".a;\n";
        break;
    case 2:     // DECAL: RGB and RGBA textures only
        if (base == kRGB) s += "  prev.rgb = " + t + ".rgb;\n";
        if (base == kRGBA) s += "  prev.rgb = mix(prev.rgb, " + t + ".rgb, " + t + ".a);\n";
        break;
    case 3:     // BLEND
        if (color) s += "  prev.rgb = mix(prev.rgb, u_envc" + num(i) + ".rgb, " + t + ".rgb);\n";
        if (alpha) s += "  prev.a *= " + t + ".a;\n";
        break;
    case 4:     // ADD
        if (color) s += "  prev.rgb = min(prev.rgb + " + t + ".rgb, 1.0);\n";
        if (alpha) s += "  prev.a *= " + t + ".a;\n";
        break;
    default: {  // COMBINE
        const uint32_t rgb = k.unit[i][1], al = k.unit[i][2];
        std::string c[3], a[3];
        for (int n = 0; n < 3; n++) {
            const std::string cs = source(k, rgb >> (3 + 4 * n) & 15, i), as = source(k, al >> (3 + 4 * n) & 15, i);
            switch (rgb >> (15 + 2 * n) & 3) {
            case 0: c[n] = cs + ".rgb"; break;
            case 1: c[n] = "(1.0 - " + cs + ".rgb)"; break;
            case 2: c[n] = cs + ".aaa"; break;
            default: c[n] = "(1.0 - " + cs + ".aaa)"; break;
            }
            a[n] = al >> (15 + n) & 1 ? "(1.0 - " + as + ".a)" : as + ".a";
        }
        const int cf = rgb & 7, af = al & 7;
        s += "  {\n";
        if (cf >= 6)
            s += "    vec3 c = vec3(4.0 * dot(" + c[0] + " - 0.5, " + c[1] + " - 0.5));\n";
        else
            s += "    vec3 c = " + combine(num(cf), c) + ";\n";
        if (cf == 7)    // DOT3_RGBA: the alpha is the dot product too, and scaled with the colour
            s += "    prev = clamp(vec4(c, c.r) * u_scale" + num(i) + ".x, 0.0, 1.0);\n  }\n";
        else
            s += "    float a = " + combine(num(af), a) + ";\n"
                 "    prev = clamp(vec4(c * u_scale" + num(i) + ".x, a * u_scale" + num(i) + ".y), 0.0, 1.0);\n  }\n";
        break;
    }
    }
    return s;
}

std::string fragment_shader(const Key &k) {
    const Parts p(k);
    std::string s = "#version 300 es\nprecision highp float;\nprecision mediump sampler2D;\n"
                    "out vec4 o_color;\n";
    s += varyings(k, p, "in");
    for (int i = 0; i < kUnits; i++) {
        if (!unit_on(k, i)) continue;
        const std::string n = num(i);
        s += "uniform sampler2D u_s" + n + ";\n";
        if (k.unit[i][0] & kUnitBias) s += "uniform float u_bias" + n + ";\n";
        const int mode = k.unit[i][0] >> kUnitModeShift & 7;
        if (mode == 3 || mode == 5) s += "uniform vec4 u_envc" + n + ";\n";
        if (mode == 5) s += "uniform vec2 u_scale" + n + ";\n";
    }
    if (p.fog) s += "uniform vec3 u_fogc;\nuniform vec3 u_fog;\n";     // u_fog: start, end, density
    if (p.alpha != 0 && p.alpha != 7) s += "uniform float u_aref;\n";
    s += "void main() {\n";
    for (int i = 0; i < kPlanes; i++)
        if (p.clip >> i & 1) s += "  if (v_clip" + num(i) + " < 0.0) discard;\n";
    s += p.two_side ? "  vec4 primary = gl_FrontFacing ? v_color : v_back;\n" : "  vec4 primary = v_color;\n";
    s += "  vec4 prev = primary;\n";
    for (int i = 0; i < kUnits; i++) {
        if (!unit_on(k, i)) continue;
        const std::string n = num(i), bias = k.unit[i][0] & kUnitBias ? ", u_bias" + n : "";
        if (k.unit[i][0] & kUnitReplaceCoord) s += "  vec4 t" + n + " = texture(u_s" + n + ", gl_PointCoord" + bias + ");\n";
        else s += "  vec4 t" + n + " = textureProj(u_s" + n + ", v_tc" + n + bias + ");\n";
    }
    for (int i = 0; i < kUnits; i++)
        if (unit_on(k, i)) s += environment(k, i);
    if (p.fog) {
        if (p.fog == 1) s += "  float f = (u_fog.y - v_fog) / (u_fog.y - u_fog.x);\n";
        else if (p.fog == 2) s += "  float f = exp(-u_fog.z * v_fog);\n";
        else s += "  float f = exp(-(u_fog.z * v_fog) * (u_fog.z * v_fog));\n";
        s += "  prev.rgb = mix(u_fogc, prev.rgb, clamp(f, 0.0, 1.0));\n";
    }
    if (p.smooth)     // a smooth point's coverage goes into its alpha
        s += "  float cover = clamp((0.5 - length(gl_PointCoord - 0.5)) * v_psize + 0.5, 0.0, 1.0);\n"
             "  if (cover == 0.0) discard;\n"
             "  prev.a *= cover;\n";
    if (p.alpha == 0) {
        s += "  discard;\n";
    } else if (p.alpha != 7) {
        // Compared as the 8 bits a colour buffer holds, so that GL_EQUAL can hold.
        static const char *fails[7] = {"", ">=", "!=", ">", "<=", "==", "<"};
        s += std::string("  if (floor(prev.a * 255.0 + 0.5) ") + fails[p.alpha] + " u_aref) discard;\n";
    }
    s += "  o_color = prev;\n}\n";
    return s;
}

GLuint compile(GLenum type, const std::string &text) {
    GLuint sh = glCreateShader(type);
    const char *src = text.c_str();
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(sh, sizeof log, nullptr, log);
        fprintf(stderr, "[gles-es1] a %s shader did not compile: %s\n%s\n",
                type == GL_VERTEX_SHADER ? "vertex" : "fragment", log, src);
    }
    return sh;
}

void build(es1_context *c, const Key &k, Program &p) {
    const GLuint vs = compile(GL_VERTEX_SHADER, vertex_shader(k)), fs = compile(GL_FRAGMENT_SHADER, fragment_shader(k));
    const GLuint id = glCreateProgram();
    glAttachShader(id, vs);
    glAttachShader(id, fs);
    glLinkProgram(id);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetProgramInfoLog(id, sizeof log, nullptr, log);
        fprintf(stderr, "[gles-es1] a program did not link, its draws are dropped: %s\n", log);
        glDeleteProgram(id);
        return;
    }
    p.id = id;
    auto at = [&](const std::string &name) { return glGetUniformLocation(id, name.c_str()); };
    p.mvp = at("u_mvp");
    p.mv = at("u_mv");
    p.normal = at("u_nm");
    p.rescale = at("u_rescale");
    p.scene = at("u_scene");
    p.mat_ambient = at("u_mamb");
    p.mat_diffuse = at("u_mdif");
    p.mat_specular = at("u_mspec");
    p.mat_emission = at("u_memi");
    p.shininess = at("u_shin");
    for (int i = 0; i < kLights; i++) {
        const std::string n = num(i);
        p.light_ambient[i] = at("u_lamb" + n);
        p.light_diffuse[i] = at("u_ldif" + n);
        p.light_specular[i] = at("u_lspec" + n);
        p.light_position[i] = at("u_lpos" + n);
        p.light_direction[i] = at("u_ldir" + n);
        p.light_spot[i] = at("u_lspot" + n);
        p.light_attenuation[i] = at("u_latt" + n);
    }
    p.fog_color = at("u_fogc");
    p.fog_params = at("u_fog");
    p.alpha_ref = at("u_aref");
    p.point = at("u_point");
    p.point_attenuation = at("u_patt");
    for (int i = 0; i < kPlanes; i++) p.plane[i] = at("u_plane" + num(i));
    glUseProgram(id);
    c->bound_program = id;
    for (int i = 0; i < kUnits; i++) {
        const std::string n = num(i);
        p.texmatrix[i] = at("u_tm" + n);
        p.env_color[i] = at("u_envc" + n);
        p.env_scale[i] = at("u_scale" + n);
        p.lod_bias[i] = at("u_bias" + n);
        const GLint sampler = at("u_s" + n);
        if (sampler >= 0) glUniform1i(sampler, i);
    }
    const Parts parts(k);
    p.attribs = 1u << kAttribPosition;
    if (parts.lit) p.attribs |= 1u << kAttribNormal;
    if (needs_color(parts)) p.attribs |= 1u << kAttribColor;
    for (int i = 0; i < kUnits; i++)
        if (unit_coord(k, i)) p.attribs |= 1u << (kAttribTexcoord + i);
}

Program *program_for(es1_context *c, const Key &k) {
    auto found = c->programs.find(k);
    if (found == c->programs.end()) {
        if (c->programs.size() >= kMaxPrograms) {
            auto oldest = c->programs.begin();
            for (auto it = c->programs.begin(); it != c->programs.end(); ++it)
                if (it->second.used < oldest->second.used) oldest = it;
            if (oldest->second.id) glDeleteProgram(oldest->second.id);
            if (c->bound_program == oldest->second.id) c->bound_program = 0;
            if (c->program == &oldest->second) c->program = nullptr;
            c->programs.erase(oldest);
        }
        found = c->programs.emplace(k, Program()).first;
        build(c, k, found->second);
    }
    return &found->second;
}

// ---- uniforms ----
void normal_matrix(const Mat4 &mv, float out[9], float *rescale) {
    // The inverse transpose of the upper 3x3: its cofactors over its determinant.
    const float *m = mv.m;
    const float a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
    const float co[9] = {e * i - f * h, f * g - d * i, d * h - e * g, c * h - b * i, a * i - c * g,
                         b * g - a * h, b * f - c * e, c * d - a * f, a * e - b * d};   // row by row
    float det = a * co[0] + b * co[1] + c * co[2];
    if (det == 0) det = 1;
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) out[k * 3 + r] = co[r * 3 + k] / det;    // column-major
    // GL_RESCALE_NORMAL: one over the length of the inverse's third row, the transpose's third column.
    const float len = std::sqrt(out[6] * out[6] + out[7] * out[7] + out[8] * out[8]);
    *rescale = len > 0 ? 1 / len : 1;
}

void upload(es1_context *c, Program &p) {
    auto stale = [&](Group g) {
        if (p.seen[g] == c->version[g]) return false;
        p.seen[g] = c->version[g];
        return true;
    };
    if (stale(kMatrices)) {
        const Mat4 &mv = c->modelview.m[c->modelview.top];
        const Mat4 mvp = mul(c->projection.m[c->projection.top], mv);
        glUniformMatrix4fv(p.mvp, 1, GL_FALSE, mvp.m);
        if (p.mv >= 0) glUniformMatrix4fv(p.mv, 1, GL_FALSE, mv.m);
        if (p.normal >= 0) {
            float n[9], rescale;
            normal_matrix(mv, n, &rescale);
            glUniformMatrix3fv(p.normal, 1, GL_FALSE, n);
            if (p.rescale >= 0) glUniform1f(p.rescale, rescale);
        }
    }
    if (stale(kTexMatrices)) {
        for (int i = 0; i < kUnits; i++) {
            const MatrixStack &s = c->unit[i].matrix;
            if (p.texmatrix[i] >= 0) glUniformMatrix4fv(p.texmatrix[i], 1, GL_FALSE, s.m[s.top].m);
        }
    }
    if (stale(kLighting) && p.scene >= 0) {
        const Material &m = c->material;
        glUniform3fv(p.scene, 1, c->scene_ambient);
        glUniform4fv(p.mat_ambient, 1, m.ambient);
        glUniform4fv(p.mat_diffuse, 1, m.diffuse);
        glUniform3fv(p.mat_specular, 1, m.specular);
        glUniform3fv(p.mat_emission, 1, m.emission);
        glUniform1f(p.shininess, m.shininess);
        for (int i = 0; i < kLights; i++) {
            const Light &l = c->light[i];
            if (p.light_position[i] < 0) continue;
            glUniform3fv(p.light_ambient[i], 1, l.ambient);
            glUniform3fv(p.light_diffuse[i], 1, l.diffuse);
            glUniform3fv(p.light_specular[i], 1, l.specular);
            glUniform4fv(p.light_position[i], 1, l.position);
            if (p.light_attenuation[i] >= 0) glUniform3fv(p.light_attenuation[i], 1, l.attenuation);
            if (p.light_direction[i] >= 0) {
                const float *d = l.direction;
                float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                if (len == 0) len = 1;
                glUniform3f(p.light_direction[i], d[0] / len, d[1] / len, d[2] / len);
                glUniform2f(p.light_spot[i], std::cos(l.cutoff * 3.14159265358979323846f / 180), l.exponent);
            }
        }
    }
    if (stale(kFogState) && p.fog_color >= 0) {
        glUniform3fv(p.fog_color, 1, c->fog_color);
        glUniform3f(p.fog_params, c->fog_start, c->fog_end, c->fog_density);
    }
    if (stale(kFragment) && p.alpha_ref >= 0) glUniform1f(p.alpha_ref, std::floor(c->alpha_ref * 255 + 0.5f));
    if (stale(kPoints) && p.point >= 0) {
        glUniform4f(p.point, c->point_size, c->point_min, c->point_max, 0);
        if (p.point_attenuation >= 0) glUniform3fv(p.point_attenuation, 1, c->point_attenuation);
    }
    if (stale(kClip)) {
        for (int i = 0; i < kPlanes; i++)
            if (p.plane[i] >= 0) glUniform4fv(p.plane[i], 1, c->plane[i]);
    }
    if (stale(kEnvState)) {
        for (int i = 0; i < kUnits; i++) {
            const Env &e = c->unit[i].env;
            if (p.env_color[i] >= 0) glUniform4fv(p.env_color[i], 1, e.color);
            if (p.env_scale[i] >= 0) glUniform2f(p.env_scale[i], e.rgb_scale, e.alpha_scale);
            if (p.lod_bias[i] >= 0) glUniform1f(p.lod_bias[i], e.lod_bias);
        }
    }
}

// ---- attributes ----
void constant(es1_context *c, int location, float x, float y, float z, float w) {
    const float v[4] = {x, y, z, w};
    if (c->constant_known >> location & 1 && !std::memcmp(c->constant[location], v, sizeof v)) return;
    std::memcpy(c->constant[location], v, sizeof v);
    c->constant_known |= 1u << location;
    glVertexAttrib4fv(location, v);
}

void enable_attribs(es1_context *c, uint32_t want) {
    uint32_t change = want ^ c->enabled_attribs;
    for (int i = 0; change; i++, change >>= 1) {
        if (!(change & 1)) continue;
        if (want >> i & 1) glEnableVertexAttribArray(i);
        else glDisableVertexAttribArray(i);
    }
    c->enabled_attribs = want;
}

void attributes(es1_context *c, uint32_t used) {
    uint32_t arrays = 0;
    auto array = [&](int location, const Array &a, bool normalized) {
        if (!a.on) return false;
        arrays |= 1u << location;
        glVertexAttribPointer(location, a.size, a.type, normalized, a.stride, a.pointer);
        return true;
    };
    // Integer colours and normals are fractions; positions and texture coordinates are not.
    auto fraction = [](const Array &a) { return a.type != GL_FLOAT && a.type != GL_FIXED; };
    array(kAttribPosition, c->vertex, false);
    if (used >> kAttribNormal & 1 && !array(kAttribNormal, c->normal_array, fraction(c->normal_array)))
        constant(c, kAttribNormal, c->normal[0], c->normal[1], c->normal[2], 1);
    if (used >> kAttribColor & 1 && !array(kAttribColor, c->color_array, fraction(c->color_array)))
        constant(c, kAttribColor, c->color[0], c->color[1], c->color[2], c->color[3]);
    for (int i = 0; i < kUnits; i++) {
        const int location = kAttribTexcoord + i;
        if (used >> location & 1 && !array(location, c->unit[i].array, false)) {
            const float *t = c->unit[i].texcoord;
            constant(c, location, t[0], t[1], t[2], t[3]);
        }
    }
    enable_attribs(c, arrays);
}

// The program and everything but the attributes for a draw; NULL when there is nothing to draw with.
Program *prepare(es1_context *c, bool points) {
    if (c->key_dirty || c->seen_share != c->share->version || points != c->key_points || !c->program) {
        Key k;
        make_key(c, points, false, k);
        if (!c->program || !(k == c->key)) {
            c->key = k;
            c->program = program_for(c, k);
        }
        c->key_dirty = false;
        c->seen_share = c->share->version;
        c->key_points = points;
    }
    Program &p = *c->program;
    if (!p.id) return nullptr;
    if (c->bound_program != p.id) {
        glUseProgram(p.id);
        c->bound_program = p.id;
    }
    p.used = ++c->stamp;
    upload(c, p);
    return &p;
}

// Lines that show the layer is what draws.
void count_draw(es1_context *c) {
    c->draws++;
    if (c->draws == 1 || c->draws == 1000 || c->draws == 100000)
        fprintf(stderr, "[gles-es1] context %u: %llu draws through the ES 1.1 layer, %zu programs\n", c->id,
                static_cast<unsigned long long>(c->draws), c->programs.size());
}

}  // namespace
}  // namespace es1

using namespace es1;

extern "C" {

es1_context *es1_context_new(es1_share *share) {
    static unsigned made;
    es1_context *c = new es1_context;
    c->share = share;
    c->id = ++made;
    c->modelview.limit = kModelviewDepth;
    c->projection.limit = kProjectionDepth;
    for (MatrixStack *s : {&c->modelview, &c->projection}) identity(s->m[0]);
    for (Unit &u : c->unit) identity(u.matrix.m[0]);
    // Light 0 alone starts white.
    for (int i = 0; i < 4; i++) c->light[0].diffuse[i] = c->light[0].specular[i] = 1;
    for (uint64_t &v : c->version) v = next_version();
    return c;
}

void es1_context_free(es1_context *c, bool current) {
    if (current) {
        for (auto &p : c->programs)
            if (p.second.id) glDeleteProgram(p.second.id);
    }
    if (c->draws)
        fprintf(stderr, "[gles-es1] context %u gone after %llu draws through the ES 1.1 layer\n", c->id,
                static_cast<unsigned long long>(c->draws));
    if (gles_es1 == c) gles_es1 = nullptr;
    delete c;
}

void es1_DrawArrays(GLenum mode, GLint first, GLsizei count) {
    es1_context *c = ctx();
    if (!c->vertex.on) return;
    Program *p = prepare(c, mode == GL_POINTS);
    if (!p) return;
    attributes(c, p->attribs);
    glDrawArrays(mode, first, count);
    count_draw(c);
}

void es1_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    es1_context *c = ctx();
    if (!c->vertex.on) return;
    Program *p = prepare(c, mode == GL_POINTS);
    if (!p) return;
    attributes(c, p->attribs);
    glDrawElements(mode, count, type, indices);
    count_draw(c);
}

// OES_draw_texture: a rectangle of fragments in window coordinates, with the current colour, each texture's
// crop rectangle stretched over it, a fog distance of zero, and the rest of the fragment pipeline.
void es1_DrawTexf(GLfloat x, GLfloat y, GLfloat z, GLfloat w, GLfloat h, const GLint *(*crop)(GLuint)) {
    es1_context *c = ctx();
    if (!(w > 0) || !(h > 0)) return set_error(c, GL_INVALID_VALUE);
    Key k;
    make_key(c, false, true, k);
    Program *p = program_for(c, k);
    if (!p->id) return;
    if (c->bound_program != p->id) {
        glUseProgram(p->id);
        c->bound_program = p->id;
    }
    p->used = ++c->stamp;
    upload(c, *p);

    // A viewport around the rectangle, so that the guest's does not clip it.
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    const float vx = std::floor(x), vy = std::floor(y), vw = std::ceil(x + w) - vx, vh = std::ceil(y + h) - vy;
    glViewport(static_cast<GLint>(vx), static_cast<GLint>(vy), static_cast<GLsizei>(vw), static_cast<GLsizei>(vh));
    const float x0 = (x - vx) / vw * 2 - 1, x1 = (x + w - vx) / vw * 2 - 1, y0 = (y - vy) / vh * 2 - 1,
                y1 = (y + h - vy) / vh * 2 - 1, zd = std::max(0.0f, std::min(1.0f, z)) * 2 - 1;
    const float quad[12] = {x0, y0, zd, x1, y0, zd, x0, y1, zd, x1, y1, zd};
    Mat4 one, zero = {};
    identity(one);
    glUniformMatrix4fv(p->mvp, 1, GL_FALSE, one.m);
    if (p->mv >= 0) glUniformMatrix4fv(p->mv, 1, GL_FALSE, zero.m);   // eye distance 0
    float coords[kUnits][8];
    uint32_t arrays = 1u << kAttribPosition;
    glVertexAttribPointer(kAttribPosition, 3, GL_FLOAT, GL_FALSE, 0, quad);
    for (int i = 0; i < kUnits; i++) {
        if (p->texmatrix[i] >= 0) glUniformMatrix4fv(p->texmatrix[i], 1, GL_FALSE, one.m);
        const int location = kAttribTexcoord + i;
        if (!(p->attribs >> location & 1)) continue;
        const GLuint name = c->unit[i].bound;
        const Texture &t = c->share->textures[name];
        const GLint *rect = crop ? crop(name) : nullptr;
        const float tw = static_cast<float>(t.width), th = static_cast<float>(t.height);
        const float s0 = rect ? rect[0] / tw : 0, s1 = rect ? (rect[0] + rect[2]) / tw : 1;
        const float t0 = rect ? rect[1] / th : 0, t1 = rect ? (rect[1] + rect[3]) / th : 1;
        const float st[8] = {s0, t0, s1, t0, s0, t1, s1, t1};
        std::memcpy(coords[i], st, sizeof st);
        arrays |= 1u << location;
        glVertexAttribPointer(location, 2, GL_FLOAT, GL_FALSE, 0, coords[i]);
    }
    if (p->attribs >> kAttribColor & 1)
        constant(c, kAttribColor, c->color[0], c->color[1], c->color[2], c->color[3]);
    enable_attribs(c, arrays);
    const bool cull = glIsEnabled(GL_CULL_FACE);
    if (cull) glDisable(GL_CULL_FACE);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (cull) glEnable(GL_CULL_FACE);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    // The next draw sends the matrices and finds its program again.
    p->seen[kMatrices] = p->seen[kTexMatrices] = 0;
    c->key_dirty = true;
    c->program = nullptr;
    count_draw(c);
}

}  // extern "C"

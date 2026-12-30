/*
 * The GL bridge on an iOS host (GLES_HOST_EAGL2): gles-host.c's ES-host (ANGLE) flavour over Apple's own
 * OpenGL ES, through EAGL. Ported from qemu-ios hw/arm/gles-host-angle.c.inc (db230fe8e8).
 *
 * Copyright (c) 2026 the qemu-ios contributors.
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU
 * General Public License as published by the Free Software Foundation; either version 2 of the License,
 * or (at your option) any later version. See vendor/COPYING.
 *
 * As on ANGLE, each guest context is its own host context: an EAGL ES 1.1 context for an ES1 guest
 * context, an EAGL ES 3 context for an ES 2.0 one (GLSL ES 1.00 runs unchanged there). The GL is called
 * directly (OpenGLES.framework), not through a loaded table. What differs from the ANGLE adapter:
 * - EAGL has no surfaces: no pbuffer, nothing to make current but the context. Every render target is an
 *   FBO the bridge made (the drawable included), so none is needed.
 * - Sharing: EAGL shares only between contexts of the same API (ES1 never with ES2/ES3). A guest
 *   sharegroup holds one EAGLSharegroup per API; an ES1 context and an ES2 context of one guest group
 *   share nothing on the host (logged once).
 * - A context may be made current on another host thread later (the bridge's callers are guest threads,
 *   serialised by src/gles_entry.c's lock). The thread's current context is cached by serial, never by
 *   pointer (another thread can free a context whose pointer this thread still holds), and the outgoing
 *   context is flushed on a switch, as Apple requires before another context uses an object it changed.
 * - No NV_fence or APPLE_fence on iOS: every fence is complete (as in the browser build): the executor
 *   copies the guest's texels and arrays into the host at each call, so nothing is ever pending.
 * - BGRA texels: APPLE_texture_format_BGRA8888 stores them with internal format GL_RGBA, not GL_BGRA_EXT.
 *
 * GLES_HOST_EGL: the same adapter over EGL + OpenGL ES on a host that is not Apple (src/egl_ctx.cpp).
 * gles_eagl2_* are the gles_egl_* functions there, and the differences are under that name below: a context
 * is current on one thread at a time, so the thread lets it go when the bridge's lock is released
 * (gles_host_thread_leave), or keeps it until it leaves guest code (egl_ctx.cpp); ES 1.1's OES entry points are loaded; and without APPLE_texture_format_BGRA8888
 * BGRA texels are turned into RGBA here, so that storage and what may be uploaded to it stay as on Apple.
 */
#include <OpenGLES/ES1/gl.h>
#include <OpenGLES/ES1/glext.h>
#include <OpenGLES/ES3/gl.h>
#include <OpenGLES/ES3/glext.h>
#include <OpenGLES/ES2/glext.h>
#ifdef GLES_HOST_EGL
#include "egl_ctx.h"
#include "gles-host-egl-api.h"
#define gles_eagl2_create gles_egl_create
#define gles_eagl2_set_current gles_egl_set_current
#define gles_eagl2_release gles_egl_release
#define gles_eagl2_iosurface_create gles_egl_surface_create
#define gles_eagl2_tex_iosurface gles_egl_tex_surface
#define gles_eagl2_iosurface_lock gles_egl_surface_lock
#define gles_eagl2_iosurface_unlock gles_egl_surface_unlock
#define GLES_OES_DEFINE(type, name) type gles_oes_##name;
GLES_OES_FUNCTIONS(GLES_OES_DEFINE)
#undef GLES_OES_DEFINE
#else
#include "eagl_ctx.h"
#endif

#define CGLContextObj GLESAngleContextRef
#define CGLSetCurrentContext gles_angle_set_current
#define CGLRetainContext gles_angle_retain
#define CGLReleaseContext gles_angle_release

#define GLES_KNOWN_UNITS 96
#define GLES_KNOWN_FBS 16
/* A guest sharegroup's host side: one EAGLSharegroup per API, and the rectangle sizes of each. */
typedef struct GLESEaglFamily {
    unsigned refs;
    void *sg[2];                /* retained EAGLSharegroup: [0] ES1, [1] ES3 */
    GHashTable *rect_size[2];
    bool warned;
#ifdef GLES_HOST_EGL
    GHashTable *uniforms;       /* ES2 program -> uniform name -> location + 1 (gles_known_GetUniformLocation) */
#endif
} GLESEaglFamily;

typedef struct GLESAngleContext {
    void *eagl;                 /* retained EAGLContext */
    uint64_t serial;            /* never reused: the thread-local current check compares this */
    GLESEaglFamily *family;
    unsigned refs;
    bool es2;
    GLint row_length;       /* GL_UNPACK_ROW_LENGTH in an ES1 context, which keeps it here (below) */
    /* GL_TEXTURE_RECTANGLE, per unit (below), and the group's rectangle textures' level-0 sizes. */
    GLuint rect[8];
    bool rect_on[8];
    GHashTable *rect_size;
#ifdef GLES_HOST_EGL
    /* What this context would answer, kept here (gles_known_* below). */
    GLint known_units;          /* texture units, 0 = not asked yet */
    GLint known_active;         /* GL_ACTIVE_TEXTURE as an index */
    GLuint known_tex[GLES_KNOWN_UNITS];     /* GL_TEXTURE_BINDING_2D of each unit */
    GLuint known_fb_name;       /* the framebuffer bound for drawing, as last bound */
    struct gles_known_fbo {     /* colour attachment 0 of the framebuffers last asked about */
        GLuint name;
        unsigned epoch;         /* valid while it equals gles_known_fb_epoch; 0: empty */
        unsigned have;          /* bits 0, 1: value holds the attachment's type, name */
        GLint value[2];
    } known_fbs[GLES_KNOWN_FBS];
    unsigned known_fb_next;     /* the entry to replace */
    unsigned known_store, known_store_ok;   /* a bit per gles_known_store name: the value is known, sets are seen */
    GLint known_store_value[6];
    int reads_bgra;             /* GL_EXT_read_format_bgra: 0 = not looked yet, 1 yes, -1 no */
#endif
} *CGLContextObj;
static __thread CGLContextObj angle_current;
static __thread uint64_t eagl_current_serial;   /* this thread's EAGL current context, 0 = none */
static uint64_t eagl_next_serial = 1;

#ifdef GLES_HOST_EGL
/*
 * State the bridge asks for at each draw, answered without the driver. The Android emulator's driver sends every
 * glGet to the Mac and waits (and glGetError with it): with a question per texture unit and draw, iOS 6 scrolled
 * at 14 frames a second. Everything that changes this state goes through these names, so they stand in front of
 * all code below. PURPLISH_GL_CHECK_KNOWN=1 asks the driver as well and logs where it disagrees.
 */
static bool gles_known_check(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PURPLISH_GL_CHECK_KNOWN");
        on = e && atoi(e);
    }
    return on;
}
static void gles_known_compare(const char *what, GLint known, GLint real)
{
    static unsigned said;
    if (known != real && said++ < 32) {
        fprintf(stderr, "[gles-egl] known state: %s is %d, the driver says %d\n", what, known, real);
    }
}
static GLint gles_known_units(CGLContextObj c)
{
    if (!c->known_units) {
        glGetIntegerv(c->es2 ? GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS : GL_MAX_TEXTURE_UNITS, &c->known_units);
    }
    return c->known_units;
}
static void gles_known_ActiveTexture(GLenum texture)
{
    CGLContextObj c = angle_current;
    glActiveTexture(texture);
    if (c && texture >= GL_TEXTURE0 && texture - GL_TEXTURE0 < (GLenum)gles_known_units(c)) {
        c->known_active = texture - GL_TEXTURE0;
    }
}
static void gles_known_BindTexture(GLenum target, GLuint name)
{
    CGLContextObj c = angle_current;
    glBindTexture(target, name);
    if (c && target == GL_TEXTURE_2D && c->known_active < GLES_KNOWN_UNITS) c->known_tex[c->known_active] = name;
}
/* Moves on at anything that deletes an object a framebuffer may hold, in any context: every kept attachment of
 * every context is then asked for again. */
static unsigned gles_known_fb_epoch = 1;
static void gles_known_fb_deleted(void) { __atomic_add_fetch(&gles_known_fb_epoch, 1, __ATOMIC_RELAXED); }
static void gles_known_DeleteTextures(GLsizei n, const GLuint *names)
{
    CGLContextObj c = angle_current;
    glDeleteTextures(n, names);
    if (!c) return;
    gles_known_fb_deleted();    /* a deleted texture leaves the bound framebuffer */
    for (GLsizei i = 0; i < n; i++) {
        for (unsigned u = 0; names[i] && u < GLES_KNOWN_UNITS; u++) {
            if (c->known_tex[u] == names[i]) c->known_tex[u] = 0;
        }
    }
}
/* Pixel store state: index in known_store_value, -1 for a name that is not kept. */
static int gles_known_store(GLenum pname)
{
    switch (pname) {
    case GL_UNPACK_ALIGNMENT: return 0;
    case GL_PACK_ALIGNMENT: return 1;
    case GL_UNPACK_ROW_LENGTH: return 2;
    case GL_PACK_ROW_LENGTH: return 3;
    case GL_UNPACK_SKIP_ROWS: return 4;
    case GL_UNPACK_SKIP_PIXELS: return 5;
    }
    return -1;
}
/* A driver that answers for a name takes sets of it too (an ES 2 one without the row lengths does neither), so
 * a set is trusted once the name was asked for; a value GL refuses changes nothing. */
static void gles_known_PixelStorei(GLenum pname, GLint value)
{
    CGLContextObj c = angle_current;
    int i = gles_known_store(pname);
    glPixelStorei(pname, value);
    if (!c || i < 0) return;
    if (i < 2 ? value != 1 && value != 2 && value != 4 && value != 8 : value < 0) return;
    if (c->known_store_ok & (1u << i)) {
        c->known_store |= 1u << i;
        c->known_store_value[i] = value;
    }
}
/* Uniform locations are fixed from one link of a program to the next, and iOS asks for them at every draw. */
static void gles_known_program_changes(GLuint program)
{
    CGLContextObj c = angle_current;
    if (c && c->family->uniforms) g_hash_table_remove(c->family->uniforms, GUINT_TO_POINTER(program));
}
static void gles_known_LinkProgram(GLuint program)
{
    glLinkProgram(program);
    gles_known_program_changes(program);
}
static void gles_known_DeleteProgram(GLuint program)
{
    glDeleteProgram(program);
    gles_known_program_changes(program);
}
static GLint gles_known_GetUniformLocation(GLuint program, const GLchar *name)
{
    CGLContextObj c = angle_current;
    if (!c || !c->es2 || !name) return glGetUniformLocation(program, name);
    GHashTable **all = &c->family->uniforms;
    GHashTable *of = *all ? g_hash_table_lookup(*all, GUINT_TO_POINTER(program)) : NULL;
    gpointer v;
    if (of && g_hash_table_lookup_extended(of, name, NULL, &v)) {
        GLint known = GPOINTER_TO_INT(v) - 1;
        if (gles_known_check()) {
            gles_known_compare("a uniform's location", known, glGetUniformLocation(program, name));
        }
        return known;
    }
    GLint at = glGetUniformLocation(program, name);
    if (at < 0) {               /* no such uniform, or an error: only the first stays so */
        GLint linked = 0;
        if (glIsProgram(program)) glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) return at;
    }
    if (!of) {
        if (!*all) {
            *all = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_destroy);
        }
        of = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_hash_table_insert(*all, GUINT_TO_POINTER(program), of);
    }
    g_hash_table_insert(of, g_strdup(name), GINT_TO_POINTER(at + 1));
    return at;
}
static void gles_known_GetIntegerv(GLenum pname, GLint *v)
{
    CGLContextObj c = angle_current;
    GLint known;
    int store = gles_known_store(pname);
    if (c && store >= 0) {
        if (!(c->known_store & (1u << store))) {
            GLint got = -1;
            glGetIntegerv(pname, &got);
            if (got == -1) return;      /* refused: nothing is written, as the driver does */
            c->known_store |= 1u << store;
            c->known_store_ok |= 1u << store;
            c->known_store_value[store] = got;
        }
        known = c->known_store_value[store];
    } else if (c && pname == GL_ACTIVE_TEXTURE) {
        known = GL_TEXTURE0 + c->known_active;
    } else if (c && pname == GL_TEXTURE_BINDING_2D && c->known_active < GLES_KNOWN_UNITS) {
        known = c->known_tex[c->known_active];
    } else if (c && pname == (c->es2 ? GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS : GL_MAX_TEXTURE_UNITS)) {
        known = gles_known_units(c);
    } else {
        glGetIntegerv(pname, v);
        return;
    }
    if (gles_known_check()) {
        GLint real = 0;
        glGetIntegerv(pname, &real);
        gles_known_compare(pname == GL_ACTIVE_TEXTURE ? "the active unit" :
                           pname == GL_TEXTURE_BINDING_2D ? "a unit's texture" :
                           store >= 0 ? "a pixel store value" : "the number of units", known, real);
    }
    *v = known;
}
/*
 * Colour attachment 0, kept per framebuffer: CoreAnimation changes framebuffers many times a frame and the bridge
 * asks after each change. Framebuffers belong to one context, so only this context's calls can attach to one or
 * change which is bound; textures and renderbuffers are shared, so a deletion anywhere forgets everything.
 */
static void gles_known_fb_bound(GLenum target, GLuint name)
{
    CGLContextObj c = angle_current;
    /* GL_FRAMEBUFFER, GL_DRAW_FRAMEBUFFER. The read framebuffer is not the one asked about. */
    if (c && (target == GL_FRAMEBUFFER || target == 0x8CA9)) c->known_fb_name = name;
}
/* Before anything is attached to the framebuffer bound at `target`. */
static void gles_known_fb_attach(GLenum target, GLenum attachment)
{
    CGLContextObj c = angle_current;
    /* Only colour attachment 0 is kept, and depth, stencil and the other colours leave it alone. */
    if (!c || attachment != GL_COLOR_ATTACHMENT0) return;
    if (target != GL_FRAMEBUFFER && target != 0x8CA9) {
        gles_known_fb_deleted();    /* which one is not kept: forget all */
        return;
    }
    for (unsigned i = 0; i < GLES_KNOWN_FBS; i++) {
        if (c->known_fbs[i].name == c->known_fb_name) c->known_fbs[i].epoch = 0;
    }
}
static void gles_known_fb_removed(GLsizei n, const GLuint *names)
{
    CGLContextObj c = angle_current;
    for (GLsizei i = 0; c && names && i < n; i++) {
        if (names[i] == c->known_fb_name) c->known_fb_name = 0;      /* the binding goes back to 0 */
    }
    gles_known_fb_deleted();
}
/* Colour attachment 0 of the bound framebuffer: `ask` is the driver's call. An answer that is an error (the
 * default framebuffer) writes nothing and is not kept. */
typedef void (*GLESFbAsk)(GLenum, GLenum, GLenum, GLint *);
static void gles_known_attachment(GLESFbAsk ask, GLenum target, GLenum attachment, GLenum pname, GLint *v)
{
    CGLContextObj c = angle_current;
    /* 0x8CD0, 0x8CD1: GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, _NAME */
    if (!c || !v || target != GL_FRAMEBUFFER || attachment != GL_COLOR_ATTACHMENT0 ||
        (pname != 0x8CD0 && pname != 0x8CD1)) {
        ask(target, attachment, pname, v);
        return;
    }
    unsigned i = pname - 0x8CD0, k;
    unsigned epoch = __atomic_load_n(&gles_known_fb_epoch, __ATOMIC_RELAXED);
    for (k = 0; k < GLES_KNOWN_FBS; k++) {
        if (c->known_fbs[k].epoch == epoch && c->known_fbs[k].name == c->known_fb_name) break;
    }
    if (k < GLES_KNOWN_FBS && (c->known_fbs[k].have & (1u << i))) {
        if (gles_known_check()) {
            GLint real = -1;
            ask(target, attachment, pname, &real);
            gles_known_compare(i ? "the attached texture" : "the attachment's type", c->known_fbs[k].value[i], real);
        }
        *v = c->known_fbs[k].value[i];
        return;
    }
    GLint got = -1;
    ask(target, attachment, pname, &got);
    if (got == -1) return;
    if (k == GLES_KNOWN_FBS) {
        k = c->known_fb_next++ % GLES_KNOWN_FBS;
        c->known_fbs[k].name = c->known_fb_name;
        c->known_fbs[k].epoch = epoch;
        c->known_fbs[k].have = 0;
    }
    c->known_fbs[k].have |= 1u << i;
    c->known_fbs[k].value[i] = got;
    *v = got;
}
#undef glActiveTexture
#define glActiveTexture gles_known_ActiveTexture
#undef glBindTexture
#define glBindTexture gles_known_BindTexture
#undef glDeleteTextures
#define glDeleteTextures gles_known_DeleteTextures
#undef glGetIntegerv
#define glGetIntegerv gles_known_GetIntegerv
#undef glPixelStorei
#define glPixelStorei gles_known_PixelStorei
#undef glLinkProgram
#define glLinkProgram gles_known_LinkProgram
#undef glDeleteProgram
#define glDeleteProgram gles_known_DeleteProgram
#undef glGetUniformLocation
#define glGetUniformLocation gles_known_GetUniformLocation
#else
static inline void gles_known_fb_bound(GLenum target, GLuint name) {}
static inline void gles_known_fb_attach(GLenum target, GLenum attachment) {}
static inline void gles_known_fb_removed(GLsizei n, const GLuint *names) {}
static inline void gles_known_fb_deleted(void) {}
#endif

static void gles_eagl_family_unref(GLESEaglFamily *f)
{
    if (--f->refs) return;
    for (int i = 0; i < 2; i++) {
        gles_eagl2_release(f->sg[i]);
        if (f->rect_size[i]) g_hash_table_unref(f->rect_size[i]);
    }
#ifdef GLES_HOST_EGL
    if (f->uniforms) g_hash_table_destroy(f->uniforms);
#endif
    g_free(f);
}

static bool gles_angle_create(CGLContextObj share, bool es2, CGLContextObj *out)
{
    GLESEaglFamily *f = share ? share->family : g_new0(GLESEaglFamily, 1);
    void *sg_new = NULL;
    f->refs++;
    if (share && share->es2 != es2 && !f->sg[es2] && !f->warned) {
        f->warned = true;
        fprintf(stderr, "[gles-eagl] an ES1 and an ES2 context in one guest sharegroup: EAGL cannot share "
                "between APIs, so their objects stay apart on the host\n");
    }
#ifdef GLES_HOST_EGL
    if (!es2 && !gles_egl_es1()) {      /* every way to an ES1 context: the host's cannot be used */
        gles_eagl_family_unref(f);
        return false;
    }
#endif
    void *ctx = gles_eagl2_create(es2, f->sg[es2], f->sg[es2] ? NULL : &sg_new);
    if (!ctx) {
        gles_eagl_family_unref(f);
        return false;
    }
    if (sg_new) f->sg[es2] = sg_new;
#ifdef GLES_HOST_EGL
#define GLES_OES_LOAD(type, name) gles_oes_##name = (type)gles_egl_proc(#name);
    if (!es2) {
        GLES_OES_FUNCTIONS(GLES_OES_LOAD)
        gles_egl_load_es1_blend();
    }
#undef GLES_OES_LOAD
#endif
    if (!f->rect_size[es2]) f->rect_size[es2] = g_hash_table_new(g_direct_hash, g_direct_equal);
    CGLContextObj c = g_new0(struct GLESAngleContext, 1);
    c->eagl = ctx;
    c->serial = __atomic_fetch_add(&eagl_next_serial, 1, __ATOMIC_RELAXED);
    c->family = f;
    c->refs = 1;
    c->es2 = es2;
    c->rect_size = g_hash_table_ref(f->rect_size[es2]);
    *out = c;
    return true;
}
static int CGLSetCurrentContext(CGLContextObj c)
{
    uint64_t want = c ? c->serial : 0;
    if (eagl_current_serial == want) {
        angle_current = c;
        return 0;
    }
    if (eagl_current_serial) glFlush();     /* the outgoing context: its changes, before another uses them */
    if (!gles_eagl2_set_current(c ? c->eagl : NULL)) {
#ifdef GLES_HOST_EGL
        /* Nothing current rather than the last context: no GL of this call may land in another's. */
        gles_egl_set_current(NULL);
        eagl_current_serial = 0;
        angle_current = NULL;
#endif
        return -1;
    }
    eagl_current_serial = want;
    angle_current = c;
    return 0;
}
#ifdef GLES_HOST_EGL
/* This thread stops having a context current. Its own state only: no lock of the bridge's (src/egl_ctx.cpp). */
void gles_host_thread_release(void)
{
    gles_egl_set_current(NULL);    /* flushes */
    eagl_current_serial = 0;
    angle_current = NULL;
}
/* The bridge is letting go of its lock (src/gles_entry.c): the next call may come on another thread. A guest GL
 * thread keeps its context all the same, and lets go when it leaves guest code (src/egl_ctx.cpp). */
void gles_host_thread_leave(void)
{
    if (!eagl_current_serial || gles_egl_keep()) return;
    gles_host_thread_release();
}
#endif
static CGLContextObj CGLRetainContext(CGLContextObj c) { c->refs++; return c; }
static void CGLReleaseContext(CGLContextObj c)
{
    if (--c->refs) return;
    if (eagl_current_serial == c->serial) CGLSetCurrentContext(NULL);
    if (angle_current == c) angle_current = NULL;
    /* Another thread that last had it current keeps EAGL's own reference until it switches. */
    gles_eagl2_release(c->eagl);
    g_hash_table_unref(c->rect_size);
    gles_eagl_family_unref(c->family);
    g_free(c);
}
/* Desktop clip-plane setters receive doubles reconstructed from guest floats. */
static void gles_angle_clip_plane(GLenum plane, const double *value)
{
    GLfloat f[4] = {value[0], value[1], value[2], value[3]};
    glClipPlanef(plane, f);
}
#define glClipPlane gles_angle_clip_plane

/* ES stores an unsized image in its own format (and BGRA texels only in BGRA storage,
 * EXT_texture_format_BGRA8888), where the executor names the desktop's RGBA storage for any of
 * them. Each samples as it did from RGBA storage: RGB and luminance with alpha 1, alpha as (0, 0, 0, a). */
/*
 * ES 1.1 has no GL_UNPACK_ROW_LENGTH, and ANGLE refuses it in an ES1 context (GL_INVALID_ENUM), where the bridge
 * sets it around every upload (gles_unpack_apply, gles_unpack_tight): the error was blamed on the guest's upload,
 * which the bridge then reported failed and uncharged though the host had made it. An ES1 context keeps the row
 * length itself, and an upload with one longer than the image is repacked into tight rows first (the bridge sets
 * GL_UNPACK_ALIGNMENT 1 with a row length, gles_unpack_layout).
 */
static void gles_angle_PixelStorei(GLenum pname, GLint value)
{
    if (pname == GL_UNPACK_ROW_LENGTH && angle_current && !angle_current->es2) {
        angle_current->row_length = value;
        return;
    }
    glPixelStorei(pname, value);
}
#undef glPixelStorei
#define glPixelStorei gles_angle_PixelStorei

/* Bytes in a texel of an ES upload, 0 for anything else. */
static size_t gles_angle_texel_bytes(GLenum fmt, GLenum type)
{
    size_t n = fmt == GL_RGBA || fmt == GL_BGRA_EXT ? 4 : fmt == GL_RGB ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2 :
               fmt == GL_ALPHA || fmt == GL_LUMINANCE ? 1 : 0;
    switch (type) {
    case GL_UNSIGNED_BYTE: return n;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    case 0x8D61 /* GL_HALF_FLOAT_OES */: case GL_HALF_FLOAT: return n * 2;
    case GL_FLOAT: return n * 4;
    default: return 0;
    }
}

/* PIXELS as tight rows, in *TIGHT (freed by the caller), where an ES1 context's row length says they aren't. */
static const void *gles_angle_unpack(GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *pixels,
                                     uint8_t **tight)
{
    size_t bpp = gles_angle_texel_bytes(fmt, type);
    GLint rl = angle_current && !angle_current->es2 ? angle_current->row_length : 0;
    *tight = NULL;
    if (!pixels || w <= 0 || h <= 0 || rl <= w || !bpp) return pixels;
    *tight = g_malloc((size_t)w * h * bpp);
    for (GLsizei y = 0; y < h; y++) {
        memcpy(*tight + (size_t)y * w * bpp, (const uint8_t *)pixels + (size_t)y * rl * bpp, (size_t)w * bpp);
    }
    return *tight;
}

#ifdef GLES_HOST_EGL
static bool gles_egl_has(const char *name)
{
    const char *list = (const char *)glGetString(GL_EXTENSIONS), *p = list;
    size_t n = strlen(name);
    for (; p && (p = strstr(p, name)); p += n) {
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return true;
    }
    return false;
}
/* BGRA texels as RGBA, for a host that will not store BGRA texels in GL_RGBA storage as
 * APPLE_texture_format_BGRA8888 does (EXT_texture_format_BGRA8888 wants BGRA storage, which then refuses
 * RGBA sub-images). *FMT becomes GL_RGBA; the texels are copied, in the same unpack layout, into *SWAPPED. */
static const void *gles_egl_bgra(GLsizei w, GLsizei h, GLenum *fmt, GLenum type, const void *pixels,
                                 uint8_t **swapped)
{
    bool es2 = angle_current && angle_current->es2;
    *swapped = NULL;
    if (*fmt != GL_BGRA_EXT || type != GL_UNSIGNED_BYTE) return pixels;
    if (gles_egl_bgra_in_rgba()) return pixels;
    *fmt = GL_RGBA;
    if (!pixels || w <= 0 || h <= 0) return pixels;
    GLint rl = 0, align = 4, skip_rows = 0, skip_pixels = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    if (es2) {
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rl);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skip_rows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skip_pixels);
    }
    size_t stride = ((size_t)(rl > 0 ? rl : w) * 4 + align - 1) / align * align;
    size_t first = (size_t)skip_rows * stride + (size_t)skip_pixels * 4;
    uint8_t *out = g_malloc(first + stride * (h - 1) + (size_t)w * 4);
    for (GLsizei y = 0; y < h; y++) {
        const uint8_t *s = (const uint8_t *)pixels + first + (size_t)y * stride;
        uint8_t *d = out + first + (size_t)y * stride;
        for (GLsizei x = 0; x < w; x++, s += 4, d += 4) {
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
        }
    }
    *swapped = out;
    return out;
}
#endif

static void gles_angle_tex_image_2d(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                                    GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    g_autofree uint8_t *tight = NULL;
    /* APPLE_texture_format_BGRA8888: BGRA texels go into GL_RGBA storage (not EXT's GL_BGRA_EXT). */
    if (fmt == GL_BGRA_EXT && (ifmt == GL_BGRA_EXT || ifmt == 0x93A1 /* GL_BGRA8_EXT */)) ifmt = GL_RGBA;
    if (ifmt == GL_RGBA && (fmt == GL_RGB || fmt == GL_ALPHA ||
                            fmt == GL_LUMINANCE || fmt == GL_LUMINANCE_ALPHA)) ifmt = fmt;
    const void *px = gles_angle_unpack(w, h, fmt, type, pixels, &tight);
#ifdef GLES_HOST_EGL
    g_autofree uint8_t *swapped = NULL;
    px = gles_egl_bgra(w, h, &fmt, type, px, &swapped);
#endif
    glTexImage2D(target, level, ifmt, w, h, border, fmt, type, px);
}
#undef glTexImage2D
#define glTexImage2D gles_angle_tex_image_2d

/* The framebuffer objects are OES_framebuffer_object in an ES1 context and core in an ES 2.0 one,
 * and ANGLE takes each name only where it belongs. */
static bool gles_angle_es2(void) { return angle_current && angle_current->es2; }
#define gles_fixed_host() (!gles_angle_es2())
static GLboolean gles_angle_IsFramebuffer(GLuint a) { return gles_angle_es2() ? glIsFramebuffer(a) : glIsFramebufferOES(a); }
static GLboolean gles_angle_IsRenderbuffer(GLuint a) { return gles_angle_es2() ? glIsRenderbuffer(a) : glIsRenderbufferOES(a); }
static void gles_angle_GenerateMipmap(GLenum a) { if (gles_angle_es2()) glGenerateMipmap(a); else glGenerateMipmapOES(a); }
static void gles_angle_GenFramebuffers(GLsizei a, GLuint *b) { if (gles_angle_es2()) glGenFramebuffers(a, b); else glGenFramebuffersOES(a, b); }
static void gles_angle_BindFramebuffer(GLenum a, GLuint b) { gles_known_fb_bound(a, b); if (gles_angle_es2()) glBindFramebuffer(a, b); else glBindFramebufferOES(a, b); }
static void gles_angle_FramebufferTexture2D(GLenum a, GLenum b, GLenum c, GLuint d, GLint e)
{
    gles_known_fb_attach(a, b);
    if (c == 0x84F5) c = GL_TEXTURE_2D;         /* GL_TEXTURE_RECTANGLE: a 2D texture here (below) */
    if (gles_angle_es2()) glFramebufferTexture2D(a, b, c, d, e); else glFramebufferTexture2DOES(a, b, c, d, e);
}
static void gles_angle_GenRenderbuffers(GLsizei a, GLuint *b) { if (gles_angle_es2()) glGenRenderbuffers(a, b); else glGenRenderbuffersOES(a, b); }
static void gles_angle_BindRenderbuffer(GLenum a, GLuint b) { if (gles_angle_es2()) glBindRenderbuffer(a, b); else glBindRenderbufferOES(a, b); }
static void gles_angle_RenderbufferStorage(GLenum a, GLenum b, GLsizei c, GLsizei d) { if (gles_angle_es2()) glRenderbufferStorage(a, b, c, d); else glRenderbufferStorageOES(a, b, c, d); }
static void gles_angle_FramebufferRenderbuffer(GLenum a, GLenum b, GLenum c, GLuint d) { gles_known_fb_attach(a, b); if (gles_angle_es2()) glFramebufferRenderbuffer(a, b, c, d); else glFramebufferRenderbufferOES(a, b, c, d); }
static GLenum gles_angle_CheckFramebufferStatus(GLenum a) { return gles_angle_es2() ? glCheckFramebufferStatus(a) : glCheckFramebufferStatusOES(a); }
static void gles_angle_DeleteFramebuffers(GLsizei a, const GLuint *b) { gles_known_fb_removed(a, b); if (gles_angle_es2()) glDeleteFramebuffers(a, b); else glDeleteFramebuffersOES(a, b); }
static void gles_angle_DeleteRenderbuffers(GLsizei a, const GLuint *b) { gles_known_fb_deleted(); if (gles_angle_es2()) glDeleteRenderbuffers(a, b); else glDeleteRenderbuffersOES(a, b); }
static void gles_angle_GetRenderbufferParameteriv(GLenum a, GLenum b, GLint *c) { if (gles_angle_es2()) glGetRenderbufferParameteriv(a, b, c); else glGetRenderbufferParameterivOES(a, b, c); }
static void gles_angle_GetFramebufferAttachmentParameteriv(GLenum a, GLenum b, GLenum c, GLint *d)
{
#ifdef GLES_HOST_EGL
    gles_known_attachment(gles_angle_es2() ? glGetFramebufferAttachmentParameteriv
                                           : glGetFramebufferAttachmentParameterivOES, a, b, c, d);
    if (gles_angle_es2()) return;
#else
    if (gles_angle_es2()) {
        glGetFramebufferAttachmentParameteriv(a, b, c, d);
        return;
    }
    glGetFramebufferAttachmentParameterivOES(a, b, c, d);
#endif
#ifdef GLES_HOST_EGL
    /* The Android emulator's ES 1.1 answers a texture's target for its type: nothing is drawn back then. */
    if (c == 0x8CD0 /* ..._OBJECT_TYPE */ && d && *d == GL_TEXTURE_2D) *d = GL_TEXTURE;
#endif
}
#undef glIsFramebufferOES
#define glIsFramebufferOES gles_angle_IsFramebuffer
#undef glIsRenderbufferOES
#define glIsRenderbufferOES gles_angle_IsRenderbuffer
#undef glGenerateMipmapOES
#define glGenerateMipmapOES gles_angle_GenerateMipmap
#undef glGenFramebuffersOES
#define glGenFramebuffersOES gles_angle_GenFramebuffers
#undef glBindFramebufferOES
#define glBindFramebufferOES gles_angle_BindFramebuffer
#undef glFramebufferTexture2DOES
#define glFramebufferTexture2DOES gles_angle_FramebufferTexture2D
#undef glGenRenderbuffersOES
#define glGenRenderbuffersOES gles_angle_GenRenderbuffers
#undef glBindRenderbufferOES
#define glBindRenderbufferOES gles_angle_BindRenderbuffer
#undef glRenderbufferStorageOES
#define glRenderbufferStorageOES gles_angle_RenderbufferStorage
#undef glFramebufferRenderbufferOES
#define glFramebufferRenderbufferOES gles_angle_FramebufferRenderbuffer
#undef glCheckFramebufferStatusOES
#define glCheckFramebufferStatusOES gles_angle_CheckFramebufferStatus
#undef glDeleteFramebuffersOES
#define glDeleteFramebuffersOES gles_angle_DeleteFramebuffers
#undef glDeleteRenderbuffersOES
#define glDeleteRenderbuffersOES gles_angle_DeleteRenderbuffers
#undef glGetRenderbufferParameterivOES
#define glGetRenderbufferParameterivOES gles_angle_GetRenderbufferParameteriv
#undef glGetFramebufferAttachmentParameterivOES
#define glGetFramebufferAttachmentParameterivOES gles_angle_GetFramebufferAttachmentParameteriv

static void gles_angle_get_clip_plane(GLenum plane, double *value)
{
    GLfloat f[4];
    glGetClipPlanef(plane, f);
    for (unsigned i = 0; i < 4; i++) value[i] = f[i];
}
#define glGetClipPlane gles_angle_get_clip_plane

/*
 * BGRA readback. EXT_read_format_bgra is listed everywhere, but Apple's Metal-backed GLES (A18, iOS 27) takes
 * GL_BGRA_EXT in glReadPixels only from a framebuffer whose storage is BGRA (GL_INVALID_ENUM from an RGBA8 one,
 * such as the drawable's texture); the simulator's software renderer takes it from any. The framebuffer's own
 * preferred format (IMPLEMENTATION_COLOR_READ_FORMAT, OES_read_format in ES1, core in ES3) says which it is:
 * when it is not BGRA, read RGBA and swap R and B in place.
 */
#ifdef GLES_HOST_EGL
static bool gles_angle_es2(void);
static bool gles_egl_has(const char *name);
static bool gles_egl_reads_bgra(void)
{
    CGLContextObj c = angle_current;
    if (!c) return true;
    if (!c->reads_bgra) c->reads_bgra = gles_egl_has("GL_EXT_read_format_bgra") ? 1 : -1;
    return c->reads_bgra > 0;
}
#endif
static void gles_eagl_swap_rb(uint8_t *p, size_t w, size_t rows, size_t stride)
{
    for (size_t y = 0; y < rows; y++, p += stride) {
#ifdef GLES_HOST_EGL
        /* Every presented frame comes through here off Apple: a word at a time, which compilers vectorise
         * (the byte swap below does about 0.45 ns a pixel on arm64, this 0.12). Little-endian. */
        for (size_t x = 0; x < w; x++) {
            uint32_t v;
            memcpy(&v, p + x * 4, 4);
            v = (v & 0xff00ff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
            memcpy(p + x * 4, &v, 4);
        }
#else
        for (size_t x = 0; x < w; x++) {
            uint8_t t = p[x * 4];
            p[x * 4] = p[x * 4 + 2];
            p[x * 4 + 2] = t;
        }
#endif
    }
}
#ifdef GLES_HOST_EGL
/* 565 out of a framebuffer that is not 565 (an RGB565 drawable's storage is RGB8 here): Apple and desktop GL
 * pack it, ES hosts refuse the format pair, so read RGBA and pack, rounding as GL converts. */
static void gles_egl_read_565(GLint x, GLint y, GLsizei w, GLsizei h, void *dst)
{
    GLint rl = 0, align = 4;
    if (!dst || w <= 0 || h <= 0) return;
    if (gles_angle_es2()) glGetIntegerv(GL_PACK_ROW_LENGTH, &rl);
    glGetIntegerv(GL_PACK_ALIGNMENT, &align);
    size_t stride = ((size_t)(rl > 0 ? rl : w) * 2 + align - 1) / align * align;
    g_autofree uint8_t *rgba = g_try_malloc((size_t)w * h * 4);
    if (!rgba) return;
    if (gles_angle_es2()) glPixelStorei(GL_PACK_ROW_LENGTH, 0);  /* tight rows of RGBA */
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glPixelStorei(GL_PACK_ALIGNMENT, align);
    if (gles_angle_es2()) glPixelStorei(GL_PACK_ROW_LENGTH, rl);
    for (GLsizei r = 0; r < h; r++) {
        const uint8_t *p = rgba + (size_t)r * w * 4;
        uint16_t *d = (uint16_t *)((uint8_t *)dst + (size_t)r * stride);
        for (GLsizei c = 0; c < w; c++, p += 4) {
            d[c] = (uint16_t)((p[0] * 31 + 127) / 255 << 11 | (p[1] * 63 + 127) / 255 << 5 | (p[2] * 31 + 127) / 255);
        }
    }
}
#endif
static void gles_eagl_ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *dst)
{
#ifdef GLES_HOST_EGL
    if (fmt == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5) {
        GLint pref = 0, pref_type = 0;
        if (gles_angle_es2() || gles_egl_has("GL_OES_read_format")) {
            glGetIntegerv(0x8B9B /* GL_IMPLEMENTATION_COLOR_READ_FORMAT */, &pref);
            glGetIntegerv(0x8B9A /* GL_IMPLEMENTATION_COLOR_READ_TYPE */, &pref_type);
        }
        if (pref != GL_RGB || pref_type != GL_UNSIGNED_SHORT_5_6_5) {
            gles_egl_read_565(x, y, w, h, dst);
            return;
        }
    }
#endif
    if (fmt == GL_BGRA_EXT && type == GL_UNSIGNED_BYTE) {
        GLint pref = 0;
#ifdef GLES_HOST_EGL
        /* An ES 1.1 driver without OES_read_format has no such query (and would raise an error the guest
         * would see); and BGRA is only known to be readable as bytes when that is the preferred pair.
         * Without EXT_read_format_bgra it never is: not asked, as the answer costs a wait. */
        if (!gles_egl_reads_bgra()) {
        } else if (gles_angle_es2() || gles_egl_has("GL_OES_read_format")) {
            GLint pref_type = 0;
            glGetIntegerv(0x8B9B /* GL_IMPLEMENTATION_COLOR_READ_FORMAT */, &pref);
            glGetIntegerv(0x8B9A /* GL_IMPLEMENTATION_COLOR_READ_TYPE */, &pref_type);
            if (pref_type != GL_UNSIGNED_BYTE) pref = 0;
        }
#else
        glGetIntegerv(0x8B9B /* GL_IMPLEMENTATION_COLOR_READ_FORMAT */, &pref);
#endif
        if (pref != GL_BGRA_EXT) {
            GLint rl = 0, align = 4;
            glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
            if (gles_angle_es2()) glGetIntegerv(GL_PACK_ROW_LENGTH, &rl);
            glGetIntegerv(GL_PACK_ALIGNMENT, &align);
            if (dst && w > 0 && h > 0) {
                size_t stride = (size_t)(rl > 0 ? rl : w) * 4;
                stride = (stride + align - 1) / align * align;
                uint64_t gp_s0 = GP_T0();
                gles_eagl_swap_rb(dst, w, h, stride);
                GP_ADD(GP_SWAP, gp_s0);
            }
            return;
        }
    }
    glReadPixels(x, y, w, h, fmt, type, dst);
}
#undef glReadPixels
#define glReadPixels gles_eagl_ReadPixels


/* APPLE_fence with every fence complete (iOS has neither APPLE_fence nor NV_fence). An object other than a
 * fence is never pending: the executor copies the guest's texels and arrays into the host at each call, so
 * the guest may always reuse the memory it named. Names are per process, like the browser build's. */
#define GL_FENCE_APPLE 0x8A0B
static GLuint eagl_next_fence = 1;
static GHashTable *eagl_fences;
static void glGenFencesAPPLE(GLsizei n, GLuint *names)
{
    if (!eagl_fences) eagl_fences = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (GLsizei i = 0; i < n; i++) {
        names[i] = eagl_next_fence++;
        g_hash_table_add(eagl_fences, GUINT_TO_POINTER(names[i]));
    }
}
static void glDeleteFencesAPPLE(GLsizei n, const GLuint *names)
{
    for (GLsizei i = 0; eagl_fences && i < n; i++) g_hash_table_remove(eagl_fences, GUINT_TO_POINTER(names[i]));
}
static void glSetFenceAPPLE(GLuint fence) { (void)fence; }
static GLboolean glIsFenceAPPLE(GLuint fence)
{
    return eagl_fences && g_hash_table_contains(eagl_fences, GUINT_TO_POINTER(fence));
}
static GLboolean glTestFenceAPPLE(GLuint fence) { (void)fence; return GL_TRUE; }
static void glFinishFenceAPPLE(GLuint fence) { (void)fence; }
static GLboolean glTestObjectAPPLE(GLenum object, GLuint name) { (void)object; (void)name; return GL_TRUE; }
static void glFinishObjectAPPLE(GLenum object, GLint name) { (void)object; (void)name; }


/*
 * GL_TEXTURE_RECTANGLE (APPLE/ARB_texture_rectangle), which 2.x and 3.x CoreAnimation composites with
 * (contrib/it-gles/gles1x.c offers it) and the executor binds surfaces at, and which ES has no target for.
 * A rectangle texture is a 2D one: its binding and enable are the context's own, per unit, and an
 * operation on the target runs on that texture bound at 2D for the call. Defaults are a rectangle's
 * (linear, clamped, no mipmaps). A draw samples each unit's rectangle where it is on, as desktop GL
 * prefers it to 2D, with the texture matrix scaled by 1/width and 1/height, since rectangle coordinates
 * are texels: the matrix and the unit's 2D binding and enable are put back after.
 */
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#define GL_TEXTURE_BINDING_RECTANGLE_ARB 0x84F6
#define GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB 0x84F8
static unsigned gles_angle_unit(void)
{
    GLint unit = GL_TEXTURE0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    return (unsigned)(unit - GL_TEXTURE0) % G_N_ELEMENTS(angle_current->rect);
}
/* The current unit's rectangle texture at GL_TEXTURE_2D; the 2D binding it replaced. */
static GLint gles_angle_rect_begin(void)
{
    GLint old = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
    glBindTexture(GL_TEXTURE_2D, angle_current->rect[gles_angle_unit()]);
    return old;
}
static void gles_angle_BindTexture(GLenum target, GLuint name)
{
    if (target != GL_TEXTURE_RECTANGLE_ARB || !angle_current) {
        glBindTexture(target, name);
        return;
    }
    bool created = name && !glIsTexture(name);
    angle_current->rect[gles_angle_unit()] = name;
    if (created) {
        GLint old = gles_angle_rect_begin();
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, old);
    }
}
static void gles_angle_DeleteTextures(GLsizei n, const GLuint *names)
{
    for (GLsizei i = 0; angle_current && i < n; i++) {
        for (unsigned u = 0; u < G_N_ELEMENTS(angle_current->rect); u++) {
            if (angle_current->rect[u] == names[i]) angle_current->rect[u] = 0;
        }
        g_hash_table_remove(angle_current->rect_size, GUINT_TO_POINTER(names[i]));
    }
    glDeleteTextures(n, names);
}
static void gles_angle_Enable(GLenum cap)
{
    if (cap == GL_TEXTURE_RECTANGLE_ARB && angle_current) angle_current->rect_on[gles_angle_unit()] = true;
    else glEnable(cap);
}
static void gles_angle_Disable(GLenum cap)
{
    if (cap == GL_TEXTURE_RECTANGLE_ARB && angle_current) angle_current->rect_on[gles_angle_unit()] = false;
    else glDisable(cap);
}
static GLboolean gles_angle_IsEnabled(GLenum cap)
{
    if (cap == GL_TEXTURE_RECTANGLE_ARB && angle_current) return angle_current->rect_on[gles_angle_unit()];
    return glIsEnabled(cap);
}
/* The rectangle queries, or false for any other name. */
static bool gles_angle_rect_get(GLenum pname, GLint *v)
{
    if (!angle_current) return false;
    switch (pname) {
    case GL_TEXTURE_RECTANGLE_ARB: *v = angle_current->rect_on[gles_angle_unit()]; return true;
    case GL_TEXTURE_BINDING_RECTANGLE_ARB: *v = angle_current->rect[gles_angle_unit()]; return true;
    case GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB: glGetIntegerv(GL_MAX_TEXTURE_SIZE, v); return true;
    default: return false;
    }
}
static void gles_angle_GetIntegerv(GLenum pname, GLint *v)
{
    if (!gles_angle_rect_get(pname, v)) glGetIntegerv(pname, v);
}
static void gles_angle_GetFloatv(GLenum pname, GLfloat *v)
{
    GLint i;
    if (gles_angle_rect_get(pname, &i)) *v = i;
    else glGetFloatv(pname, v);
}
static void gles_angle_GetBooleanv(GLenum pname, GLboolean *v)
{
    GLint i;
    if (gles_angle_rect_get(pname, &i)) *v = i != 0;
    else glGetBooleanv(pname, v);
}
/* CALL with the rectangle target at 2D, or as it is. */
#define GLES_ANGLE_ON_RECT(target, call) do {                       \
        if ((target) == GL_TEXTURE_RECTANGLE_ARB && angle_current) {  \
            GLint old_ = gles_angle_rect_begin();                     \
            GLenum t_ = GL_TEXTURE_2D;                                \
            call;                                                     \
            glBindTexture(GL_TEXTURE_2D, old_);                       \
        } else {                                                      \
            GLenum t_ = (target);                                     \
            call;                                                     \
        }                                                             \
    } while (0)
static void gles_angle_rect_sized(GLenum target, GLint level, GLsizei w, GLsizei h)
{
    if (target == GL_TEXTURE_RECTANGLE_ARB && !level && angle_current) {
        GLuint name = angle_current->rect[gles_angle_unit()];
        g_hash_table_insert(angle_current->rect_size, GUINT_TO_POINTER(name),
                            GUINT_TO_POINTER((unsigned)w << 16 | (unsigned)h));
    }
}
static void gles_angle_TexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                                  GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    gles_angle_rect_sized(target, level, w, h);
    GLES_ANGLE_ON_RECT(target, gles_angle_tex_image_2d(t_, level, ifmt, w, h, border, fmt, type, pixels));
}
static void gles_angle_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                     GLenum fmt, GLenum type, const void *pixels)
{
    g_autofree uint8_t *tight = NULL;
    const void *px = gles_angle_unpack(w, h, fmt, type, pixels, &tight);
#ifdef GLES_HOST_EGL
    g_autofree uint8_t *swapped = NULL;
    px = gles_egl_bgra(w, h, &fmt, type, px, &swapped);
#endif
    GLES_ANGLE_ON_RECT(target, glTexSubImage2D(t_, level, x, y, w, h, fmt, type, px));
}
static void gles_angle_CopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                                      GLsizei w, GLsizei h, GLint border)
{
    gles_angle_rect_sized(target, level, w, h);
    GLES_ANGLE_ON_RECT(target, glCopyTexImage2D(t_, level, ifmt, x, y, w, h, border));
}
static void gles_angle_CopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x, GLint y,
                                         GLsizei w, GLsizei h)
{
    GLES_ANGLE_ON_RECT(target, glCopyTexSubImage2D(t_, level, xo, yo, x, y, w, h));
}
/* GL_TEXTURE_MAX_LEVEL, which gles-host.c caps at the highest level uploaded so that desktop GL, which samples an
 * incomplete texture as black, treats it as complete. ES 1.1 has none (ANGLE: GL_INVALID_ENUM, blamed on the upload
 * or glGenerateMipmap that set it), and needs none: an ES1 context disables an incomplete texture's unit, as the
 * devices did. There it is dropped and reads as GL's default, 1000 (a guest's own APPLE_texture_max_level in an ES1
 * context with it: kept per texture would be the next step, should an app need it). */
static bool gles_angle_es1_max_level(GLenum p) { return p == GL_TEXTURE_MAX_LEVEL && angle_current && !angle_current->es2; }
static void gles_angle_TexParameteri(GLenum target, GLenum p, GLint v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameteri(t_, p, v));
}
static void gles_angle_TexParameterf(GLenum target, GLenum p, GLfloat v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameterf(t_, p, v));
}
static void gles_angle_TexParameteriv(GLenum target, GLenum p, const GLint *v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameteriv(t_, p, v));
}
static void gles_angle_TexParameterfv(GLenum target, GLenum p, const GLfloat *v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameterfv(t_, p, v));
}
static void gles_angle_GetTexParameteriv(GLenum target, GLenum p, GLint *v)
{
    if (gles_angle_es1_max_level(p)) *v = 1000;
    else GLES_ANGLE_ON_RECT(target, glGetTexParameteriv(t_, p, v));
}
static void gles_angle_GetTexParameterfv(GLenum target, GLenum p, GLfloat *v)
{
    if (gles_angle_es1_max_level(p)) *v = 1000;
    else GLES_ANGLE_ON_RECT(target, glGetTexParameterfv(t_, p, v));
}

/* Each unit's rectangle, where on, at 2D for a draw (see above); the units swapped, as a mask. */
static unsigned gles_angle_rect_draw_begin(GLint old[], GLboolean was_on[], GLfloat matrix[][16])
{
    unsigned swapped = 0;
    GLint active = GL_TEXTURE0, mode = GL_MODELVIEW;
    if (!angle_current || angle_current->es2) return 0;
    for (unsigned u = 0; u < G_N_ELEMENTS(angle_current->rect); u++) {
        GLuint name = angle_current->rect[u];
        if (!angle_current->rect_on[u] || !name) continue;
        unsigned size = GPOINTER_TO_UINT(g_hash_table_lookup(angle_current->rect_size, GUINT_TO_POINTER(name)));
        GLfloat w = MAX(size >> 16, 1), h = MAX(size & 0xffff, 1), m[16];
        if (!swapped) {
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glGetIntegerv(GL_MATRIX_MODE, &mode);
            glMatrixMode(GL_TEXTURE);
        }
        swapped |= 1u << u;
        glActiveTexture(GL_TEXTURE0 + u);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &old[u]);
        was_on[u] = glIsEnabled(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, name);
        glEnable(GL_TEXTURE_2D);
        glGetFloatv(GL_TEXTURE_MATRIX, matrix[u]);
        for (unsigned c = 0; c < 4; c++) {          /* diag(1/w, 1/h, 1, 1) times the guest's matrix */
            m[c * 4 + 0] = matrix[u][c * 4 + 0] / w;
            m[c * 4 + 1] = matrix[u][c * 4 + 1] / h;
            m[c * 4 + 2] = matrix[u][c * 4 + 2];
            m[c * 4 + 3] = matrix[u][c * 4 + 3];
        }
        glLoadMatrixf(m);
    }
    if (swapped) {
        glActiveTexture(active);
        glMatrixMode(mode);
    }
    return swapped;
}
static void gles_angle_rect_draw_end(unsigned swapped, const GLint old[], const GLboolean was_on[],
                                     GLfloat matrix[][16])
{
    GLint active = GL_TEXTURE0, mode = GL_MODELVIEW;
    if (!swapped) return;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glMatrixMode(GL_TEXTURE);
    for (unsigned u = 0; u < G_N_ELEMENTS(angle_current->rect); u++) {
        if (!(swapped & (1u << u))) continue;
        glActiveTexture(GL_TEXTURE0 + u);
        glLoadMatrixf(matrix[u]);
        glBindTexture(GL_TEXTURE_2D, old[u]);
        if (!was_on[u]) glDisable(GL_TEXTURE_2D);
    }
    glActiveTexture(active);
    glMatrixMode(mode);
}
#define GLES_ANGLE_RECT_DRAW(call) do {                                         \
        GLint old_[8];                                                          \
        GLboolean on_[8];                                                       \
        GLfloat m_[8][16];                                                      \
        unsigned swapped_ = gles_angle_rect_draw_begin(old_, on_, m_);          \
        call;                                                                   \
        gles_angle_rect_draw_end(swapped_, old_, on_, m_);                      \
    } while (0)
static void gles_angle_DrawArrays(GLenum mode, GLint first, GLsizei count)
{
    GLES_ANGLE_RECT_DRAW(glDrawArrays(mode, first, count));
}
static void gles_angle_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    GLES_ANGLE_RECT_DRAW(glDrawElements(mode, count, type, indices));
}
#undef glBindTexture
#define glBindTexture gles_angle_BindTexture
#undef glDeleteTextures
#define glDeleteTextures gles_angle_DeleteTextures
#undef glEnable
#define glEnable gles_angle_Enable
#undef glDisable
#define glDisable gles_angle_Disable
#undef glIsEnabled
#define glIsEnabled gles_angle_IsEnabled
#undef glGetIntegerv
#define glGetIntegerv gles_angle_GetIntegerv
#undef glGetFloatv
#define glGetFloatv gles_angle_GetFloatv
#undef glGetBooleanv
#define glGetBooleanv gles_angle_GetBooleanv
#undef glTexImage2D
#define glTexImage2D gles_angle_TexImage2D
#undef glTexSubImage2D
#define glTexSubImage2D gles_angle_TexSubImage2D
#undef glCopyTexImage2D
#define glCopyTexImage2D gles_angle_CopyTexImage2D
#undef glCopyTexSubImage2D
#define glCopyTexSubImage2D gles_angle_CopyTexSubImage2D
#undef glTexParameteri
#define glTexParameteri gles_angle_TexParameteri
#undef glTexParameterf
#define glTexParameterf gles_angle_TexParameterf
#undef glTexParameteriv
#define glTexParameteriv gles_angle_TexParameteriv
#undef glTexParameterfv
#define glTexParameterfv gles_angle_TexParameterfv
#undef glGetTexParameteriv
#define glGetTexParameteriv gles_angle_GetTexParameteriv
#undef glGetTexParameterfv
#define glGetTexParameterfv gles_angle_GetTexParameterfv
#undef glDrawArrays
#define glDrawArrays gles_angle_DrawArrays
#undef glDrawElements
#define glDrawElements gles_angle_DrawElements

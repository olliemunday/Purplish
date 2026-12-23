/*
 * GLES_HOST_EGL: calls that only one of ES 1.1 and ES 2/3 has, made whatever the current context is (one
 * renderer serves both). Apple's and Mesa's libraries answer the wrong one with a GL error; Android's jump
 * through an empty table entry and crash. So on an EGL host each does nothing on a context of the other
 * API. Included by gles-host-eagl2.c.inc after the GL headers, before any of these calls.
 *
 * ES 1.1 has the separate blend calls only as OES extensions: those are used on its contexts when there.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#pragma once

/* ES 1.1's own: nothing on an ES 3 context. All return void. */
#define glAlphaFunc(...) (gles_egl_current_es1() ? glAlphaFunc(__VA_ARGS__) : (void)0)
#define glClientActiveTexture(...) (gles_egl_current_es1() ? glClientActiveTexture(__VA_ARGS__) : (void)0)
#define glClipPlanef(...) (gles_egl_current_es1() ? glClipPlanef(__VA_ARGS__) : (void)0)
#define glColor4f(...) (gles_egl_current_es1() ? glColor4f(__VA_ARGS__) : (void)0)
#define glColor4ub(...) (gles_egl_current_es1() ? glColor4ub(__VA_ARGS__) : (void)0)
#define glColorPointer(...) (gles_egl_current_es1() ? glColorPointer(__VA_ARGS__) : (void)0)
#define glDisableClientState(...) (gles_egl_current_es1() ? glDisableClientState(__VA_ARGS__) : (void)0)
#define glEnableClientState(...) (gles_egl_current_es1() ? glEnableClientState(__VA_ARGS__) : (void)0)
#define glFogf(...) (gles_egl_current_es1() ? glFogf(__VA_ARGS__) : (void)0)
#define glFogfv(...) (gles_egl_current_es1() ? glFogfv(__VA_ARGS__) : (void)0)
#define glFrustumf(...) (gles_egl_current_es1() ? glFrustumf(__VA_ARGS__) : (void)0)
#define glGetClipPlanef(...) (gles_egl_current_es1() ? glGetClipPlanef(__VA_ARGS__) : (void)0)
#define glGetLightfv(...) (gles_egl_current_es1() ? glGetLightfv(__VA_ARGS__) : (void)0)
#define glGetMaterialfv(...) (gles_egl_current_es1() ? glGetMaterialfv(__VA_ARGS__) : (void)0)
#define glGetTexEnvfv(...) (gles_egl_current_es1() ? glGetTexEnvfv(__VA_ARGS__) : (void)0)
#define glGetTexEnviv(...) (gles_egl_current_es1() ? glGetTexEnviv(__VA_ARGS__) : (void)0)
#define glLightModelf(...) (gles_egl_current_es1() ? glLightModelf(__VA_ARGS__) : (void)0)
#define glLightModelfv(...) (gles_egl_current_es1() ? glLightModelfv(__VA_ARGS__) : (void)0)
#define glLightf(...) (gles_egl_current_es1() ? glLightf(__VA_ARGS__) : (void)0)
#define glLightfv(...) (gles_egl_current_es1() ? glLightfv(__VA_ARGS__) : (void)0)
#define glLoadIdentity(...) (gles_egl_current_es1() ? glLoadIdentity(__VA_ARGS__) : (void)0)
#define glLoadMatrixf(...) (gles_egl_current_es1() ? glLoadMatrixf(__VA_ARGS__) : (void)0)
#define glLogicOp(...) (gles_egl_current_es1() ? glLogicOp(__VA_ARGS__) : (void)0)
#define glMaterialf(...) (gles_egl_current_es1() ? glMaterialf(__VA_ARGS__) : (void)0)
#define glMaterialfv(...) (gles_egl_current_es1() ? glMaterialfv(__VA_ARGS__) : (void)0)
#define glMatrixMode(...) (gles_egl_current_es1() ? glMatrixMode(__VA_ARGS__) : (void)0)
#define glMultMatrixf(...) (gles_egl_current_es1() ? glMultMatrixf(__VA_ARGS__) : (void)0)
#define glMultiTexCoord4f(...) (gles_egl_current_es1() ? glMultiTexCoord4f(__VA_ARGS__) : (void)0)
#define glNormal3f(...) (gles_egl_current_es1() ? glNormal3f(__VA_ARGS__) : (void)0)
#define glNormalPointer(...) (gles_egl_current_es1() ? glNormalPointer(__VA_ARGS__) : (void)0)
#define glOrthof(...) (gles_egl_current_es1() ? glOrthof(__VA_ARGS__) : (void)0)
#define glPointParameterf(...) (gles_egl_current_es1() ? glPointParameterf(__VA_ARGS__) : (void)0)
#define glPointParameterfv(...) (gles_egl_current_es1() ? glPointParameterfv(__VA_ARGS__) : (void)0)
#define glPointSize(...) (gles_egl_current_es1() ? glPointSize(__VA_ARGS__) : (void)0)
#define glPopMatrix(...) (gles_egl_current_es1() ? glPopMatrix(__VA_ARGS__) : (void)0)
#define glPushMatrix(...) (gles_egl_current_es1() ? glPushMatrix(__VA_ARGS__) : (void)0)
#define glRotatef(...) (gles_egl_current_es1() ? glRotatef(__VA_ARGS__) : (void)0)
#define glScalef(...) (gles_egl_current_es1() ? glScalef(__VA_ARGS__) : (void)0)
#define glShadeModel(...) (gles_egl_current_es1() ? glShadeModel(__VA_ARGS__) : (void)0)
#define glTexCoordPointer(...) (gles_egl_current_es1() ? glTexCoordPointer(__VA_ARGS__) : (void)0)
#define glTexEnvf(...) (gles_egl_current_es1() ? glTexEnvf(__VA_ARGS__) : (void)0)
#define glTexEnvfv(...) (gles_egl_current_es1() ? glTexEnvfv(__VA_ARGS__) : (void)0)
#define glTexEnviv(...) (gles_egl_current_es1() ? glTexEnviv(__VA_ARGS__) : (void)0)
#define glTranslatef(...) (gles_egl_current_es1() ? glTranslatef(__VA_ARGS__) : (void)0)
#define glVertexPointer(...) (gles_egl_current_es1() ? glVertexPointer(__VA_ARGS__) : (void)0)

static PFNGLBLENDEQUATIONOESPROC gles_oes_glBlendEquation;
static PFNGLBLENDEQUATIONSEPARATEOESPROC gles_oes_glBlendEquationSeparate;
static PFNGLBLENDFUNCSEPARATEOESPROC gles_oes_glBlendFuncSeparate;
#define GLES_EGL_EITHER(name, ...) \
    (!gles_egl_current_es1() ? name(__VA_ARGS__) : gles_oes_##name ? gles_oes_##name(__VA_ARGS__) : (void)0)
#define glBlendEquation(mode) GLES_EGL_EITHER(glBlendEquation, mode)
#define glBlendEquationSeparate(rgb, a) GLES_EGL_EITHER(glBlendEquationSeparate, rgb, a)
#define glBlendFuncSeparate(a, b, c, d) GLES_EGL_EITHER(glBlendFuncSeparate, a, b, c, d)

static inline void gles_egl_load_es1_blend(void)
{
    gles_oes_glBlendEquation = (PFNGLBLENDEQUATIONOESPROC)gles_egl_proc("glBlendEquationOES");
    gles_oes_glBlendEquationSeparate = (PFNGLBLENDEQUATIONSEPARATEOESPROC)gles_egl_proc("glBlendEquationSeparateOES");
    gles_oes_glBlendFuncSeparate = (PFNGLBLENDFUNCSEPARATEOESPROC)gles_egl_proc("glBlendFuncSeparateOES");
}

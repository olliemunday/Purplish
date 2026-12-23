/*
 * GLES_HOST_EGL: calls that only one of ES 1.1 and ES 2/3 has, made whatever the current context is (one
 * renderer serves both). Apple's and Mesa's libraries answer the wrong one with a GL error; Android's jump
 * through an empty table entry and crash. So on an EGL host each does nothing on a context of the other
 * API. Included by gles-host-eagl2.c.inc after the GL headers, before any of these calls.
 *
 * ES 1.1 has the separate blend calls only as OES extensions: those are used on its contexts when there.
 *
 * Where the driver has no usable ES 1.1, an ES1 guest context is an ES 3 one drawn by src/es1_*.cpp, and
 * gles_es1 is set while it is current: every call with an ES 1.1 meaning goes there.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#pragma once

#include "es1_gl.h"

/* ES 1.1's own: nothing on an ES 3 context. All return void. */
#define GLES_ES1_OWN(layer, driver, ...) \
    (gles_es1 ? layer(__VA_ARGS__) : gles_egl_current_es1() ? driver(__VA_ARGS__) : (void)0)
#define glAlphaFunc(...) GLES_ES1_OWN(es1_AlphaFunc, glAlphaFunc, __VA_ARGS__)
#define glClientActiveTexture(...) GLES_ES1_OWN(es1_ClientActiveTexture, glClientActiveTexture, __VA_ARGS__)
#define glClipPlanef(...) GLES_ES1_OWN(es1_ClipPlanef, glClipPlanef, __VA_ARGS__)
#define glColor4f(...) GLES_ES1_OWN(es1_Color4f, glColor4f, __VA_ARGS__)
#define glColor4ub(...) GLES_ES1_OWN(es1_Color4ub, glColor4ub, __VA_ARGS__)
#define glColorPointer(...) GLES_ES1_OWN(es1_ColorPointer, glColorPointer, __VA_ARGS__)
#define glDisableClientState(...) GLES_ES1_OWN(es1_DisableClientState, glDisableClientState, __VA_ARGS__)
#define glEnableClientState(...) GLES_ES1_OWN(es1_EnableClientState, glEnableClientState, __VA_ARGS__)
#define glFogf(...) GLES_ES1_OWN(es1_Fogf, glFogf, __VA_ARGS__)
#define glFogfv(...) GLES_ES1_OWN(es1_Fogfv, glFogfv, __VA_ARGS__)
#define glFrustumf(...) GLES_ES1_OWN(es1_Frustumf, glFrustumf, __VA_ARGS__)
#define glGetClipPlanef(...) GLES_ES1_OWN(es1_GetClipPlanef, glGetClipPlanef, __VA_ARGS__)
#define glGetLightfv(...) GLES_ES1_OWN(es1_GetLightfv, glGetLightfv, __VA_ARGS__)
#define glGetMaterialfv(...) GLES_ES1_OWN(es1_GetMaterialfv, glGetMaterialfv, __VA_ARGS__)
#define glGetTexEnvfv(...) GLES_ES1_OWN(es1_GetTexEnvfv, glGetTexEnvfv, __VA_ARGS__)
#define glGetTexEnviv(...) GLES_ES1_OWN(es1_GetTexEnviv, glGetTexEnviv, __VA_ARGS__)
#define glLightModelf(...) GLES_ES1_OWN(es1_LightModelf, glLightModelf, __VA_ARGS__)
#define glLightModelfv(...) GLES_ES1_OWN(es1_LightModelfv, glLightModelfv, __VA_ARGS__)
#define glLightf(...) GLES_ES1_OWN(es1_Lightf, glLightf, __VA_ARGS__)
#define glLightfv(...) GLES_ES1_OWN(es1_Lightfv, glLightfv, __VA_ARGS__)
#define glLoadIdentity() (gles_es1 ? es1_LoadIdentity() : gles_egl_current_es1() ? glLoadIdentity() : (void)0)
#define glLoadMatrixf(...) GLES_ES1_OWN(es1_LoadMatrixf, glLoadMatrixf, __VA_ARGS__)
#define glLogicOp(...) GLES_ES1_OWN(es1_LogicOp, glLogicOp, __VA_ARGS__)
#define glMaterialf(...) GLES_ES1_OWN(es1_Materialf, glMaterialf, __VA_ARGS__)
#define glMaterialfv(...) GLES_ES1_OWN(es1_Materialfv, glMaterialfv, __VA_ARGS__)
#define glMatrixMode(...) GLES_ES1_OWN(es1_MatrixMode, glMatrixMode, __VA_ARGS__)
#define glMultMatrixf(...) GLES_ES1_OWN(es1_MultMatrixf, glMultMatrixf, __VA_ARGS__)
#define glMultiTexCoord4f(...) GLES_ES1_OWN(es1_MultiTexCoord4f, glMultiTexCoord4f, __VA_ARGS__)
#define glNormal3f(...) GLES_ES1_OWN(es1_Normal3f, glNormal3f, __VA_ARGS__)
#define glNormalPointer(...) GLES_ES1_OWN(es1_NormalPointer, glNormalPointer, __VA_ARGS__)
#define glOrthof(...) GLES_ES1_OWN(es1_Orthof, glOrthof, __VA_ARGS__)
#define glPointParameterf(...) GLES_ES1_OWN(es1_PointParameterf, glPointParameterf, __VA_ARGS__)
#define glPointParameterfv(...) GLES_ES1_OWN(es1_PointParameterfv, glPointParameterfv, __VA_ARGS__)
#define glPointSize(...) GLES_ES1_OWN(es1_PointSize, glPointSize, __VA_ARGS__)
#define glPopMatrix() (gles_es1 ? es1_PopMatrix() : gles_egl_current_es1() ? glPopMatrix() : (void)0)
#define glPushMatrix() (gles_es1 ? es1_PushMatrix() : gles_egl_current_es1() ? glPushMatrix() : (void)0)
#define glRotatef(...) GLES_ES1_OWN(es1_Rotatef, glRotatef, __VA_ARGS__)
#define glScalef(...) GLES_ES1_OWN(es1_Scalef, glScalef, __VA_ARGS__)
#define glShadeModel(...) GLES_ES1_OWN(es1_ShadeModel, glShadeModel, __VA_ARGS__)
#define glTexCoordPointer(...) GLES_ES1_OWN(es1_TexCoordPointer, glTexCoordPointer, __VA_ARGS__)
#define glTexEnvf(...) GLES_ES1_OWN(es1_TexEnvf, glTexEnvf, __VA_ARGS__)
#define glTexEnvfv(...) GLES_ES1_OWN(es1_TexEnvfv, glTexEnvfv, __VA_ARGS__)
#define glTexEnviv(...) GLES_ES1_OWN(es1_TexEnviv, glTexEnviv, __VA_ARGS__)
#define glTranslatef(...) GLES_ES1_OWN(es1_Translatef, glTranslatef, __VA_ARGS__)
#define glVertexPointer(...) GLES_ES1_OWN(es1_VertexPointer, glVertexPointer, __VA_ARGS__)

/* Names ES 3 has too, where ES 1.1 means more or something else: the layer's on a layered context. */
#define GLES_ES1_SHARED(layer, driver, ...) (gles_es1 ? layer(__VA_ARGS__) : driver(__VA_ARGS__))
#define glActiveTexture(...) GLES_ES1_SHARED(es1_ActiveTexture, glActiveTexture, __VA_ARGS__)
#define glBindTexture(...) GLES_ES1_SHARED(es1_BindTexture, glBindTexture, __VA_ARGS__)
#define glCompressedTexImage2D(...) GLES_ES1_SHARED(es1_CompressedTexImage2D, glCompressedTexImage2D, __VA_ARGS__)
#define glCopyTexImage2D(...) GLES_ES1_SHARED(es1_CopyTexImage2D, glCopyTexImage2D, __VA_ARGS__)
#define glCopyTexSubImage2D(...) GLES_ES1_SHARED(es1_CopyTexSubImage2D, glCopyTexSubImage2D, __VA_ARGS__)
#define glDeleteTextures(...) GLES_ES1_SHARED(es1_DeleteTextures, glDeleteTextures, __VA_ARGS__)
#define glDisable(...) GLES_ES1_SHARED(es1_Disable, glDisable, __VA_ARGS__)
#define glDrawArrays(...) GLES_ES1_SHARED(es1_DrawArrays, glDrawArrays, __VA_ARGS__)
#define glDrawElements(...) GLES_ES1_SHARED(es1_DrawElements, glDrawElements, __VA_ARGS__)
#define glEnable(...) GLES_ES1_SHARED(es1_Enable, glEnable, __VA_ARGS__)
#define glGenerateMipmap(...) GLES_ES1_SHARED(es1_GenerateMipmap, glGenerateMipmap, __VA_ARGS__)
#define glGetBooleanv(...) GLES_ES1_SHARED(es1_GetBooleanv, glGetBooleanv, __VA_ARGS__)
#define glGetFloatv(...) GLES_ES1_SHARED(es1_GetFloatv, glGetFloatv, __VA_ARGS__)
#define glGetIntegerv(...) GLES_ES1_SHARED(es1_GetIntegerv, glGetIntegerv, __VA_ARGS__)
#define glGetString(...) GLES_ES1_SHARED(es1_GetString, glGetString, __VA_ARGS__)
#define glGetTexParameterfv(...) GLES_ES1_SHARED(es1_GetTexParameterfv, glGetTexParameterfv, __VA_ARGS__)
#define glGetTexParameteriv(...) GLES_ES1_SHARED(es1_GetTexParameteriv, glGetTexParameteriv, __VA_ARGS__)
#define glIsEnabled(...) GLES_ES1_SHARED(es1_IsEnabled, glIsEnabled, __VA_ARGS__)
#define glTexImage2D(...) GLES_ES1_SHARED(es1_TexImage2D, glTexImage2D, __VA_ARGS__)
#define glTexSubImage2D(...) GLES_ES1_SHARED(es1_TexSubImage2D, glTexSubImage2D, __VA_ARGS__)
#define glTexParameterf(...) GLES_ES1_SHARED(es1_TexParameterf, glTexParameterf, __VA_ARGS__)
#define glTexParameterfv(...) GLES_ES1_SHARED(es1_TexParameterfv, glTexParameterfv, __VA_ARGS__)
#define glTexParameteri(...) GLES_ES1_SHARED(es1_TexParameteri, glTexParameteri, __VA_ARGS__)
#define glTexParameteriv(...) GLES_ES1_SHARED(es1_TexParameteriv, glTexParameteriv, __VA_ARGS__)
#define glUseProgram(...) GLES_ES1_SHARED(es1_UseProgram, glUseProgram, __VA_ARGS__)
#define glGetError() (gles_es1 ? es1_GetError() : glGetError())

static PFNGLBLENDEQUATIONOESPROC gles_oes_glBlendEquation;
static PFNGLBLENDEQUATIONSEPARATEOESPROC gles_oes_glBlendEquationSeparate;
static PFNGLBLENDFUNCSEPARATEOESPROC gles_oes_glBlendFuncSeparate;
#define GLES_EGL_EITHER(name, ...) \
    (gles_es1 || !gles_egl_current_es1() ? name(__VA_ARGS__) : gles_oes_##name ? gles_oes_##name(__VA_ARGS__) : (void)0)
#define glBlendEquation(mode) GLES_EGL_EITHER(glBlendEquation, mode)
#define glBlendEquationSeparate(rgb, a) GLES_EGL_EITHER(glBlendEquationSeparate, rgb, a)
#define glBlendFuncSeparate(a, b, c, d) GLES_EGL_EITHER(glBlendFuncSeparate, a, b, c, d)

static inline void gles_egl_load_es1_blend(void)
{
    gles_oes_glBlendEquation = (PFNGLBLENDEQUATIONOESPROC)gles_egl_proc("glBlendEquationOES");
    gles_oes_glBlendEquationSeparate = (PFNGLBLENDEQUATIONSEPARATEOESPROC)gles_egl_proc("glBlendEquationSeparateOES");
    gles_oes_glBlendFuncSeparate = (PFNGLBLENDFUNCSEPARATEOESPROC)gles_egl_proc("glBlendFuncSeparateOES");
}

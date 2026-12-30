/*
 * OpenGL ES 1.1 drawn with OpenGL ES 3.0 (src/es1_*.cpp): the calls the bridge makes on an ES 1.1
 * context, for hosts off Apple whose driver has no usable ES 1.1. Written from the ES 1.1 specification.
 *
 * gles_es1 is this thread's layered context, or NULL when the current context is the driver's own (ES 1.1
 * or ES 2/3). vendor/gles-host-egl-api.h routes the bridge's GL calls here while it is set, src/egl_ctx.cpp
 * sets it with the context. Calls are made one at a time (the bridge's lock).
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#pragma once

#include <GLES3/gl3.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct es1_context;
struct es1_share;       /* what the contexts of one share group have in common: texture descriptions */

extern __thread struct es1_context *gles_es1;

struct es1_share *es1_share_new(void);
void es1_share_free(struct es1_share *share);
/* A context's state, the specification's defaults. The GL context need not be current. */
struct es1_context *es1_context_new(struct es1_share *share);
/* Deletes the context's programs: a context of its share group must be current. current = false when none
 * can be (the programs then stay until the group goes). */
void es1_context_free(struct es1_context *ctx, bool current);

/* The core function an OES entry point of ES 1.1 maps to (framebuffer objects, separate blending), else NULL. */
void *es1_proc(const char *name);

/* ES 1.1's own. */
void es1_AlphaFunc(GLenum func, GLfloat ref);
void es1_ClientActiveTexture(GLenum texture);
void es1_ClipPlanef(GLenum plane, const GLfloat *equation);
void es1_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void es1_Color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a);
void es1_ColorPointer(GLint size, GLenum type, GLsizei stride, const void *pointer);
void es1_DisableClientState(GLenum array);
void es1_EnableClientState(GLenum array);
void es1_Fogf(GLenum pname, GLfloat param);
void es1_Fogfv(GLenum pname, const GLfloat *params);
void es1_Frustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f);
void es1_GetClipPlanef(GLenum plane, GLfloat *equation);
void es1_GetLightfv(GLenum light, GLenum pname, GLfloat *params);
void es1_GetMaterialfv(GLenum face, GLenum pname, GLfloat *params);
void es1_GetTexEnvfv(GLenum target, GLenum pname, GLfloat *params);
void es1_GetTexEnviv(GLenum target, GLenum pname, GLint *params);
void es1_LightModelf(GLenum pname, GLfloat param);
void es1_LightModelfv(GLenum pname, const GLfloat *params);
void es1_Lightf(GLenum light, GLenum pname, GLfloat param);
void es1_Lightfv(GLenum light, GLenum pname, const GLfloat *params);
void es1_LoadIdentity(void);
void es1_LoadMatrixf(const GLfloat *m);
void es1_LogicOp(GLenum opcode);
void es1_Materialf(GLenum face, GLenum pname, GLfloat param);
void es1_Materialfv(GLenum face, GLenum pname, const GLfloat *params);
void es1_MatrixMode(GLenum mode);
void es1_MultMatrixf(const GLfloat *m);
void es1_MultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q);
void es1_Normal3f(GLfloat x, GLfloat y, GLfloat z);
void es1_NormalPointer(GLenum type, GLsizei stride, const void *pointer);
void es1_Orthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f);
void es1_PointParameterf(GLenum pname, GLfloat param);
void es1_PointParameterfv(GLenum pname, const GLfloat *params);
void es1_PointSize(GLfloat size);
void es1_PopMatrix(void);
void es1_PushMatrix(void);
void es1_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z);
void es1_Scalef(GLfloat x, GLfloat y, GLfloat z);
void es1_ShadeModel(GLenum mode);
void es1_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *pointer);
void es1_TexEnvf(GLenum target, GLenum pname, GLfloat param);
void es1_TexEnvfv(GLenum target, GLenum pname, const GLfloat *params);
void es1_TexEnviv(GLenum target, GLenum pname, const GLint *params);
void es1_Translatef(GLfloat x, GLfloat y, GLfloat z);
void es1_VertexPointer(GLint size, GLenum type, GLsizei stride, const void *pointer);
/* OES_draw_texture, for the bridge's glDrawTex*OES: window coordinates, z in [0, 1]. The bridge keeps each
 * texture's GL_TEXTURE_CROP_RECT_OES; crop returns it (NULL: none set, which draws the whole texture). */
void es1_DrawTexf(GLfloat x, GLfloat y, GLfloat z, GLfloat w, GLfloat h, const GLint *(*crop)(GLuint texture));

/* Names ES 3 has too, where ES 1.1 means more or something else by them. */
void es1_ActiveTexture(GLenum texture);
void es1_BindTexture(GLenum target, GLuint texture);
void es1_CompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
                              GLint border, GLsizei size, const void *data);
void es1_CopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width,
                        GLsizei height, GLint border);
void es1_CopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
                           GLsizei width, GLsizei height);
void es1_DeleteTextures(GLsizei n, const GLuint *textures);
void es1_Disable(GLenum cap);
void es1_DrawArrays(GLenum mode, GLint first, GLsizei count);
void es1_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices);
void es1_Enable(GLenum cap);
void es1_GenerateMipmap(GLenum target);
void es1_GetBooleanv(GLenum pname, GLboolean *data);
GLenum es1_GetError(void);
void es1_GetFloatv(GLenum pname, GLfloat *data);
void es1_GetIntegerv(GLenum pname, GLint *data);
const GLubyte *es1_GetString(GLenum name);
void es1_GetTexParameterfv(GLenum target, GLenum pname, GLfloat *params);
void es1_GetTexParameteriv(GLenum target, GLenum pname, GLint *params);
GLboolean es1_IsEnabled(GLenum cap);
void es1_TexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border,
                    GLenum format, GLenum type, const void *pixels);
void es1_TexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height,
                       GLenum format, GLenum type, const void *pixels);
void es1_TexParameterf(GLenum target, GLenum pname, GLfloat param);
void es1_TexParameterfv(GLenum target, GLenum pname, const GLfloat *params);
void es1_TexParameteri(GLenum target, GLenum pname, GLint param);
void es1_TexParameteriv(GLenum target, GLenum pname, const GLint *params);
void es1_UseProgram(GLuint program);

#ifdef __cplusplus
}
#endif

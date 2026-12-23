/*
 * OpenGL ES 1.1 drawn with ES 3 (es1_gl.h): not there yet; es1_context_new returns NULL, so no call
 * ever comes here.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#include "es1_gl.h"

extern "C" {

__thread struct es1_context *gles_es1;
struct es1_share *es1_share_new(void) { return 0; }
void es1_share_free(struct es1_share *share) {}
struct es1_context *es1_context_new(struct es1_share *share) { return 0; }
void es1_context_free(struct es1_context *ctx, bool current) {}
void *es1_proc(const char *name) { return 0; }
void es1_AlphaFunc(GLenum func, GLfloat ref) {}
void es1_ClientActiveTexture(GLenum texture) {}
void es1_ClipPlanef(GLenum plane, const GLfloat *equation) {}
void es1_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {}
void es1_Color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {}
void es1_ColorPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {}
void es1_DisableClientState(GLenum array) {}
void es1_EnableClientState(GLenum array) {}
void es1_Fogf(GLenum pname, GLfloat param) {}
void es1_Fogfv(GLenum pname, const GLfloat *params) {}
void es1_Frustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {}
void es1_GetClipPlanef(GLenum plane, GLfloat *equation) {}
void es1_GetLightfv(GLenum light, GLenum pname, GLfloat *params) {}
void es1_GetMaterialfv(GLenum face, GLenum pname, GLfloat *params) {}
void es1_GetTexEnvfv(GLenum target, GLenum pname, GLfloat *params) {}
void es1_GetTexEnviv(GLenum target, GLenum pname, GLint *params) {}
void es1_LightModelf(GLenum pname, GLfloat param) {}
void es1_LightModelfv(GLenum pname, const GLfloat *params) {}
void es1_Lightf(GLenum light, GLenum pname, GLfloat param) {}
void es1_Lightfv(GLenum light, GLenum pname, const GLfloat *params) {}
void es1_LoadIdentity(void) {}
void es1_LoadMatrixf(const GLfloat *m) {}
void es1_LogicOp(GLenum opcode) {}
void es1_Materialf(GLenum face, GLenum pname, GLfloat param) {}
void es1_Materialfv(GLenum face, GLenum pname, const GLfloat *params) {}
void es1_MatrixMode(GLenum mode) {}
void es1_MultMatrixf(const GLfloat *m) {}
void es1_MultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q) {}
void es1_Normal3f(GLfloat x, GLfloat y, GLfloat z) {}
void es1_NormalPointer(GLenum type, GLsizei stride, const void *pointer) {}
void es1_Orthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {}
void es1_PointParameterf(GLenum pname, GLfloat param) {}
void es1_PointParameterfv(GLenum pname, const GLfloat *params) {}
void es1_PointSize(GLfloat size) {}
void es1_PopMatrix(void) {}
void es1_PushMatrix(void) {}
void es1_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {}
void es1_Scalef(GLfloat x, GLfloat y, GLfloat z) {}
void es1_ShadeModel(GLenum mode) {}
void es1_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {}
void es1_TexEnvf(GLenum target, GLenum pname, GLfloat param) {}
void es1_TexEnvfv(GLenum target, GLenum pname, const GLfloat *params) {}
void es1_TexEnviv(GLenum target, GLenum pname, const GLint *params) {}
void es1_Translatef(GLfloat x, GLfloat y, GLfloat z) {}
void es1_VertexPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {}
void es1_DrawTexf(GLfloat x, GLfloat y, GLfloat z, GLfloat w, GLfloat h, const GLint *(*crop)(GLuint texture)) {}
void es1_ActiveTexture(GLenum texture) {}
void es1_BindTexture(GLenum target, GLuint texture) {}
void es1_CompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei size, const void *data) {}
void es1_CopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLsizei height, GLint border) {}
void es1_CopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height) {}
void es1_DeleteTextures(GLsizei n, const GLuint *textures) {}
void es1_Disable(GLenum cap) {}
void es1_DrawArrays(GLenum mode, GLint first, GLsizei count) {}
void es1_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {}
void es1_Enable(GLenum cap) {}
void es1_GenerateMipmap(GLenum target) {}
void es1_GetBooleanv(GLenum pname, GLboolean *data) {}
GLenum es1_GetError(void) { return 0; }
void es1_GetFloatv(GLenum pname, GLfloat *data) {}
void es1_GetIntegerv(GLenum pname, GLint *data) {}
const GLubyte *es1_GetString(GLenum name) { return 0; }
void es1_GetTexParameterfv(GLenum target, GLenum pname, GLfloat *params) {}
void es1_GetTexParameteriv(GLenum target, GLenum pname, GLint *params) {}
GLboolean es1_IsEnabled(GLenum cap) { return 0; }
void es1_TexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels) {}
void es1_TexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels) {}
void es1_TexParameterf(GLenum target, GLenum pname, GLfloat param) {}
void es1_TexParameterfv(GLenum target, GLenum pname, const GLfloat *params) {}
void es1_TexParameteri(GLenum target, GLenum pname, GLint param) {}
void es1_TexParameteriv(GLenum target, GLenum pname, const GLint *params) {}
void es1_UseProgram(GLuint program) {}

}  // extern "C"

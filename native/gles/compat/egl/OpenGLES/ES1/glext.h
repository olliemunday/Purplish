// Off Apple: the Khronos header behind Apple's name. Apple's library exports the OES entry points; here
// only the core ones are linked, so the OES ones the bridge calls are pointers, loaded with
// eglGetProcAddress when the first context is made (vendor/gles-host-eagl2.c.inc).
#pragma once
#include <GLES/gl.h>
#include <GLES/glext.h>

#define GLES_OES_FUNCTIONS(X)                                                          \
    X(PFNGLISFRAMEBUFFEROESPROC, glIsFramebufferOES)                                   \
    X(PFNGLISRENDERBUFFEROESPROC, glIsRenderbufferOES)                                 \
    X(PFNGLGENERATEMIPMAPOESPROC, glGenerateMipmapOES)                                 \
    X(PFNGLGENFRAMEBUFFERSOESPROC, glGenFramebuffersOES)                               \
    X(PFNGLBINDFRAMEBUFFEROESPROC, glBindFramebufferOES)                               \
    X(PFNGLFRAMEBUFFERTEXTURE2DOESPROC, glFramebufferTexture2DOES)                     \
    X(PFNGLGENRENDERBUFFERSOESPROC, glGenRenderbuffersOES)                             \
    X(PFNGLBINDRENDERBUFFEROESPROC, glBindRenderbufferOES)                             \
    X(PFNGLRENDERBUFFERSTORAGEOESPROC, glRenderbufferStorageOES)                       \
    X(PFNGLFRAMEBUFFERRENDERBUFFEROESPROC, glFramebufferRenderbufferOES)               \
    X(PFNGLCHECKFRAMEBUFFERSTATUSOESPROC, glCheckFramebufferStatusOES)                 \
    X(PFNGLDELETEFRAMEBUFFERSOESPROC, glDeleteFramebuffersOES)                         \
    X(PFNGLDELETERENDERBUFFERSOESPROC, glDeleteRenderbuffersOES)                       \
    X(PFNGLGETRENDERBUFFERPARAMETERIVOESPROC, glGetRenderbufferParameterivOES)         \
    X(PFNGLGETFRAMEBUFFERATTACHMENTPARAMETERIVOESPROC, glGetFramebufferAttachmentParameterivOES)

#define GLES_OES_DECLARE(type, name) extern type gles_oes_##name;
GLES_OES_FUNCTIONS(GLES_OES_DECLARE)
#undef GLES_OES_DECLARE

#define glIsFramebufferOES gles_oes_glIsFramebufferOES
#define glIsRenderbufferOES gles_oes_glIsRenderbufferOES
#define glGenerateMipmapOES gles_oes_glGenerateMipmapOES
#define glGenFramebuffersOES gles_oes_glGenFramebuffersOES
#define glBindFramebufferOES gles_oes_glBindFramebufferOES
#define glFramebufferTexture2DOES gles_oes_glFramebufferTexture2DOES
#define glGenRenderbuffersOES gles_oes_glGenRenderbuffersOES
#define glBindRenderbufferOES gles_oes_glBindRenderbufferOES
#define glRenderbufferStorageOES gles_oes_glRenderbufferStorageOES
#define glFramebufferRenderbufferOES gles_oes_glFramebufferRenderbufferOES
#define glCheckFramebufferStatusOES gles_oes_glCheckFramebufferStatusOES
#define glDeleteFramebuffersOES gles_oes_glDeleteFramebuffersOES
#define glDeleteRenderbuffersOES gles_oes_glDeleteRenderbuffersOES
#define glGetRenderbufferParameterivOES gles_oes_glGetRenderbufferParameterivOES
#define glGetFramebufferAttachmentParameterivOES gles_oes_glGetFramebufferAttachmentParameterivOES

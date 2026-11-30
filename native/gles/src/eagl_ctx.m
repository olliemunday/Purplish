/*
 * EAGL contexts for the ES-host GL bridge on iOS: the one piece that has to be Objective-C.
 * See eagl_ctx.h. Built with ARC; objects cross into C as CFBridgingRetain'd pointers.
 *
 * License: GPL-2.0-or-later (links against qemu-ios's gles-host.c; see vendor/COPYING).
 */
#define GLES_SILENCE_DEPRECATION 1
#import <OpenGLES/EAGL.h>
#import <OpenGLES/EAGLIOSurface.h>
#import <OpenGLES/ES2/glext.h>
#include <IOSurface/IOSurfaceRef.h>
#include <stdio.h>
#include "eagl_ctx.h"

void *gles_eagl2_create(bool es2, void *sharegroup, void **sharegroup_out)
{
    @autoreleasepool {
        EAGLRenderingAPI api = es2 ? kEAGLRenderingAPIOpenGLES3 : kEAGLRenderingAPIOpenGLES1;
        EAGLSharegroup *sg = sharegroup ? (__bridge EAGLSharegroup *)sharegroup : nil;
        EAGLContext *c = sg ? [[EAGLContext alloc] initWithAPI:api sharegroup:sg]
                            : [[EAGLContext alloc] initWithAPI:api];
        if (!c) {
            fprintf(stderr, "[gles-eagl] EAGLContext initWithAPI:%d%s failed\n", (int)api,
                    sg ? " sharegroup:" : "");
            return NULL;
        }
        if (sharegroup_out) *sharegroup_out = (void *)CFBridgingRetain(c.sharegroup);
        return (void *)CFBridgingRetain(c);
    }
}

bool gles_eagl2_set_current(void *ctx)
{
    @autoreleasepool {
        return [EAGLContext setCurrentContext:ctx ? (__bridge EAGLContext *)ctx : nil];
    }
}

void gles_eagl2_release(void *obj)
{
    if (!obj) return;
    @autoreleasepool {
        CFRelease(obj);
    }
}

void *gles_eagl2_iosurface_create(uint32_t width, uint32_t height, size_t *stride)
{
    @autoreleasepool {
        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @(width),
            (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
        };
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!s) return NULL;
        if (stride) *stride = IOSurfaceGetBytesPerRow(s);
        return s;
    }
}

bool gles_eagl2_tex_iosurface(void *surface, uint32_t target, uint32_t internal, uint32_t width, uint32_t height)
{
    @autoreleasepool {
        EAGLContext *c = [EAGLContext currentContext];
        if (!c || !surface) return false;
#if TARGET_OS_SIMULATOR
        /* The simulator SDK's EAGLIOSurface.h declares no texImageIOSurface: the callers fall back to readback. */
        (void)target; (void)internal; (void)width; (void)height;
        return false;
#else
        return [c texImageIOSurface:(IOSurfaceRef)surface target:target internalFormat:internal
                              width:width height:height format:GL_BGRA_EXT type:GL_UNSIGNED_BYTE plane:0];
#endif
    }
}

uint8_t *gles_eagl2_iosurface_lock(void *surface, bool readonly)
{
    if (!surface || IOSurfaceLock((IOSurfaceRef)surface, readonly ? kIOSurfaceLockReadOnly : 0, NULL) != 0)
        return NULL;
    return IOSurfaceGetBaseAddress((IOSurfaceRef)surface);
}

void gles_eagl2_iosurface_unlock(void *surface, bool readonly)
{
    if (surface) IOSurfaceUnlock((IOSurfaceRef)surface, readonly ? kIOSurfaceLockReadOnly : 0, NULL);
}

/*
 * MACDRV Cocoa OpenGL code
 *
 * Copyright 2012, 2013 Ken Thomases for CodeWeavers Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#import "cocoa_opengl.h"

#include "macdrv_cocoa.h"
#include "cocoa_app.h"
#include "cocoa_event.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"


@interface WineOpenGLContext ()
@property (retain, nonatomic) NSView* latentView;
@property (nullable, weak) NSView *view;    /* redeclare this to avoid NSOpenGLContext's deprecation warnings */

    + (NSView*) dummyView;
    - (void) wine_updateBackingSize:(const CGSize*)size;

@end


@implementation WineOpenGLContext
@dynamic view;
@synthesize latentView, needsUpdate, needsReattach;

    - (void) dealloc
    {
        int i;
        for (i = 0; i < 2; i++)
            if (embed_surface[i]) CFRelease(embed_surface[i]);
        [[self view] release];
        [latentView release];
        [super dealloc];
    }

    + (NSView*) dummyView
    {
        static NSWindow* dummyWindow;
        static NSView* dummyWindowContentView;
        static dispatch_once_t once;

        dispatch_once(&once, ^{
            OnMainThread(^{
                dummyWindow = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100)
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
                dummyWindowContentView = dummyWindow.contentView;
            });
        });

        return dummyWindowContentView;
    }

    // Normally, we take care that disconnecting a context from a view doesn't
    // destroy that view's GL surface (see -clearDrawableLeavingSurfaceOnScreen).
    // However, if we're using a surface backing size and that size changes, we
    // need to destroy and recreate the surface or we get weird behavior.
    - (void) resetSurfaceIfBackingSizeChanged
    {
        int view_backing[2];
        if (macdrv_get_view_backing_size((macdrv_view)self.view, view_backing) &&
            (view_backing[0] != backing_size[0] || view_backing[1] != backing_size[1]))
        {
            view_backing[0] = backing_size[0];
            view_backing[1] = backing_size[1];
            macdrv_set_view_backing_size((macdrv_view)self.view, view_backing);

            NSView* save = self.view;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            if ([NSThread isMainThread])
            {
                [super clearDrawable];
                [super setView:save];
            }
            else OnMainThread(^{
                [super clearDrawable];
                [super setView:save];
            });
#pragma clang diagnostic pop
        }
    }

    /* This is a no-op if either dimension of the size is zero. */
    - (void) wine_updateBackingSize:(const CGSize*)size
    {
        GLint enabled;

        if (size)
        {
            if (size->width == 0 || size->height == 0)
                return;

            if (CGLIsEnabled(self.CGLContextObj, kCGLCESurfaceBackingSize, &enabled) != kCGLNoError)
                enabled = 0;

            if (!enabled || backing_size[0] != size->width || backing_size[1] != size->height)
            {
                backing_size[0] = size->width;
                backing_size[1] = size->height;
                CGLSetParameter(self.CGLContextObj, kCGLCPSurfaceBackingSize, backing_size);
            }

            if (!enabled)
                CGLEnable(self.CGLContextObj, kCGLCESurfaceBackingSize);

            [self resetSurfaceIfBackingSizeChanged];
        }
        else
        {
            backing_size[0] = 0;
            backing_size[1] = 0;

            if (CGLIsEnabled(self.CGLContextObj, kCGLCESurfaceBackingSize, &enabled) == kCGLNoError && enabled)
               CGLDisable(self.CGLContextObj, kCGLCESurfaceBackingSize);
        }
    }

    - (void) setView:(NSView*)newView
    {
        NSView* oldView = [self view];
        if ([NSThread isMainThread])
            [super setView:newView];
        else OnMainThread(^{
            [super setView:newView];
        });
        [newView retain];
        [oldView release];
    }

    - (void) clearDrawable
    {
        NSView* oldView = [self view];
        if ([NSThread isMainThread])
            [super clearDrawable];
        else OnMainThread(^{
            [super clearDrawable];
        });
        [oldView release];

        [self wine_updateBackingSize:NULL];
    }

    /* On at least some versions of Mac OS X, -[NSOpenGLContext clearDrawable] has the
       undesirable side effect of ordering the view's GL surface off-screen.  This isn't
       done when just changing the context's view to a different view (which I would
       think would be analogous, since the old view and surface end up without a
       context attached).  So, we finesse things by first setting the context's view to
       a different view (the content view of an off-screen window) and then letting the
       original implementation proceed. */
    - (void) clearDrawableLeavingSurfaceOnScreen
    {
        [self setView:[[self class] dummyView]];
        [self clearDrawable];
    }

    - (void) removeFromViews:(BOOL)removeViews
    {
        if ([self view])
        {
            macdrv_remove_view_opengl_context((macdrv_view)[self view], (macdrv_opengl_context)self);
            if (removeViews)
                [self clearDrawableLeavingSurfaceOnScreen];
        }
        if ([self latentView])
        {
            macdrv_remove_view_opengl_context((macdrv_view)[self latentView], (macdrv_opengl_context)self);
            if (removeViews)
                [self setLatentView:nil];
        }
        needsUpdate = FALSE;
        needsReattach = FALSE;
    }

@end


/***********************************************************************
 *              macdrv_create_opengl_context
 *
 * Returns a Cocoa OpenGL context created from a CoreGL context.  The
 * caller is responsible for calling macdrv_dispose_opengl_context()
 * when done with the context object.
 */
macdrv_opengl_context macdrv_create_opengl_context(void* cglctx)
{
@autoreleasepool
{
    WineOpenGLContext *context;

    context = [[WineOpenGLContext alloc] initWithCGLContextObj:cglctx];

    return (macdrv_opengl_context)context;
}
}

/***********************************************************************
 *              macdrv_dispose_opengl_context
 *
 * Destroys a Cocoa OpenGL context previously created by
 * macdrv_create_opengl_context();
 */
void macdrv_dispose_opengl_context(macdrv_opengl_context c)
{
@autoreleasepool
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;

    [context removeFromViews:YES];
    [context release];
}
}

/***********************************************************************
 *              macdrv_make_context_current
 */
void macdrv_make_context_current(macdrv_opengl_context c, macdrv_view v, CGRect r)
{
@autoreleasepool
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;
    NSView* view = (NSView*)v;

    if (context && view)
    {
        if (view == [context view] || view == [context latentView])
        {
            [context wine_updateBackingSize:&r.size];
            macdrv_update_opengl_context(c);
        }
        else
        {
            [context removeFromViews:NO];
            macdrv_add_view_opengl_context(v, c);

            if (context.needsUpdate)
            {
                context.needsUpdate = FALSE;
                context.needsReattach = FALSE;
                if (context.view)
                    [context setView:[[context class] dummyView]];
                [context wine_updateBackingSize:&r.size];
                [context setView:view];
                [context setLatentView:nil];
                [context resetSurfaceIfBackingSizeChanged];
            }
            else
            {
                if ([context view])
                    [context clearDrawableLeavingSurfaceOnScreen];
                [context wine_updateBackingSize:&r.size];
                [context setLatentView:view];
            }
        }

        [context makeCurrentContext];
    }
    else
    {
        WineOpenGLContext* currentContext = (WineOpenGLContext*)[WineOpenGLContext currentContext];

        if ([currentContext isKindOfClass:[WineOpenGLContext class]])
        {
            [WineOpenGLContext clearCurrentContext];
            if (currentContext != context)
                [currentContext removeFromViews:YES];
        }

        if (context)
            [context removeFromViews:YES];
    }
}
}

/***********************************************************************
 *              macdrv_update_opengl_context
 */
void macdrv_update_opengl_context(macdrv_opengl_context c)
{
@autoreleasepool
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;

    if (context.needsUpdate)
    {
        BOOL reattach = context.needsReattach;
        context.needsUpdate = FALSE;
        context.needsReattach = FALSE;
        if (context.latentView)
        {
            [context setView:context.latentView];
            context.latentView = nil;

            [context resetSurfaceIfBackingSizeChanged];
        }
        else
        {
            if (reattach)
            {
                NSView* view = [[context.view retain] autorelease];
                [context clearDrawableLeavingSurfaceOnScreen];
                context.view = view;
            }
            else OnMainThread(^{
                [context update];
            });
            [context resetSurfaceIfBackingSizeChanged];
        }
    }
}
}

/***********************************************************************
 *              macdrv_flush_opengl_context
 *
 * Performs an implicit glFlush() and then swaps the back buffer to the
 * front (if the context is double-buffered).
 */
void macdrv_flush_opengl_context(macdrv_opengl_context c)
{
@autoreleasepool
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;

    macdrv_update_opengl_context(c);
    [context flushBuffer];
}
}


/***********************************************************************
 *              macdrv_embed_present_opengl
 *
 * Embedded in Painted Wall, a window is shown through a CALayerHost of its layer
 * tree, and AppKit's GL backing layer (_NSOpenGLViewBackingLayer) composites
 * from a private surface that doesn't come through it: the game draws but
 * Painted Wall shows black.  So each frame the back buffer is copied on the GPU
 * into one of two IOSurfaces, which is then shown in a plain layer over the
 * view (macdrv_view_embed_gl_frame).  Called on the swapping thread with the
 * context current, before the swap; GL state touched is put back.
 */
void macdrv_embed_present_opengl(macdrv_opengl_context c, macdrv_view v, int width, int height)
{
@autoreleasepool
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;
    static void (*p_gen_framebuffers)(GLsizei, GLuint*);
    static void (*p_bind_framebuffer)(GLenum, GLuint);
    static void (*p_framebuffer_texture_2d)(GLenum, GLenum, GLenum, GLuint, GLint);
    static void (*p_blit_framebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    static dispatch_once_t once;
    GLint read_fbo = 0, draw_fbo = 0, read_buffer = GL_BACK, texture = 0;
    GLboolean scissor;
    int i, index;

    dispatch_once(&once, ^{
        p_gen_framebuffers = dlsym(RTLD_DEFAULT, "glGenFramebuffers");
        p_bind_framebuffer = dlsym(RTLD_DEFAULT, "glBindFramebuffer");
        p_framebuffer_texture_2d = dlsym(RTLD_DEFAULT, "glFramebufferTexture2D");
        p_blit_framebuffer = dlsym(RTLD_DEFAULT, "glBlitFramebuffer");
    });
    if (!v || width <= 0 || height <= 0 || !p_gen_framebuffers || !p_bind_framebuffer ||
        !p_framebuffer_texture_2d || !p_blit_framebuffer)
        return;

    glGetIntegerv(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &read_fbo);
    glGetIntegerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &draw_fbo);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    glGetIntegerv(0x84F6 /* GL_TEXTURE_BINDING_RECTANGLE */, &texture);
    scissor = glIsEnabled(GL_SCISSOR_TEST);

    if (context->embed_width != width || context->embed_height != height)
    {
        NSDictionary *properties = @{
            (id)kIOSurfaceWidth: @(width),
            (id)kIOSurfaceHeight: @(height),
            (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfacePixelFormat: @((unsigned int)'BGRA'),
        };

        for (i = 0; i < 2; i++)
        {
            if (context->embed_surface[i]) CFRelease(context->embed_surface[i]);
            context->embed_surface[i] = IOSurfaceCreate((CFDictionaryRef)properties);
            if (!context->embed_texture[i]) glGenTextures(1, &context->embed_texture[i]);
            if (!context->embed_fbo[i]) p_gen_framebuffers(1, &context->embed_fbo[i]);
            glBindTexture(GL_TEXTURE_RECTANGLE_ARB, context->embed_texture[i]);
            if (context->embed_surface[i])
                CGLTexImageIOSurface2D(context.CGLContextObj, GL_TEXTURE_RECTANGLE_ARB, GL_RGBA, width, height,
                                       GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, context->embed_surface[i], 0);
            p_bind_framebuffer(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, context->embed_fbo[i]);
            p_framebuffer_texture_2d(0x8CA9, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, GL_TEXTURE_RECTANGLE_ARB,
                                     context->embed_texture[i], 0);
        }
        glBindTexture(GL_TEXTURE_RECTANGLE_ARB, texture);
        context->embed_width = width;
        context->embed_height = height;
    }

    index = context->embed_index;
    if (context->embed_surface[index])
    {
        p_bind_framebuffer(0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
        glReadBuffer(GL_BACK);
        p_bind_framebuffer(0x8CA9, context->embed_fbo[index]);
        glDisable(GL_SCISSOR_TEST);
        /* GL's rows run bottom up, a layer's contents top down */
        p_blit_framebuffer(0, 0, width, height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glFlush();
        macdrv_view_embed_gl_frame(v, context->embed_surface[index]);
        context->embed_index = !index;
    }

    if (scissor) glEnable(GL_SCISSOR_TEST);
    p_bind_framebuffer(0x8CA8, read_fbo);
    p_bind_framebuffer(0x8CA9, draw_fbo);
    glReadBuffer(read_buffer);
}
}


/***********************************************************************
 *              macdrv_embed_dump_opengl
 *
 * Frame probe (WINEMAC_FRAME_DUMP) for an embedded window: saves the
 * IOSurface last handed to the layer Painted Wall shows as a .ppm at path and
 * summarises it, so the probe covers the frame up to the hosted layer tree.
 */
int macdrv_embed_dump_opengl(macdrv_opengl_context c, const char *path, char *summary, int size)
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;
    IOSurfaceRef surface = context->embed_surface[!context->embed_index];
    unsigned long long lit = 0, sum[3] = {0}, pixels;
    size_t width, height, stride, x, y;
    const unsigned char *base, *row;
    FILE *file;

    if (!surface || !context->embed_width) return 0;
    glFinish();
    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) return 0;
    width = IOSurfaceGetWidth(surface);
    height = IOSurfaceGetHeight(surface);
    stride = IOSurfaceGetBytesPerRow(surface);
    base = IOSurfaceGetBaseAddress(surface);
    file = fopen(path, "wb");
    if (file) fprintf(file, "P6\n%zu %zu\n255\n", width, height);
    for (y = 0; y < height; y++)
        for (x = 0, row = base + y * stride; x < width; x++, row += 4)
        {
            unsigned char rgb[3] = { row[2], row[1], row[0] };   /* BGRA */
            sum[0] += rgb[0]; sum[1] += rgb[1]; sum[2] += rgb[2];
            if (rgb[0] > 8 || rgb[1] > 8 || rgb[2] > 8) lit++;
            if (file) fwrite(rgb, 1, 3, file);
        }
    if (file) fclose(file);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    pixels = (unsigned long long)width * height;
    snprintf(summary, size, "embed layer IOSurface %zux%zu lit %.1f%% mean %llu,%llu,%llu -> %s", width, height,
             pixels ? 100.0 * lit / pixels : 0.0, pixels ? sum[0] / pixels : 0, pixels ? sum[1] / pixels : 0,
             pixels ? sum[2] / pixels : 0, file ? path : "(not written)");
    return 1;
}

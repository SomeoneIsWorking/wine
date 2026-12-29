/*
 * An OpenGL window's frames, handed to openSU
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

/* Apart from cocoa_opengl.m: Wine's OpenGL declarations clash with the system's. */
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <OpenGL/CGLIOSurface.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

#import "cocoa_opengl.h"

@class WineContentView;

extern int macdrv_embed_active(void);
extern void macdrv_view_embed_gl_frame(WineContentView *view, IOSurfaceRef surface);
void macdrv_embed_present_opengl(WineOpenGLContext *context, WineContentView *view, int width, int height);

/* WINEMAC_EMBED_FRAME_DUMP=<folder>: every 300th frame handed to openSU, as a .ppm */
static void embed_dump_frame(IOSurfaceRef surface, int width, int height)
{
    static atomic_uint frames;
    const char *folder = getenv("WINEMAC_EMBED_FRAME_DUMP");
    unsigned int frame;
    char path[1024];
    FILE *file;

    if (!folder || (frame = atomic_fetch_add(&frames, 1)) % 300) return;
    snprintf(path, sizeof(path), "%s/embed-%d-%u.ppm", folder, (int)getpid(), frame);
    if (!(file = fopen(path, "wb"))) return;
    glFinish();
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    fprintf(file, "P6\n%d %d\n255\n", width, height);
    for (int y = height - 1; y >= 0; y--)
    {
        const unsigned char *row = (const unsigned char *)IOSurfaceGetBaseAddress(surface) + y * IOSurfaceGetBytesPerRow(surface);
        for (int x = 0; x < width; x++, row += 4)
        {
            const unsigned char rgb[3] = { row[2], row[1], row[0] };
            fwrite(rgb, 1, sizeof(rgb), file);
        }
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    fclose(file);
}

/***********************************************************************
 *              macdrv_embed_present_opengl
 *
 * openSU shows an embedded window through its layer tree, and AppKit composites a GL view from a
 * private surface that isn't in it. So each frame is copied on the GPU into one of two IOSurfaces,
 * which a plain layer over the view shows. Called with the context current, before the swap.
 */
void macdrv_embed_present_opengl(WineOpenGLContext *context, WineContentView *view, int width, int height)
{
@autoreleasepool
{
    GLint read_fbo, draw_fbo, read_buffer, texture;
    GLboolean scissor;
    int index;

    if (!macdrv_embed_active() || !view || width <= 0 || height <= 0) return;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE_ARB, &texture);
    scissor = glIsEnabled(GL_SCISSOR_TEST);

    if (context->embed_width != width || context->embed_height != height)
    {
        NSDictionary *properties = @{ (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
                                      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((unsigned int)'BGRA') };

        for (int i = 0; i < 2; i++)
        {
            if (context->embed_surface[i]) CFRelease(context->embed_surface[i]);
            context->embed_surface[i] = IOSurfaceCreate((CFDictionaryRef)properties);
            if (!context->embed_texture[i]) glGenTextures(1, &context->embed_texture[i]);
            if (!context->embed_fbo[i]) glGenFramebuffers(1, &context->embed_fbo[i]);
            if (!context->embed_surface[i]) continue;
            glBindTexture(GL_TEXTURE_RECTANGLE_ARB, context->embed_texture[i]);
            CGLTexImageIOSurface2D(context.CGLContextObj, GL_TEXTURE_RECTANGLE_ARB, GL_RGBA, width, height,
                                   GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, context->embed_surface[i], 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context->embed_fbo[i]);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE_ARB,
                                   context->embed_texture[i], 0);
        }
        glBindTexture(GL_TEXTURE_RECTANGLE_ARB, texture);
        context->embed_width = width;
        context->embed_height = height;
    }

    index = context->embed_index;
    if (context->embed_surface[index])
    {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glGetIntegerv(GL_READ_BUFFER, &read_buffer);
        glReadBuffer(GL_BACK);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context->embed_fbo[index]);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glReadBuffer(read_buffer);
        glFlush();
        embed_dump_frame(context->embed_surface[index], width, height);
        macdrv_view_embed_gl_frame(view, context->embed_surface[index]);
        context->embed_index = !index;
    }

    if (scissor) glEnable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
}
}

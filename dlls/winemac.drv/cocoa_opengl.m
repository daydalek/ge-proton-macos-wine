/* GE macOS Wine PoC modification notice: 2026-11-24; GE media integration and macOS adaptations. Original copyright and license retained. See MODIFICATIONS.json. */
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
#include <dlfcn.h>
#include <stdio.h>
#import "cocoa_opengl.h"

#include "macdrv_cocoa.h"
#include "cocoa_app.h"
#include "cocoa_event.h"
#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"
#include "cocoa_gl_temporal.h"

#ifndef GL_MAX_VIEWPORTS
#define GL_MAX_VIEWPORTS 0x825B
#endif

typedef void (*pfn_glGetFloati_v)(GLenum, GLuint, GLfloat *);
typedef void (*pfn_glGetIntegeri_v)(GLenum, GLuint, GLint *);
typedef void (*pfn_glViewportArrayv)(GLuint, GLsizei, const GLfloat *);
typedef void (*pfn_glScissorArrayv)(GLuint, GLsizei, const GLint *);

struct saved_gl_rects
{
    BOOL valid;
    BOOL indexed;
    GLint count;
    GLfloat viewports[16 * 4];
    GLint scissors[16 * 4];
    GLint vp0[4];
    GLint sc0[4];
};

static void save_gl_rects(CGLContextObj cgl, struct saved_gl_rects *s)
{
    CGLContextObj prev;
    const char *ver;
    int major = 0, minor = 0;
    static pfn_glGetFloati_v p_glGetFloati_v;
    static pfn_glGetIntegeri_v p_glGetIntegeri_v;
    static dispatch_once_t once;

    memset(s, 0, sizeof(*s));
    if (!cgl) return;

    dispatch_once(&once, ^{
        p_glGetFloati_v = (pfn_glGetFloati_v)dlsym(RTLD_DEFAULT, "glGetFloati_v");
        p_glGetIntegeri_v = (pfn_glGetIntegeri_v)dlsym(RTLD_DEFAULT, "glGetIntegeri_v");
    });

    prev = CGLGetCurrentContext();
    if (prev != cgl) CGLSetCurrentContext(cgl);

    ver = (const char *)glGetString(GL_VERSION);
    if (ver) sscanf(ver, "%d.%d", &major, &minor);

    if ((major > 4 || (major == 4 && minor >= 1)) && p_glGetFloati_v && p_glGetIntegeri_v)
    {
        GLint i, max_vp = 0;
        glGetIntegerv(GL_MAX_VIEWPORTS, &max_vp);
        if (max_vp > 16) max_vp = 16;
        if (max_vp > 0)
        {
            for (i = 0; i < max_vp; ++i)
            {
                p_glGetFloati_v(GL_VIEWPORT, i, &s->viewports[i * 4]);
                p_glGetIntegeri_v(GL_SCISSOR_BOX, i, &s->scissors[i * 4]);
            }
            if (s->viewports[2] > 0 && s->viewports[3] > 0)
            {
                s->valid = YES;
                s->indexed = YES;
                s->count = max_vp;
            }
        }
    }
    else
    {
        glGetIntegerv(GL_VIEWPORT, s->vp0);
        glGetIntegerv(GL_SCISSOR_BOX, s->sc0);
        if (s->vp0[2] > 0 && s->vp0[3] > 0)
        {
            s->valid = YES;
            s->indexed = NO;
        }
    }

    if (prev != cgl) CGLSetCurrentContext(prev);
}

static void restore_gl_rects(CGLContextObj cgl, const struct saved_gl_rects *s)
{
    CGLContextObj prev;
    static pfn_glViewportArrayv p_glViewportArrayv;
    static pfn_glScissorArrayv p_glScissorArrayv;
    static dispatch_once_t once;

    if (!cgl || !s->valid) return;

    dispatch_once(&once, ^{
        p_glViewportArrayv = (pfn_glViewportArrayv)dlsym(RTLD_DEFAULT, "glViewportArrayv");
        p_glScissorArrayv = (pfn_glScissorArrayv)dlsym(RTLD_DEFAULT, "glScissorArrayv");
    });

    prev = CGLGetCurrentContext();
    if (prev != cgl) CGLSetCurrentContext(cgl);

    if (s->indexed)
    {
        if (p_glViewportArrayv) p_glViewportArrayv(0, s->count, s->viewports);
        if (p_glScissorArrayv) p_glScissorArrayv(0, s->count, s->scissors);
    }
    else
    {
        glViewport(s->vp0[0], s->vp0[1], s->vp0[2], s->vp0[3]);
        glScissor(s->sc0[0], s->sc0[1], s->sc0[2], s->sc0[3]);
    }

    if (prev != cgl) CGLSetCurrentContext(prev);
}


@interface WineOpenGLContext ()
@property (retain, nonatomic) NSView* latentView;
@property (nullable, weak) NSView *view;    /* redeclare this to avoid NSOpenGLContext's deprecation warnings */

    + (NSView*) dummyView;
    - (void) wine_updateBackingSize:(const CGSize*)size;
    - (void)wine_presentTemporal;
    - (void)wine_presentTemporalFront;
    - (void)wine_destroyTemporal;

@end


@implementation WineOpenGLContext
@dynamic view;
@synthesize latentView, needsUpdate, needsReattach;

    - (void)wine_destroyTemporal
    {
        WineOpenGLTemporalBridge *bridge=temporalBridge;
        temporalBridge=nil;
        [bridge destroyGLResources:self.CGLContextObj];
        [bridge retire]; [bridge release];
    }
    - (void)wine_presentTemporalImpl:(BOOL)front
    {
        static int wgdiTrace=-1;
        if (wgdiTrace<0) wgdiTrace=getenv("WINE_GDI_GL_TRACE")?1:0;
        BOOL sharp = ![WineGDIUpscaler enabled] && wgdi_sharp_fullscreen_enabled();
        if (![WineGDIUpscaler temporalEnabled] && !sharp) {
            if (wgdiTrace) { static int once1; if(!once1++){NSLog(@"WineGLTemporal: present skipped, temporalEnabled=NO");} }
            return;
        }
        /* The GL producer owns this field; all view operations stay on main. */
        __block BOOL changed=NO;
        OnMainThread(^{ changed=temporalBridge && ![temporalBridge matchesView:self.view]; });
        if (changed) [self wine_destroyTemporal];
        if (!temporalBridge) OnMainThread(^{
            NSView *v=self.view;
            temporalBridge=[[WineOpenGLTemporalBridge alloc] initWithView:v];
            if (wgdiTrace) NSLog(@"WineGLTemporal: bridge init %@ view=%@ cls=%@ window=%@ visible=%d",
                temporalBridge?@"ok":@"FAILED", v, NSStringFromClass([v class]), v.window, (int)v.window.isVisible);
        });
        if (front) [temporalBridge captureContextFront:self.CGLContextObj];
        else [temporalBridge captureContext:self.CGLContextObj];
    }
    - (void)wine_presentTemporal
    {
        [self wine_presentTemporalImpl:NO];
    }
    - (void)wine_presentTemporalFront
    {
        [self wine_presentTemporalImpl:YES];
    }
    - (void) dealloc
    {
        [self wine_destroyTemporal];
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
            struct saved_gl_rects saved;
            view_backing[0] = backing_size[0];
            view_backing[1] = backing_size[1];
            macdrv_set_view_backing_size((macdrv_view)self.view, view_backing);

            save_gl_rects(self.CGLContextObj, &saved);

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

            restore_gl_rects(self.CGLContextObj, &saved);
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
        struct saved_gl_rects saved;
        NSView* oldView = [self view];
        save_gl_rects(self.CGLContextObj, &saved);
        if ([NSThread isMainThread])
            [super setView:newView];
        else OnMainThread(^{
            [super setView:newView];
        });
        if (newView)
            restore_gl_rects(self.CGLContextObj, &saved);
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

    [context wine_destroyTemporal];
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
                struct saved_gl_rects saved;
                NSView* view = [[context.view retain] autorelease];
                save_gl_rects(context.CGLContextObj, &saved);
                [context clearDrawableLeavingSurfaceOnScreen];
                context.view = view;
                restore_gl_rects(context.CGLContextObj, &saved);
            }
            else
            {
                struct saved_gl_rects saved;
                save_gl_rects(context.CGLContextObj, &saved);
                OnMainThread(^{
                    [context update];
                });
                restore_gl_rects(context.CGLContextObj, &saved);
            }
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
    [context wine_presentTemporal];
    [context flushBuffer];
}
}

/***********************************************************************
 *              macdrv_present_front_temporal
 *
 * Captures the front buffer after a front-buffer present flush
 * (GL_FLUSH_PRESENT). No flushBuffer: the producer's own glFlush
 * already pushed the frame to the surface; swapping here would
 * clobber it with the stale back buffer.
 */
void macdrv_present_front_temporal(macdrv_opengl_context c)
{
@autoreleasepool
{
    WineOpenGLContext *context = (WineOpenGLContext*)c;

    macdrv_update_opengl_context(c);
    [context wine_presentTemporalFront];
}
}

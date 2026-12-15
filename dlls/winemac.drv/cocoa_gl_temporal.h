/* GE macOS Wine PoC modification notice: 2026-11-24; GE media integration and macOS adaptations. Original copyright and license retained. See MODIFICATIONS.json. */
/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Included once by cocoa_opengl.m. GL resources belong to the producer context;
 * Cocoa presentation belongs to the main thread. Original swaps always execute. */
#import "cocoa_upscaler.h"
#import <IOSurface/IOSurface.h>
#import <OpenGL/CGLIOSurface.h>
#include <dlfcn.h>

@interface WineTemporalGLView : NSView
@end
@implementation WineTemporalGLView
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
@end

#define WGDI_GL_TEMPORAL_SLOTS 5

struct WineTemporalGLSlot {
    IOSurfaceRef surface;
    GLuint texture, framebuffer;
    BOOL busy;
    uint64_t generation;
};

@interface WineOpenGLTemporalBridge : NSObject
{
    NSView *targetView;
    WineTemporalGLView *overlay;
    WineGDIUpscaler *upscaler;
    IOSurfaceRef pickerSurface;
    struct WineTemporalGLSlot slots[WGDI_GL_TEMPORAL_SLOTS];
    NSUInteger sourceWidth, sourceHeight;
    NSUInteger surfaceWidth, surfaceHeight;
    NSUInteger backingWidth, backingHeight;
    BOOL sharpMode, sharpExactInteger;
    int showingSlot;
    uint64_t generation;
    int pendingSlot;
    BOOL dispatchPending;
    BOOL retired, disabled, logged;
    void (*bindFramebuffer)(GLenum, GLuint);
    void (*genFramebuffers)(GLsizei, GLuint *);
    void (*deleteFramebuffers)(GLsizei, const GLuint *);
    void (*framebufferTexture)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*checkFramebuffer)(GLenum);
    void (*blitFramebuffer)(GLint,GLint,GLint,GLint,GLint,GLint,GLint,GLint,GLbitfield,GLenum);
}
- (id)initWithView:(NSView *)view;
- (BOOL)matchesView:(NSView *)view;
- (void)captureContext:(CGLContextObj)context;
- (void)captureContextFront:(CGLContextObj)context;
- (void)captureContext:(CGLContextObj)context front:(BOOL)front;
- (void)destroyGLResources:(CGLContextObj)context;
- (void)retire;
@end

@implementation WineOpenGLTemporalBridge
static int wgdiGLTrace(void)
{
    static int trace=-1;
    if (trace<0) trace=getenv("WINE_GDI_GL_TRACE")?1:0;
    return trace;
}

- (void)refreshBackingSizeOnMain
{
    if (!targetView || !targetView.window) return;
    NSRect backing = [targetView convertRectToBacking:targetView.bounds];
    NSUInteger bw = backing.size.width > 0 ? (NSUInteger)floor(backing.size.width) : 0;
    NSUInteger bh = backing.size.height > 0 ? (NSUInteger)floor(backing.size.height) : 0;
    @synchronized(self) {
        backingWidth = bw;
        backingHeight = bh;
    }
}

- (id)initWithView:(NSView *)view
{
    self=[super init]; if (!self) return nil;
    pendingSlot=-1;
    showingSlot=-1;
    BOOL temporalOn = [WineGDIUpscaler temporalEnabled];
    BOOL sharpOn = !temporalOn && ![WineGDIUpscaler enabled] && wgdi_sharp_fullscreen_enabled();
    if ((!temporalOn && !sharpOn) || !view.window || !view.window.isVisible) {
        if (wgdiGLTrace()) NSLog(@"WineGLTemporal: init bail temporal=%d sharp=%d view=%@ window=%@ visible=%d",
            (int)temporalOn, (int)sharpOn, view, view.window, (int)view.window.isVisible);
        [self release]; return nil;
    }
    targetView=[view retain];
    sharpMode=sharpOn;
    [self refreshBackingSizeOnMain];
    if (temporalOn) {
        upscaler=[WineGDIUpscaler new];
        if (![upscaler supportsTemporalSurfaces]) {
            if (wgdiGLTrace()) NSLog(@"WineGLTemporal: init bail, supportsTemporalSurfaces=NO (temporal=%@)", upscaler?@"created":@"nil");
            [targetView release]; targetView=nil;
            [self release]; return nil;
        }
        [upscaler setPresentationView:view];
    }
    overlay=[[WineTemporalGLView alloc] initWithFrame:view.bounds];
    overlay.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;
    overlay.wantsLayer=YES;
    overlay.layer.zPosition=1000;
    overlay.layer.contentsGravity=kCAGravityResize;
    overlay.layer.opaque=YES;
    overlay.layer.actions=@{ @"contents": [NSNull null], @"bounds": [NSNull null],
        @"position": [NSNull null], @"hidden": [NSNull null] };
    overlay.hidden=YES;
    [view addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
    return self;
}
- (BOOL)matchesView:(NSView *)view { return targetView==view; }
- (void)dealloc
{
    /* retire schedules main-thread release of Cocoa state before final release. */
    for (unsigned i=0;i<WGDI_GL_TEMPORAL_SLOTS;++i) if (slots[i].surface) CFRelease(slots[i].surface);
    if (pickerSurface) CFRelease(pickerSurface);
    [overlay release]; [upscaler release]; [targetView release];
    [super dealloc];
}
- (void)retire
{
    @synchronized(self) {
        retired=YES;
        if (pendingSlot>=0) { slots[pendingSlot].busy=NO; pendingSlot=-1; }
        if (showingSlot>=0) { slots[showingSlot].busy=NO; showingSlot=-1; }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        [upscaler cancelTemporalPresentation];
        overlay.layer.contents=nil;
        [overlay removeFromSuperview];
        [overlay release]; overlay=nil; [upscaler release]; upscaler=nil;
        [targetView release]; targetView=nil;
    });
}
- (void)releaseSlot:(unsigned)index generation:(uint64_t)value
{
    @synchronized(self) { if (slots[index].generation==value) slots[index].busy=NO; }
}
- (void)drainPending
{
    IOSurfaceRef surface=NULL;
    unsigned index=0;
    uint64_t value=0;
    @synchronized(self) {
        dispatchPending=NO;
        if (retired || disabled || pendingSlot<0) {
            if (pendingSlot>=0) { slots[pendingSlot].busy=NO; pendingSlot=-1; }
            return;
        }
        index=(unsigned)pendingSlot;
        pendingSlot=-1;
        value=slots[index].generation;
        surface=slots[index].surface;
        if (surface) CFRetain(surface);
    }
    if (!surface) { [self releaseSlot:index generation:value]; return; }
    [self present:surface slot:index generation:value];
    CFRelease(surface);
}
- (void)redraw
{
    @synchronized(self) { if (retired) return; }
    if (!targetView.window.isVisible || targetView.window.isMiniaturized) return;
    [self refreshBackingSizeOnMain];
    overlay.frame=targetView.bounds;
    if (sharpMode) return;
    if (pickerSurface)
        [upscaler offerRegionSelectionForSurface:pickerSurface needsDisplay:^{ [self redraw]; }];
    NSRect backing=[overlay convertRectToBacking:overlay.bounds];
    if (![upscaler redrawTemporalInLayer:overlay.layer frame:overlay.bounds width:(NSUInteger)backing.size.width
        height:(NSUInteger)backing.size.height needsDisplay:^{ [self redraw]; }]) overlay.hidden=YES;
}
- (void)present:(IOSurfaceRef)surface slot:(unsigned)index generation:(uint64_t)value
{
    int previousShowing = -1;
    uint64_t previousGen = 0;
    BOOL exactNearest = NO;
    @synchronized(self) {
        if (retired || value!=generation) { [self releaseSlot:index generation:value]; return; }
        exactNearest = sharpExactInteger;
    }
    if (!targetView.window.isVisible || targetView.window.isMiniaturized) {
        [self releaseSlot:index generation:value]; return;
    }
    [self refreshBackingSizeOnMain];
    overlay.frame=targetView.bounds;
    if (sharpMode) {
        overlay.layer.magnificationFilter = exactNearest ? kCAFilterNearest : kCAFilterLinear;
        overlay.layer.minificationFilter = kCAFilterLinear;
        overlay.layer.contents = (id)surface;
        overlay.hidden = NO;
        @synchronized(self) {
            if (showingSlot >= 0 && showingSlot != (int)index) {
                previousShowing = showingSlot;
                previousGen = slots[previousShowing].generation;
            }
            showingSlot = (int)index;
        }
        if (previousShowing >= 0)
            [self releaseSlot:(unsigned)previousShowing generation:previousGen];
        if (!logged) {
            logged=YES;
            NSLog(@"Wine sharp fullscreen: OpenGL/WineD3D prescaled %lux%lu -> %lux%lu (%@)",
                (unsigned long)sourceWidth, (unsigned long)sourceHeight,
                (unsigned long)IOSurfaceGetWidth(surface), (unsigned long)IOSurfaceGetHeight(surface),
                exactNearest ? @"nearest" : @"sharp-bilinear");
        }
        return;
    }
    overlay.hidden=NO;
    if (pickerSurface != surface) {
        CFRetain(surface);
        if (pickerSurface) CFRelease(pickerSurface);
        pickerSurface = surface;
    }
    [upscaler offerRegionSelectionForSurface:surface needsDisplay:^{ [self redraw]; }];
    NSRect backing=[overlay convertRectToBacking:overlay.bounds];
    BOOL ok=[upscaler presentSurface:surface inLayer:overlay.layer frame:overlay.bounds
        width:(NSUInteger)backing.size.width height:(NSUInteger)backing.size.height
        needsDisplay:^{ [self redraw]; } sourceConsumed:^{ [self releaseSlot:index generation:value]; }];
    if (!ok) overlay.hidden=YES;
    else if (!logged) {
        logged=YES; NSLog(@"Wine temporal: OpenGL/WineD3D IOSurface bridge submitted %lux%lu source",
            (unsigned long)IOSurfaceGetWidth(surface),(unsigned long)IOSurfaceGetHeight(surface));
    }
}
- (BOOL)loadFunctions:(CGLContextObj)context
{
    if (bindFramebuffer) return YES;
    GLint profile=0;
    CGLDescribePixelFormat(CGLGetPixelFormat(context),0,kCGLPFAOpenGLProfile,&profile);
    BOOL core=profile==kCGLOGLPVersion_3_2_Core || profile==kCGLOGLPVersion_GL4_Core;
    void *library=dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL",RTLD_LAZY|RTLD_LOCAL);
    if (!library) return NO;
    const char *suffix=core ? "" : "EXT";
    char name[80];
#define WGDI_LOAD(member, symbol) do { snprintf(name,sizeof(name),"%s%s",symbol,suffix); \
    *(void **)(&member)=dlsym(library,name); } while (0)
    WGDI_LOAD(bindFramebuffer,"glBindFramebuffer");
    WGDI_LOAD(genFramebuffers,"glGenFramebuffers");
    WGDI_LOAD(deleteFramebuffers,"glDeleteFramebuffers");
    WGDI_LOAD(framebufferTexture,"glFramebufferTexture2D");
    WGDI_LOAD(checkFramebuffer,"glCheckFramebufferStatus");
    WGDI_LOAD(blitFramebuffer,"glBlitFramebuffer");
#undef WGDI_LOAD
    dlclose(library);
    return bindFramebuffer && genFramebuffers && deleteFramebuffers && framebufferTexture && checkFramebuffer && blitFramebuffer;
}
- (void)clearGL
{
    for (unsigned i=0;i<WGDI_GL_TEMPORAL_SLOTS;++i) {
        if (slots[i].framebuffer && deleteFramebuffers) deleteFramebuffers(1,&slots[i].framebuffer);
        if (slots[i].texture) glDeleteTextures(1,&slots[i].texture);
        if (slots[i].surface) CFRelease(slots[i].surface);
        memset(&slots[i],0,sizeof(slots[i]));
    }
    pendingSlot=-1;
    showingSlot=-1;
    sourceWidth=sourceHeight=0;
    surfaceWidth=surfaceHeight=0;
    ++generation;
}
- (void)destroyGLResources:(CGLContextObj)context
{
    CGLContextObj previous=CGLGetCurrentContext();
    if (CGLSetCurrentContext(context)==kCGLNoError) {
        @synchronized(self) { [self clearGL]; }
        CGLSetCurrentContext(previous);
    }
}
- (void)captureContext:(CGLContextObj)context { [self captureContext:context front:NO]; }
- (void)captureContextFront:(CGLContextObj)context { [self captureContext:context front:YES]; }
- (void)captureContext:(CGLContextObj)context front:(BOOL)front
{
    @synchronized(self) { if (retired || disabled) {
        if (wgdiGLTrace()) { static int o0; if(!o0++) NSLog(@"WineGLTemporal: capture bail retired=%d disabled=%d",(int)retired,(int)disabled); }
        return; } }
    if (!context || CGLGetCurrentContext()!=context) {
        if (wgdiGLTrace()) { static int o1; if(!o1++) NSLog(@"WineGLTemporal: capture bail context=%p current=%p",context,CGLGetCurrentContext()); }
        return;
    }
    if (![self loadFunctions:context]) { @synchronized(self) { disabled=YES; }
        if (wgdiGLTrace()) NSLog(@"WineGLTemporal: capture bail loadFunctions failed, disabled=YES");
        return;
    }
    GLint size[2]={0,0},viewport[4]={0,0,0,0},enabled=0;
    CGLIsEnabled(context,kCGLCESurfaceBackingSize,&enabled);
    if (enabled) CGLGetParameter(context,kCGLCPSurfaceBackingSize,size);
    if (size[0]<=0 || size[1]<=0) {
        glGetIntegerv(GL_VIEWPORT,viewport); size[0]=viewport[0]+viewport[2]; size[1]=viewport[1]+viewport[3];
        if (wgdiGLTrace()) { static int o2; if(!o2++) NSLog(@"WineGLTemporal: size via viewport %dx%d (backingSize enabled=%d)",size[0],size[1],(int)enabled); }
    } else if (wgdiGLTrace()) { static int o3; if(!o3++) NSLog(@"WineGLTemporal: size via surface backing %dx%d",size[0],size[1]); }
    if (size[0]<=0 || size[1]<=0 || size[0]>4096 || size[1]>4096 ||
        (uint64_t)size[0]*size[1]>2u*1024u*1024u) {
        if (wgdiGLTrace()) { static int o4; if(!o4++) NSLog(@"WineGLTemporal: capture bail size %dx%d (cap 4096/2MP)",size[0],size[1]); }
        return;
    }
    NSUInteger outW = (NSUInteger)size[0], outH = (NSUInteger)size[1];
    BOOL exactNearest = NO;
    if (sharpMode) {
        NSUInteger bw = 0, bh = 0;
        @synchronized(self) { bw = backingWidth; bh = backingHeight; }
        if (bw <= (NSUInteger)size[0] || bh <= (NSUInteger)size[1]) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [self refreshBackingSizeOnMain];
                if (!retired) overlay.hidden = YES;
            });
            return;
        }
        exactNearest = ((bw % (NSUInteger)size[0]) == 0) && ((bh % (NSUInteger)size[1]) == 0);
        if (!exactNearest) {
            NSUInteger px = bw / (NSUInteger)size[0];
            NSUInteger py = bh / (NSUInteger)size[1];
            if (px < 1) px = 1;
            if (py < 1) py = 1;
            if ((px > 1 || py > 1) &&
                (NSUInteger)size[0] * px <= 4096 && (NSUInteger)size[1] * py <= 4096 &&
                (uint64_t)size[0] * px * (uint64_t)size[1] * py <= 16u * 1024u * 1024u)
            {
                outW = (NSUInteger)size[0] * px;
                outH = (NSUInteger)size[1] * py;
            }
        }
    }
    unsigned index=WGDI_GL_TEMPORAL_SLOTS; uint64_t value;
    @synchronized(self) {
        if (sourceWidth!=(NSUInteger)size[0] || sourceHeight!=(NSUInteger)size[1] ||
            surfaceWidth!=outW || surfaceHeight!=outH) {
            [self clearGL];
            sourceWidth=size[0]; sourceHeight=size[1];
            surfaceWidth=outW; surfaceHeight=outH;
        }
        sharpExactInteger = exactNearest;
        for (unsigned i=0;i<WGDI_GL_TEMPORAL_SLOTS;++i) if (!slots[i].busy) { index=i; break; }
        if (index==WGDI_GL_TEMPORAL_SLOTS) {
            if (wgdiGLTrace()) { static int o5; if(!o5++) NSLog(@"WineGLTemporal: capture bail, all %d slots busy",(int)WGDI_GL_TEMPORAL_SLOTS); }
            return;
        }
        slots[index].busy=YES; slots[index].generation=generation; value=generation;
    }
    struct WineTemporalGLSlot *slot=&slots[index];
    GLint readFBO=0,drawFBO=0,rectangle=0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_EXT,&readFBO);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_EXT,&drawFBO);
    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE_ARB,&rectangle);
    BOOL ok=YES;
    if (!slot->surface) {
        NSDictionary *properties=@{(id)kIOSurfaceWidth:@(outW),(id)kIOSurfaceHeight:@(outH),
            (id)kIOSurfaceBytesPerElement:@4,(id)kIOSurfaceBytesPerRow:@(((outW*4)+255)&~255),
            (id)kIOSurfacePixelFormat:@(0x42475241u)};
        slot->surface=IOSurfaceCreate((CFDictionaryRef)properties);
        if (!slot->surface) ok=NO;
        if (ok && sharpMode) {
            CGColorSpaceRef srgbSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            if (srgbSpace) {
                CFPropertyListRef plist = CGColorSpaceCopyPropertyList(srgbSpace);
                if (plist) {
                    IOSurfaceSetValue(slot->surface, kIOSurfaceColorSpace, plist);
                    CFRelease(plist);
                }
                CGColorSpaceRelease(srgbSpace);
            }
        }
        if (ok) {
            glGenTextures(1,&slot->texture); glBindTexture(GL_TEXTURE_RECTANGLE_ARB,slot->texture);
            CGLError error=CGLTexImageIOSurface2D(context,GL_TEXTURE_RECTANGLE_ARB,GL_RGBA8,(GLsizei)outW,(GLsizei)outH,
                GL_BGRA,GL_UNSIGNED_INT_8_8_8_8_REV,slot->surface,0);
            if (error!=kCGLNoError) ok=NO;
            genFramebuffers(1,&slot->framebuffer); bindFramebuffer(GL_FRAMEBUFFER_EXT,slot->framebuffer);
            framebufferTexture(GL_FRAMEBUFFER_EXT,GL_COLOR_ATTACHMENT0_EXT,GL_TEXTURE_RECTANGLE_ARB,slot->texture,0);
            glDrawBuffer(GL_COLOR_ATTACHMENT0_EXT);
            if (checkFramebuffer(GL_FRAMEBUFFER_EXT)!=GL_FRAMEBUFFER_COMPLETE_EXT) ok=NO;
        }
    }
    glBindTexture(GL_TEXTURE_RECTANGLE_ARB,(GLuint)rectangle);
    bindFramebuffer(GL_READ_FRAMEBUFFER_EXT,0);
    GLint oldReadBuffer=0; GLboolean doubleBuffered=GL_FALSE;
    glGetIntegerv(GL_READ_BUFFER,&oldReadBuffer); glGetBooleanv(GL_DOUBLEBUFFER,&doubleBuffered);
    /* Front-buffer presents (GL_FLUSH_PRESENT) must read GL_FRONT even on
       double-buffered drawables: the back buffer holds stale content. */
    glReadBuffer(front ? GL_FRONT : (doubleBuffered ? GL_BACK : GL_FRONT));
    bindFramebuffer(GL_DRAW_FRAMEBUFFER_EXT,slot->framebuffer);
    if (checkFramebuffer(GL_READ_FRAMEBUFFER_EXT)!=GL_FRAMEBUFFER_COMPLETE_EXT) ok=NO;
    GLboolean scissor=glIsEnabled(GL_SCISSOR_TEST);
    GLboolean srgb=glIsEnabled(GL_FRAMEBUFFER_SRGB_EXT);
    if (srgb) glDisable(GL_FRAMEBUFFER_SRGB_EXT);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    if (ok) {
        /* GL origin is bottom-left. Normalize once (and integer-prescale in sharp
         * mode) directly into the top-first IOSurface on the GPU. */
        blitFramebuffer(0,0,size[0],size[1],0,(GLint)outH,(GLint)outW,0,GL_COLOR_BUFFER_BIT,GL_NEAREST);
        /* Explicit inter-API publication: Core Animation / Metal starts only after GL finishes. */
        glFinish();
    }
    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (srgb) glEnable(GL_FRAMEBUFFER_SRGB_EXT);
    glReadBuffer((GLenum)oldReadBuffer);
    bindFramebuffer(GL_READ_FRAMEBUFFER_EXT,(GLuint)readFBO);
    bindFramebuffer(GL_DRAW_FRAMEBUFFER_EXT,(GLuint)drawFBO);
    if (!ok) {
        @synchronized(self) { disabled=YES; }
        NSLog(@"Wine temporal: OpenGL IOSurface unavailable; using original swap");
        [self releaseSlot:index generation:value];
        dispatch_async(dispatch_get_main_queue(), ^{ overlay.hidden=YES; });
        return;
    }
    BOOL needDispatch=NO;
    @synchronized(self) {
        if (retired || disabled || value!=generation) {
            if (slots[index].generation==value) slots[index].busy=NO;
            return;
        }
        if (pendingSlot>=0) slots[pendingSlot].busy=NO;
        pendingSlot=(int)index;
        if (!dispatchPending) { dispatchPending=YES; needDispatch=YES; }
    }
    if (needDispatch)
        dispatch_async(dispatch_get_main_queue(), ^{ [self drainPending]; });
}
@end

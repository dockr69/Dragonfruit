/* The whole Metal plug-in on the Vulkan back end (Lavapipe), driven through Metal's own API: every test runs on this
 * Mac's GPU and on the plug-in, and both must leave the same bytes.
 * plugin_test SHADERS.metal [NAME...]. MALUM_TEST_RUNS_ONLY=1: for a GPU that executes nothing (the fake A690): what is
 * drawn is not compared, but everything has to be accepted and to end. MALUM_TEST_BUNDLE: the plug-in from this bundle,
 * with service.c inserted by dyld; there is no A690 then, and it has to get by without. The kernel service is made up (service.c). */
#import <IOSurface/IOSurfaceObjC.h>
#import <Metal/Metal.h>
#include <stdio.h>

extern unsigned refused_requests(void) __attribute__((weak)); /* service.c */
enum { PORT = 0x1234 };
/* tests/turnip_fake_backend.cpp: the surface its kernel driver knows */
extern void malum_fake_surface(uint64_t bytes) __attribute__((weak));
extern void malum_fake_surface_id(uint32_t id) __attribute__((weak));

@interface NSObject (Plugin)
- (NSString *)vendorName;
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

/* --- the tests ----------------------------------------------------------- */
static id<MTLDevice> dev;
static id<MTLLibrary> lib;
static id<MTLCommandQueue> queue;
static NSMutableData *left; /* what a test leaves behind */
static NSString *problem;

static bool need(id x, NSString *what, NSError *e) {
    if (!x && !problem)
        problem = [NSString stringWithFormat:@"no %@: %@", what, e.localizedDescription ?: @"-"];
    return x != nil;
}
static void run(id<MTLCommandBuffer> cb) {
    __block bool called = false;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
      called = b.status == MTLCommandBufferStatusCompleted;
      dispatch_semaphore_signal(done);
    }];
    [cb commit];
    [cb waitUntilCompleted];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    if ((!called || cb.error) && !problem)
        problem =
            [NSString stringWithFormat:@"command buffer: status %lu, %@", (unsigned long)cb.status, cb.error];
}
static void keep(const void *p, size_t n) {
    [left appendBytes:p length:n];
}
static id<MTLBuffer> buffer(size_t n, uint8_t first) {
    id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (need(b, @"buffer", nil))
        for (size_t i = 0; i < n; i++)
            ((uint8_t *)b.contents)[i] = (uint8_t)(first + i * 7);
    return b;
}
static id<MTLTexture> texture(MTLPixelFormat f, NSUInteger w, NSUInteger h, bool mips, MTLStorageMode mode) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f
                                                                                 width:w
                                                                                height:h
                                                                             mipmapped:mips];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget |
              (f == MTLPixelFormatDepth32Float_Stencil8 ? 0 : MTLTextureUsageShaderWrite);
    d.storageMode = mode;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    need(t, @"texture", nil);
    return t;
}
static void keep_texture(id<MTLTexture> t, NSUInteger level) {
    const NSUInteger w = MAX(t.width >> level, 1), h = MAX(t.height >> level, 1);
    NSMutableData *d = [NSMutableData dataWithLength:w * h * 4];
    [t getBytes:d.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level];
    [left appendData:d];
}
static id<MTLTexture> checkers(bool mips) {
    id<MTLTexture> t = texture(MTLPixelFormatBGRA8Unorm, 64, 64, mips, MTLStorageModeShared);
    uint32_t px[64 * 64];
    for (unsigned i = 0; i < 64 * 64; i++)
        px[i] = 0xff000000u | (i % 64 / 8 + i / 64 / 8) % 2 * 0xffffff | (i % 64) << 2;
    [t replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:px bytesPerRow:256];
    return t;
}

static void compute(void) {
    NSError *e = nil;
    id<MTLComputePipelineState> p =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"saxpy"] error:&e];
    id<MTLBuffer> x = [dev newBufferWithLength:4096 options:0], y = [dev newBufferWithLength:4096 options:0];
    if (!need(p, @"pipeline", e) || !need(x, @"buffer", nil) || !need(y, @"buffer", nil)) return;
    for (int i = 0; i < 1024; i++)
        ((float *)x.contents)[i] = i, ((float *)y.contents)[i] = 1000 - i;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    const float a = 2.5f;
    [c setComputePipelineState:p];
    [c setBuffer:y offset:256 atIndex:0];
    [c setBuffer:x offset:512 atIndex:1];
    [c setBytes:&a length:4 atIndex:2];
    [c dispatchThreads:MTLSizeMake(700, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [c dispatchThreads:MTLSizeMake(100, 1, 1) threadsPerThreadgroup:MTLSizeMake(10, 1, 1)];
    [c endEncoding];
    run(cb);
    keep(y.contents, 4096);
}
static void turned_bits(void) {
    NSError *e = nil;
    id<MTLComputePipelineState> p =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"turn"] error:&e];
    id<MTLBuffer> x = [dev newBufferWithLength:256 options:0], y = [dev newBufferWithLength:1024 options:0];
    if (!need(p, @"pipeline", e) || !need(x, @"buffer", nil) || !need(y, @"buffer", nil)) return;
    for (uint32_t i = 0; i < 64; i++)
        ((uint32_t *)x.contents)[i] = 0x9e3779b9u * (i + 1);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:y offset:0 atIndex:0];
    [c setBuffer:x offset:0 atIndex:1];
    [c dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [c endEncoding];
    run(cb);
    keep(y.contents, 1024);
}
/* --- BC textures. A block's pixels are its two end points, never between them: there GPUs round differently. --- */
static uint64_t dice; /* each test begins with the same, for both GPUs */
static uint64_t bits(void) {
    dice ^= dice << 13, dice ^= dice >> 7;
    return dice ^= dice << 17;
}
static uint64_t ends(unsigned width, uint64_t r) { /* 'width' bits per pixel: all of them set, or none */
    uint64_t v = 0;
    for (unsigned i = 0; i < 64; i += width)
        if (r >> i & 1) v |= ((1ull << width) - 1) << i;
    return v;
}
static void block(MTLPixelFormat f, uint64_t b[2]) {
    const uint64_t colour = (bits() & 0xffffffffu) | (bits() & 0x55555555u) << 32,
                   one = (bits() & 0x7f7f) | (bits() & 0x249249249249u) << 16,
                   two = (bits() & 0x7f7f) | (bits() & 0x249249249249u) << 16;
    switch (f / 2) {
    case 65: b[0] = colour; break;                /* BC1 */
    case 66: b[0] = bits(), b[1] = colour; break; /* BC2 */
    case 67: b[0] = one, b[1] = colour; break;    /* BC3 */
    case 70: b[0] = one; break;                   /* BC4 */
    case 71: b[0] = one, b[1] = two; break;       /* BC5 */
    case 75: b[0] = 3 | bits() << 5, b[1] = (ends(4, bits()) & ~0xfull) | (bits() & 1); break; /* BC6H, mode 11 */
    default: b[0] = 0x40 | bits() << 7, b[1] = (ends(4, bits()) & ~0xfull) | (bits() & 1); /* BC7, mode 6 */
    }
}
static NSData *blocks_for(MTLPixelFormat f, size_t n, size_t each) {
    NSMutableData *d = [NSMutableData dataWithLength:n * each];
    for (size_t i = 0; i < n; i++) {
        uint64_t b[2] = {0};
        block(f, b);
        memcpy((uint8_t *)d.mutableBytes + i * each, b, each);
    }
    return d;
}
static void unpack(id<MTLTexture> t, NSUInteger images, float scale) {
    const bool deep = t.textureType == MTLTextureType3D;
    NSError *e = nil;
    id<MTLTexture> seen = deep ? t : [t newTextureViewWithPixelFormat:t.pixelFormat
                                                          textureType:MTLTextureType2DArray
                                                               levels:NSMakeRange(0, t.mipmapLevelCount)
                                                               slices:NSMakeRange(0, images)];
    id<MTLFunction> fn = [lib newFunctionWithName:deep ? @"unpack_3d" : @"unpack"];
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:fn error:&e];
    id<MTLBuffer> out = [dev newBufferWithLength:65536 options:0];
    if (!need(p, @"pipeline", e) || !need(seen, @"view", nil) || !need(out, @"buffer", nil)) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setTexture:seen atIndex:0];
    [c setBuffer:out offset:0 atIndex:0];
    [c setBytes:&scale length:4 atIndex:1];
    uint32_t first = 0;
    for (uint32_t l = 0; l < t.mipmapLevelCount; l++) {
        const uint32_t w = (uint32_t)MAX(t.width >> l, 1), h = (uint32_t)MAX(t.height >> l, 1),
                       n = deep ? (uint32_t)MAX(images >> l, 1) : (uint32_t)images, at[4] = {first, w, h, l};
        [c setBytes:at length:16 atIndex:2];
        [c dispatchThreads:MTLSizeMake(w, h, n) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        first += w * h * n;
    }
    [c endEncoding];
    run(cb);
    keep(out.contents, first * 16);
}
static id<MTLTexture> bc_texture(MTLPixelFormat f, MTLTextureType type, NSUInteger images, size_t each) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = type;
    d.pixelFormat = f;
    d.width = 22, d.height = type == MTLTextureTypeCube ? 22 : 18;
    if (type == MTLTextureType3D) d.depth = images;
    if (type == MTLTextureType2DArray) d.arrayLength = images;
    d.mipmapLevelCount = 5;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    if (!need(t, [NSString stringWithFormat:@"texture of format %lu", (unsigned long)f], nil)) return nil;
    for (NSUInteger l = 0; l < 5; l++) {
        const NSUInteger w = MAX(d.width >> l, 1), h = MAX(d.height >> l, 1), x = (w + 3) / 4, y = (h + 3) / 4;
        if (type == MTLTextureType3D) {
            const NSUInteger n = MAX(images >> l, 1);
            [t replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, n) mipmapLevel:l slice:0
                   withBytes:blocks_for(f, x * y * n, each).bytes bytesPerRow:x * each bytesPerImage:x * y * each];
            continue;
        }
        for (NSUInteger s = 0; s < images; s++)
            [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l slice:s
                   withBytes:blocks_for(f, x * y, each).bytes bytesPerRow:x * each bytesPerImage:x * y * each];
    }
    return t;
}
static const struct {
    MTLPixelFormat f;
    size_t each;
    float scale;
} bc[] = {{MTLPixelFormatBC1_RGBA, 8, 255},         {MTLPixelFormatBC1_RGBA_sRGB, 8, 255},
          {MTLPixelFormatBC2_RGBA, 16, 255},        {MTLPixelFormatBC2_RGBA_sRGB, 16, 255},
          {MTLPixelFormatBC3_RGBA, 16, 255},        {MTLPixelFormatBC3_RGBA_sRGB, 16, 255},
          {MTLPixelFormatBC4_RUnorm, 8, 255},       {MTLPixelFormatBC4_RSnorm, 8, 127},
          {MTLPixelFormatBC5_RGUnorm, 16, 255},     {MTLPixelFormatBC5_RGSnorm, 16, 127},
          {MTLPixelFormatBC6H_RGBFloat, 16, 256},   {MTLPixelFormatBC6H_RGBUfloat, 16, 256},
          {MTLPixelFormatBC7_RGBAUnorm, 16, 255},   {MTLPixelFormatBC7_RGBAUnorm_sRGB, 16, 255}};
static void bc_each(bool srgb) {
    dice = 0x9e3779b97f4a7c15u;
    if (!dev.supportsBCTextureCompression) problem = @"no BC textures";
    for (unsigned i = 0; i < sizeof bc / sizeof *bc && !problem; i++) {
        if (srgb != (bc[i].f % 2 && (bc[i].f < 140 || bc[i].f > 151))) continue;
        id<MTLTexture> t = bc_texture(bc[i].f, MTLTextureType2DArray, 3, bc[i].each);
        if (t) unpack(t, 3, bc[i].scale);
    }
}
static void bc_formats(void) { bc_each(false); }
static void bc_srgb(void) { bc_each(true); }
static void bc_shapes(void) {
    dice = 0x9e3779b97f4a7c15u;
    id<MTLTexture> cube = bc_texture(MTLPixelFormatBC7_RGBAUnorm, MTLTextureTypeCube, 6, 16),
                   deep = bc_texture(MTLPixelFormatBC3_RGBA, MTLTextureType3D, 5, 16),
                   flat = bc_texture(MTLPixelFormatBC4_RUnorm, MTLTextureType2D, 1, 8);
    if (problem) return;
    unpack(cube, 6, 255), unpack(deep, 5, 255), unpack(flat, 1, 255);
    unpack([cube newTextureViewWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm
                                   textureType:MTLTextureType2D
                                        levels:NSMakeRange(1, 1)
                                        slices:NSMakeRange(4, 1)], 1, 255);
    /* several levels from a later slice on */
    unpack([cube newTextureViewWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm
                                   textureType:MTLTextureType2DArray
                                        levels:NSMakeRange(1, 4)
                                        slices:NSMakeRange(2, 3)], 3, 255);
}
/* into a slice and level from a buffer, from texture to texture, and back into a buffer */
static void bc_copies(void) {
    dice = 0x9e3779b97f4a7c15u;
    id<MTLTexture> a = bc_texture(MTLPixelFormatBC1_RGBA, MTLTextureType2DArray, 3, 8),
                   b = bc_texture(MTLPixelFormatBC1_RGBA, MTLTextureType2DArray, 3, 8);
    id<MTLBuffer> from = buffer(1024, 0), to = buffer(1024, 9);
    if (problem) return;
    memcpy(from.contents, blocks_for(MTLPixelFormatBC1_RGBA, 128, 8).bytes, 1024);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    [c copyFromBuffer:from sourceOffset:64 sourceBytesPerRow:48 sourceBytesPerImage:144 sourceSize:MTLSizeMake(11, 9, 1)
            toTexture:a destinationSlice:2 destinationLevel:1 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [c copyFromTexture:a sourceSlice:2 sourceLevel:1 sourceOrigin:MTLOriginMake(4, 4, 0) sourceSize:MTLSizeMake(7, 5, 1)
             toTexture:b destinationSlice:1 destinationLevel:1 destinationOrigin:MTLOriginMake(4, 4, 0)];
    [c copyFromTexture:b sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(8, 4, 0) sourceSize:MTLSizeMake(14, 14, 1)
              toBuffer:to destinationOffset:128 destinationBytesPerRow:64 destinationBytesPerImage:256];
    [c endEncoding];
    run(cb);
    unpack(a, 3, 255), unpack(b, 3, 255);
    keep(to.contents, 1024);
    uint8_t read[2 * 2 * 8] = {0};
    [b getBytes:read bytesPerRow:16 bytesPerImage:32 fromRegion:MTLRegionMake2D(4, 4, 7, 5) mipmapLevel:1 slice:1];
    keep(read, sizeof read);
}
static void heap(void) {
    MTLHeapDescriptor *d = [MTLHeapDescriptor new];
    d.size = 65536;
    d.storageMode = MTLStorageModeShared;
    id<MTLHeap> h = [dev newHeapWithDescriptor:d];
    if (!need(h, @"heap", nil)) return;
    id<MTLBuffer> a = [h newBufferWithLength:5000 options:0], b = [h newBufferWithLength:5000 options:0];
    if (!need(a, @"heap buffer", nil) || !need(b, @"heap buffer", nil)) return;
    memset(a.contents, 0, 5000);
    for (int i = 0; i < 5000; i++)
        ((uint8_t *)b.contents)[i] = (uint8_t)(i * 3);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    [c copyFromBuffer:b sourceOffset:4 toBuffer:a destinationOffset:100 size:4000];
    [c endEncoding];
    run(cb);
    keep(a.contents, 5000);
}
static void blits(void) {
    id<MTLBuffer> a = buffer(64 * 64 * 4, 1), b = buffer(64 * 64 * 4, 9);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 64, 64, false, MTLStorageModeShared);
    id<MTLTexture> u = texture(MTLPixelFormatRGBA8Unorm, 64, 64, false, MTLStorageModePrivate);
    if (problem) return;
    memset(b.contents, 0, b.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    const MTLSize all = MTLSizeMake(64, 64, 1);
    const MTLOrigin zero = MTLOriginMake(0, 0, 0);
    [c copyFromBuffer:a
               sourceOffset:0
          sourceBytesPerRow:256
        sourceBytesPerImage:0
                 sourceSize:all
                  toTexture:t
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:zero];
    [c copyFromTexture:t
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:zero
               sourceSize:all
                toTexture:u
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:zero];
    [c copyFromTexture:t
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(3, 5, 0)
               sourceSize:MTLSizeMake(20, 11, 1)
                toTexture:u
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(30, 40, 0)];
    [c copyFromTexture:u
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:zero
                      sourceSize:all
                        toBuffer:b
               destinationOffset:0
          destinationBytesPerRow:256
        destinationBytesPerImage:0];
    [c fillBuffer:b range:NSMakeRange(12, 100) value:0xab];
    [c endEncoding];
    run(cb);
    keep(b.contents, b.length);
    keep_texture(t, 0);
}
static void mipmaps(void) {
    id<MTLTexture> t = checkers(true);
    if (problem) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    [c generateMipmapsForTexture:t];
    [c endEncoding];
    run(cb);
    for (NSUInteger l = 0; l < t.mipmapLevelCount; l++)
        keep_texture(t, l);
}
static void depth_stencil_copies(void) {
    id<MTLTexture> t = texture(MTLPixelFormatDepth32Float_Stencil8, 40, 24, false, MTLStorageModePrivate);
    id<MTLBuffer> z = [dev newBufferWithLength:48 * 4 * 24 options:0], s = buffer(48 * 24, 3),
                  back = buffer(48 * 5 * 24, 0);
    if (problem) return;
    for (int i = 0; i < 48 * 24; i++)
        ((float *)z.contents)[i] = i / 2000.f;
    memset(back.contents, 0, back.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    const MTLSize all = MTLSizeMake(40, 24, 1);
    const MTLOrigin zero = MTLOriginMake(0, 0, 0);
    [c copyFromBuffer:z
               sourceOffset:0
          sourceBytesPerRow:192
        sourceBytesPerImage:0
                 sourceSize:all
                  toTexture:t
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:zero
                    options:MTLBlitOptionDepthFromDepthStencil];
    [c copyFromBuffer:s
               sourceOffset:0
          sourceBytesPerRow:48
        sourceBytesPerImage:0
                 sourceSize:all
                  toTexture:t
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:zero
                    options:MTLBlitOptionStencilFromDepthStencil];
    [c copyFromTexture:t
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:zero
                      sourceSize:all
                        toBuffer:back
               destinationOffset:0
          destinationBytesPerRow:192
        destinationBytesPerImage:0
                         options:MTLBlitOptionDepthFromDepthStencil];
    [c copyFromTexture:t
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:zero
                      sourceSize:all
                        toBuffer:back
               destinationOffset:192 * 24
          destinationBytesPerRow:48
        destinationBytesPerImage:0
                         options:MTLBlitOptionStencilFromDepthStencil];
    [c endEncoding];
    run(cb);
    keep(back.contents, back.length);
}
#include "simd_test.h"
#include "commands_test.h"
#include "choice_test.h"
#include "tessellation_test.h"
static void texture_kernel(void) {
    NSError *e = nil;
    id<MTLComputePipelineState> p =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"paint"] error:&e];
    id<MTLTexture> in = checkers(false),
                   out = texture(MTLPixelFormatRGBA8Unorm, 64, 64, false, MTLStorageModeShared);
    if (!need(p, @"pipeline", e) || problem) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setTexture:out atIndex:0];
    [c setTexture:in atIndex:1];
    [c dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [c endEncoding];
    run(cb);
    keep_texture(out, 0);
}
/* two quads with 't', the second behind the first and blended, into 'target', whose format is 'cf' */
static void draw_with(id<MTLTexture> t, id<MTLTexture> target, MTLPixelFormat cf, bool stencil) {
    NSError *e = nil;
    const MTLPixelFormat zf = stencil ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"quad_fragment"];
    d.colorAttachments[0].pixelFormat = cf;
    d.colorAttachments[0].blendingEnabled = YES;
    d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    d.depthAttachmentPixelFormat = zf;
    if (stencil) d.stencilAttachmentPixelFormat = zf;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat4;
    v.attributes[1].format = MTLVertexFormatFloat2;
    v.attributes[1].offset = 16;
    v.layouts[0].stride = 24;
    d.vertexDescriptor = v;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    MTLDepthStencilDescriptor *zd = [MTLDepthStencilDescriptor new];
    zd.depthCompareFunction = MTLCompareFunctionLess;
    zd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> zs = [dev newDepthStencilStateWithDescriptor:zd];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.sAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:sd];
    id<MTLTexture> z = texture(zf, target.width, target.height, false, MTLStorageModePrivate);
    if (!need(p, @"pipeline", e) || !need(zs, @"depth state", nil) || !need(s, @"sampler", nil) || problem)
        return;
    static const float corners[] = {-0.5, -0.5, 0.25, 1, 0, 0, 0.5, -0.5, 0.25, 1, 1, 0,
                                    -0.5, 0.5,  0.25, 1, 0, 1, 0.5, 0.5,  0.25, 1, 1, 1};
    static const uint16_t order[] = {0, 1, 2, 2, 1, 3};
    id<MTLBuffer> vb = [dev newBufferWithBytes:corners length:sizeof corners options:0];
    id<MTLBuffer> ib = [dev newBufferWithBytes:order length:sizeof order options:0];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = target;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1);
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    r.depthAttachment.texture = z;
    r.depthAttachment.clearDepth = 1;
    r.depthAttachment.loadAction = MTLLoadActionClear;
    if (stencil) r.stencilAttachment.texture = z;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:p];
    [c setDepthStencilState:zs];
    [c setVertexBuffer:vb offset:0 atIndex:0];
    [c setFragmentTexture:t atIndex:0];
    [c setFragmentSamplerState:s atIndex:0];
    static const float move[2][4] = {{1, 1, 0, 0}, {1, 1, 0.25, 0.25}},
                       tint[2][4] = {{1, 1, 1, 1}, {1, 0, 0, 0.5}};
    [c setVertexBytes:move[0] length:16 atIndex:1];
    [c setFragmentBytes:tint[0] length:16 atIndex:0];
    [c drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [c setVertexBytes:move[1] length:16 atIndex:1];
    [c setFragmentBytes:tint[1] length:16 atIndex:0];
    [c drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                  indexCount:6
                   indexType:MTLIndexTypeUInt16
                 indexBuffer:ib
           indexBufferOffset:0];
    [c endEncoding];
    run(cb);
}
/* A command buffer of the test below: 'from' over all of 'to', smaller and moved a little */
static id<MTLCommandBuffer> next_picture(id<MTLRenderPipelineState> p, id<MTLSamplerState> s, id<MTLTexture> from,
                                         id<MTLTexture> to, unsigned i, bool clear) {
    static const float corners[] = {-1, -1, 0.25, 1, 0, 0, 1, -1, 0.25, 1, 1, 0,
                                    -1, 1,  0.25, 1, 0, 1, 1, 1,  0.25, 1, 1, 1};
    const float move[4] = {1, 1, 0, 0}, tint[4] = {i % 3 / 2.f, i % 5 / 4.f, i % 7 / 6.f, 0.25};
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = to;
    r.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0.5, 1, 1);
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:p];
    [c setVertexBytes:corners length:sizeof corners atIndex:0];
    [c setVertexBytes:move length:16 atIndex:1];
    [c setFragmentBytes:tint length:16 atIndex:0];
    [c setFragmentTexture:from atIndex:0];
    [c setFragmentSamplerState:s atIndex:0];
    [c setScissorRect:(MTLScissorRect){i % 32, i % 16, 64, 96}];
    [c drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [c endEncoding];
    return cb;
}
static id<MTLRenderPipelineState> picture_pipeline(NSError **e) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"quad_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.colorAttachments[0].blendingEnabled = YES;
    d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat4;
    v.attributes[1].format = MTLVertexFormatFloat2;
    v.attributes[1].offset = 16;
    v.layouts[0].stride = 24;
    d.vertexDescriptor = v;
    return [dev newRenderPipelineStateWithDescriptor:d error:e];
}
/* -commit waits neither for the GPU nor for the handlers of the command buffer before: one of them waits here for what
 * the committing thread does later. The work, the handlers and an event keep their order. */
static void ahead(void) {
    enum { COUNT = 60, HELD = 5, FREED = 9 };
    NSError *e = nil;
    id<MTLRenderPipelineState> p = picture_pipeline(&e);
    id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    id<MTLTexture> t[2] = {texture(MTLPixelFormatBGRA8Unorm, 128, 128, false, MTLStorageModeShared),
                           texture(MTLPixelFormatBGRA8Unorm, 128, 128, false, MTLStorageModeShared)};
    id<MTLSharedEvent> event = [dev newSharedEvent];
    id<MTLCommandQueue> other = [dev newCommandQueue];
    id<MTLBuffer> copy = [dev newBufferWithLength:128 * 128 * 4 options:MTLResourceStorageModeShared];
    if (!need(p, @"pipeline", e) || !need(s, @"sampler", nil) || !need(event, @"event", nil) ||
        !need(copy, @"buffer", nil) || problem)
        return;
    dispatch_semaphore_t gate = dispatch_semaphore_create(0);
    __block bool freed = false, wrong = false;
    __block unsigned scheduled = 0, completed = 0;
    id<MTLCommandBuffer> last = nil;
    for (unsigned i = 0; i < COUNT; i++) @autoreleasepool {
            id<MTLCommandBuffer> cb = next_picture(p, s, i ? t[(i + 1) % 2] : checkers(false), t[i % 2], i, i < 2);
            [cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
              wrong |= scheduled++ != i || b.status < MTLCommandBufferStatusScheduled;
            }];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
              wrong |= completed++ != i || b.status != MTLCommandBufferStatusCompleted;
              if (i == HELD) freed = !dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
            }];
            if (i == COUNT - 1) [cb encodeSignalEvent:event value:1];
            [cb commit];
            if (i == FREED) dispatch_semaphore_signal(gate);
            last = cb;
        }
    id<MTLCommandBuffer> after = [other commandBuffer];
    [after encodeWaitForEvent:event value:1];
    id<MTLBlitCommandEncoder> c = [after blitCommandEncoder];
    [c copyFromTexture:t[(COUNT - 1) % 2]
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(128, 128, 1)
                        toBuffer:copy
               destinationOffset:0
          destinationBytesPerRow:512
        destinationBytesPerImage:0];
    [c endEncoding];
    run(after);
    [last waitUntilCompleted];
    if (!problem && !freed) problem = @"-commit waited for a handler";
    if (!problem && (wrong || scheduled != COUNT || completed != COUNT))
        problem = [NSString stringWithFormat:@"handlers: %u and %u of %d, %s", scheduled, completed, COUNT,
                                             wrong ? "out of order" : "in order"];
    keep(copy.contents, copy.length);
    keep_texture(t[COUNT % 2], 0);
}
/* Four threads, each with a chain of pictures of its own, some of which it waits for; what a thread lets go of is still
 * in use. */
static void side_by_side(void) {
    enum { THREADS = 4, PICTURES = 40 };
    NSError *e = nil;
    id<MTLRenderPipelineState> p = picture_pipeline(&e);
    id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    if (!need(p, @"pipeline", e) || !need(s, @"sampler", nil)) return;
    NSMutableArray<NSMutableData *> *seen = [NSMutableArray array];
    for (unsigned i = 0; i < THREADS; i++)
        [seen addObject:[NSMutableData dataWithLength:128 * 128 * 4]];
    id<MTLTexture> first = checkers(false);
    __block _Atomic unsigned completed = 0, unfinished = 0;
    dispatch_apply(THREADS, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t k) {
      id<MTLTexture> before = first;
      for (unsigned i = 0; i < PICTURES; i++) @autoreleasepool {
              id<MTLTexture> now = texture(MTLPixelFormatBGRA8Unorm, 128, 128, false, MTLStorageModeShared);
              id<MTLCommandBuffer> cb = next_picture(p, s, before, now, i + (unsigned)k, true);
              [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { completed += !b.error; }];
              [cb commit];
              if (i % 8 == k) {
                  [cb waitUntilCompleted];
                  unfinished += cb.status != MTLCommandBufferStatusCompleted;
              }
              before = now;
              if (i == PICTURES - 1) {
                  [cb waitUntilCompleted];
                  [now getBytes:seen[k].mutableBytes
                      bytesPerRow:512
                       fromRegion:MTLRegionMake2D(0, 0, 128, 128)
                      mipmapLevel:0];
              }
          }
    });
    for (int i = 0; i < 3000 && completed < THREADS * PICTURES; i++)
        usleep(1000);
    if (!problem && (completed != THREADS * PICTURES || unfinished))
        problem = [NSString stringWithFormat:@"%u completed, %u waits returned early", completed, unfinished];
    for (NSMutableData *d in seen)
        [left appendData:d];
}
static void draw(id<MTLTexture> target, bool stencil) {
    draw_with(checkers(false), target, target.pixelFormat, stencil);
}
/* What Core Animation keeps flattened layers in: a two-plane format, without a surface */
/* as many colour targets as Metal has, each of its own format: cleared, one blended, one masked; then half of them
 * drawn over by a function that reads two of them */
static void eight_targets(void) {
    static const MTLPixelFormat f[8] = {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Float,
                                        MTLPixelFormatRG16Float,  MTLPixelFormatR32Uint,    MTLPixelFormatRGB10A2Unorm,
                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Uint};
    NSError *e = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLTexture> t[8];
    id<MTLRenderPipelineState> p[2];
    for (int i = 0; i < 8; i++) {
        t[i] = texture(f[i], 64, 48, false, MTLStorageModeShared);
        d.colorAttachments[i].pixelFormat = f[i];
        r.colorAttachments[i].texture = t[i];
        r.colorAttachments[i].loadAction = MTLLoadActionClear;
        r.colorAttachments[i].clearColor = MTLClearColorMake(i & 1, 0.2, 0.4, 0.6);
        r.colorAttachments[i].storeAction = MTLStoreActionStore;
    }
    if (problem) return;
    r.colorAttachments[4].clearColor = r.colorAttachments[7].clearColor = MTLClearColorMake(9, 8, 7, 6);
    d.colorAttachments[5].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
    d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
    for (int k = 0; k < 2; k++) {
        d.colorAttachments[6].blendingEnabled = !k;
        d.colorAttachments[6].destinationRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[6].destinationAlphaBlendFactor = MTLBlendFactorOne;
        d.fragmentFunction = [lib newFunctionWithName:k ? @"eight_again" : @"eight_fragment"];
        p[k] = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        if (!need(p[k], @"pipeline", e)) return;
    }
    const float where[2][4] = {{1, 1, 0.5, 0}, {-0.5, 0.5, 0.5, 0}};
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int k = 0; k < 2; k++) {
        id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
        [c setRenderPipelineState:p[k]];
        [c setVertexBytes:where[k] length:16 atIndex:0];
        [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [c endEncoding];
        for (int i = 0; i < 8; i++)
            r.colorAttachments[i].loadAction = MTLLoadActionLoad;
    }
    run(cb);
    for (int i = 0; i < 8 && !problem; i++)
        keep_texture(t[i], 0);
}
static void two_planes(void) {
    const MTLPixelFormat f = (MTLPixelFormat)550;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f
                                                                                 width:128
                                                                                height:128
                                                                             mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> kept = [dev newTextureWithDescriptor:d],
                   t = texture(MTLPixelFormatBGRA8Unorm, 128, 128, false, MTLStorageModeShared);
    if (!need(kept, @"two-plane texture", nil) || problem) return;
    draw_with(checkers(false), kept, f, false);
    if (!problem) draw_with(kept, t, t.pixelFormat, false);
    if (!problem) keep_texture(t, 0);
}
static void render(void) {
    id<MTLTexture> t = texture(MTLPixelFormatBGRA8Unorm, 128, 128, false, MTLStorageModeShared);
    if (t) draw(t, false);
    if (!problem) keep_texture(t, 0);
}
static void render_stencil(void) {
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 128, 128, false, MTLStorageModePrivate);
    if (t) draw(t, true);
    if (problem) return;
    id<MTLBuffer> b = [dev newBufferWithLength:128 * 128 * 4 options:0];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    [c copyFromTexture:t
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(128, 128, 1)
                        toBuffer:b
               destinationOffset:0
          destinationBytesPerRow:512
        destinationBytesPerImage:0];
    [c endEncoding];
    run(cb);
    keep(b.contents, b.length);
}
static void surface(void) {
    IOSurface *s = [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth : @128,
        IOSurfacePropertyKeyHeight : @128,
        IOSurfacePropertyKeyBytesPerElement : @4,
        IOSurfacePropertyKeyPixelFormat : @((uint32_t)'BGRA'),
    }];
    if (malum_fake_surface) {
        malum_fake_surface(s.allocationSize);
        malum_fake_surface_id(s.surfaceID);
    }
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:128
                                                          height:128
                                                       mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:(__bridge IOSurfaceRef)s plane:0];
    if (!need(t, @"surface texture", nil)) return;
    draw(t, false);
    [s lockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
    for (int y = 0; y < 128; y++)
        keep((uint8_t *)s.baseAddress + y * s.bytesPerRow, 512);
    [s unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
}

/* An IOSurface's seed: what else has the surface (WindowServer, another process) copies it again only when the seed
 * moved. Every write moves it on Apple's driver, no read does. By whether it moved; the two runs are told apart by
 * the order the tests run in, the Mac first. */
@interface NSObject (SurfaceBuffer)
- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface;
@end
static IOSurface *new_surface(void) {
    IOSurface *s = [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth : @64,
        IOSurfacePropertyKeyHeight : @64,
        IOSurfacePropertyKeyBytesPerElement : @4,
        IOSurfacePropertyKeyPixelFormat : @((uint32_t)'BGRA'),
    }];
    if (malum_fake_surface) {
        malum_fake_surface(s.allocationSize);
        malum_fake_surface_id(s.surfaceID);
    }
    return s;
}
static uint32_t seed_was;
static void seed(IOSurface *s, const char *what) {
    const uint32_t now = IOSurfaceGetSeed((__bridge IOSurfaceRef)s);
    const uint8_t moved = now != seed_was;
    seed_was = now;
    keep(&moved, 1);
    printf("     %s: seed %s after %s\n", dev.name.UTF8String, moved ? "moved" : "stayed", what);
}
static void clear(id<MTLTexture> t) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = t;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:r] endEncoding];
    run(cb);
}
static void seeds(void) {
    IOSurface *s = new_surface();
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:64
                                                          height:64
                                                       mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
              MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:(__bridge IOSurfaceRef)s plane:0];
    if (!need(t, @"surface texture", nil)) return;
    const MTLRegion all = MTLRegionMake2D(0, 0, 64, 64);
    static uint32_t px[64 * 64];
    seed_was = IOSurfaceGetSeed((__bridge IOSurfaceRef)s);
    [t replaceRegion:all mipmapLevel:0 withBytes:px bytesPerRow:256];
    seed(s, "replaceRegion");
    [t getBytes:px bytesPerRow:256 fromRegion:all mipmapLevel:0];
    seed(s, "getBytes");
    [[t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB] replaceRegion:all
                                                                       mipmapLevel:0
                                                                         withBytes:px
                                                                       bytesPerRow:256];
    seed(s, "replaceRegion on a view");
    clear(t);
    seed(s, "a render pass");
    id<MTLBuffer> b = buffer(64 * 64 * 4, 3);
    id<MTLTexture> other = checkers(false);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    [c copyFromBuffer:b
               sourceOffset:0
          sourceBytesPerRow:256
        sourceBytesPerImage:0
                 sourceSize:MTLSizeMake(64, 64, 1)
                  toTexture:t
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
    [c endEncoding];
    run(cb);
    seed(s, "a copy from a buffer");
    cb = [queue commandBuffer];
    c = [cb blitCommandEncoder];
    [c copyFromTexture:other toTexture:t];
    [c endEncoding];
    run(cb);
    seed(s, "a copy from a texture");
    cb = [queue commandBuffer];
    c = [cb blitCommandEncoder];
    [c copyFromTexture:t
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(64, 64, 1)
                        toBuffer:b
               destinationOffset:0
          destinationBytesPerRow:256
        destinationBytesPerImage:0];
    [c endEncoding];
    run(cb);
    seed(s, "a copy to a buffer");
    NSError *e = nil;
    id<MTLComputePipelineState> p =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"paint"] error:&e];
    if (!need(p, @"pipeline", e)) return;
    cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> k = [cb computeCommandEncoder];
    [k setComputePipelineState:p];
    [k setTexture:t atIndex:0];
    [k setTexture:other atIndex:1];
    [k dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [k endEncoding];
    run(cb);
    seed(s, "a kernel that writes it");
    /* a texture over a buffer over a surface */
    IOSurface *under = new_surface();
    id<MTLBuffer> over = [(id)dev newBufferWithIOSurface:(__bridge IOSurfaceRef)under];
    if (!need(over, @"buffer of a surface", nil)) return;
    d.storageMode = over.storageMode;
    id<MTLTexture> l = [over newTextureWithDescriptor:d offset:0 bytesPerRow:under.bytesPerRow];
    if (!need(l, @"texture over it", nil)) return;
    seed_was = IOSurfaceGetSeed((__bridge IOSurfaceRef)under);
    [l replaceRegion:all mipmapLevel:0 withBytes:px bytesPerRow:256];
    seed(under, "replaceRegion on a texture over its buffer");
    [l getBytes:px bytesPerRow:256 fromRegion:all mipmapLevel:0];
    seed(under, "getBytes there");
    clear(l);
    seed(under, "a render pass into it");
}

/* MTLPipelineOptionFailOnBinaryArchiveMiss: a descriptor that brings archives which do not hold the pipeline gets an
 * error and no pipeline; without archives the option changes nothing. The archive is an empty one of this Mac's GPU
 * for both devices: the plug-in makes none. */
static void outcome(const char *what, id pso, id reflection, NSError *e) {
    const uint8_t got[3] = {pso != nil, reflection != nil, e != nil};
    keep(got, sizeof got);
    printf("     %s: %s: pipeline %d, reflection %d, error %d\n", dev.name.UTF8String, what, got[0], got[1],
           got[2]);
}
static void archive_miss(void) {
    static id<MTLBinaryArchive> empty;
    NSError *e = nil;
    if (!empty)
        empty =
            [MTLCreateSystemDefaultDevice() newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new]
                                                                     error:&e];
    if (!need(empty, @"archive", e)) return;
    const MTLPipelineOption fail = MTLPipelineOptionFailOnBinaryArchiveMiss;
    for (int step = 0; step < 3; ++step) {
        NSArray *archives = step == 0 ? nil : step == 1 ? @[] : @[ empty ];
        const char *which = step == 0   ? "no archives"
                            : step == 1 ? "no archive in the array"
                                        : "an empty archive";
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
        r.fragmentFunction = [lib newFunctionWithName:@"quad_fragment"];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
        v.attributes[0].format = MTLVertexFormatFloat4;
        v.attributes[1].format = MTLVertexFormatFloat2;
        v.attributes[1].offset = 16;
        v.layouts[0].stride = 24;
        r.vertexDescriptor = v;
        MTLComputePipelineDescriptor *k = [MTLComputePipelineDescriptor new];
        k.computeFunction = [lib newFunctionWithName:@"saxpy"];
        if (archives) r.binaryArchives = k.binaryArchives = archives;
        NSError *re = nil, *ke = nil;
        MTLRenderPipelineReflection *rr = nil;
        MTLComputePipelineReflection *kr = nil;
        id rp = [dev newRenderPipelineStateWithDescriptor:r options:fail reflection:&rr error:&re];
        outcome([NSString stringWithFormat:@"render, %s", which].UTF8String, rp, rr, re);
        id kp = [dev newComputePipelineStateWithDescriptor:k options:fail reflection:&kr error:&ke];
        outcome([NSString stringWithFormat:@"compute, %s", which].UTF8String, kp, kr, ke);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id ap = nil, ar = nil;
        __block NSError *ae = nil;
        /* This Mac's driver crashes here in this program, in the copy of its own completion block, for an empty
         * archive: its answer is then the one it gave right away. */
        if (step == 2 && [dev.name hasPrefix:@"Apple"])
            ap = rp, ar = rr, ae = re;
        else {
            [dev newRenderPipelineStateWithDescriptor:r
                                              options:fail
                                    completionHandler:^(id<MTLRenderPipelineState> p,
                                                        MTLRenderPipelineReflection *x, NSError *err) {
                                      ap = p, ar = x, ae = err;
                                      dispatch_semaphore_signal(done);
                                    }];
            dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
        }
        outcome([NSString stringWithFormat:@"render later, %s", which].UTF8String, ap, ar, ae);
        NSError *plain = nil;
        id pp = [dev newRenderPipelineStateWithDescriptor:r options:0 reflection:nil error:&plain];
        outcome([NSString stringWithFormat:@"render without the option, %s", which].UTF8String, pp, nil,
                plain);
    }
}
/* A command buffer behind an event is encoded now and run later: what its encoders were given is free afterwards. */
static void recorded(void) {
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    id<MTLBuffer> to = [dev newBufferWithLength:256 options:0];
    __weak id<MTLBuffer> gone = nil;
    if (!need(ev, @"event", nil) || !need(to, @"buffer", nil)) return;
    @autoreleasepool {
        id<MTLBuffer> from = buffer(256, 1);
        gone = from;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb encodeWaitForEvent:ev value:1];
        id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
        [c copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:256];
        [c endEncoding];
        [cb commit];
        ev.signaledValue = 1;
        [cb waitUntilCompleted];
    }
    for (int i = 0; gone && i < 200; i++)
        usleep(10000);
    const uint8_t freed = !gone;
    keep(&freed, 1);
    keep(to.contents, 256);
    printf("     %s: the recorded copy's source is %s\n", dev.name.UTF8String,
           freed ? "free" : "still there");
}

/* Four samples per pixel, as WebGL draws: stored by one pass, copied, loaded by the next one and resolved */
static id<MTLTexture> samples(MTLPixelFormat f) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:64 height:64 mipmapped:NO];
    d.textureType = MTLTextureType2DMultisample;
    d.sampleCount = 4;
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    need(t, @"texture with four samples", nil);
    return t;
}
static void four_samples(void) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"flat_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    d.rasterSampleCount = 4;
    NSError *e = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    MTLDepthStencilDescriptor *zd = [MTLDepthStencilDescriptor new];
    zd.depthCompareFunction = MTLCompareFunctionLess;
    zd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> nearest = [dev newDepthStencilStateWithDescriptor:zd];
    id<MTLTexture> first = samples(MTLPixelFormatBGRA8Unorm), second = samples(MTLPixelFormatBGRA8Unorm),
                   z = samples(MTLPixelFormatDepth32Float_Stencil8);
    id<MTLTexture> to[2];
    for (int i = 0; i < 2; i++)
        to[i] = texture(MTLPixelFormatBGRA8Unorm, 64, 64, false, MTLStorageModeShared);
    if (!need(p, @"pipeline with four samples", e) || problem) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int i = 0; i < 2; i++) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = i ? second : first;
        rp.colorAttachments[0].resolveTexture = to[i];
        rp.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1);
        rp.depthAttachment.texture = rp.stencilAttachment.texture = z;
        rp.depthAttachment.loadAction = rp.stencilAttachment.loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        rp.depthAttachment.storeAction = rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = 1;
        id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:rp];
        const float where[4] = {i ? -1 : 1, 1, i ? 0.5f : 0.25f, 0}, tint[4] = {i, 1, 1 - i, 1};
        [r setRenderPipelineState:p];
        [r setDepthStencilState:nearest];
        [r setVertexBytes:where length:16 atIndex:0];
        [r setFragmentBytes:tint length:16 atIndex:0];
        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r endEncoding];
        if (i) break;
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:first
                 sourceSlice:0
                 sourceLevel:0
                sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(64, 64, 1)
                   toTexture:second
            destinationSlice:0
            destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    run(cb);
    keep_texture(to[0], 0);
    keep_texture(to[1], 0);
}

/* Depth and stencil of four samples resolved: depth alone of 32 and 16 bits, and both planes of one texture; the second with the
 * store actions set late */
static void resolved_depth(void) {
    id<MTLComputePipelineState> reads =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"read_depth"] error:NULL];
    if (!need(reads, @"pipeline that reads depth", nil)) return;
    static const MTLPixelFormat depths[] = {MTLPixelFormatDepth32Float, MTLPixelFormatDepth16Unorm,
                                            MTLPixelFormatDepth32Float_Stencil8};
    for (int i = 0; i < 3 && !problem; i++) {
        const MTLPixelFormat f = depths[i];
        const bool both = i == 2;
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
        d.depthAttachmentPixelFormat = f;
        if (both) d.stencilAttachmentPixelFormat = f;
        d.rasterSampleCount = 4;
        NSError *e = nil;
        id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        MTLDepthStencilDescriptor *zd = [MTLDepthStencilDescriptor new];
        zd.depthCompareFunction = MTLCompareFunctionLess;
        zd.depthWriteEnabled = YES;
        zd.frontFaceStencil.depthStencilPassOperation = zd.backFaceStencil.depthStencilPassOperation =
            MTLStencilOperationIncrementClamp;
        id<MTLDepthStencilState> s = [dev newDepthStencilStateWithDescriptor:zd];
        id<MTLTexture> z = samples(f), to = texture(f, 64, 64, false, MTLStorageModePrivate);
        id<MTLBuffer> planes[2] = {buffer(64 * 64 * 4, 0), buffer(64 * 64, 0)};
        if (!need(p, @"depth pipeline with four samples", e) || problem) return;
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.depthAttachment.texture = z;
        r.depthAttachment.resolveTexture = to;
        r.depthAttachment.loadAction = MTLLoadActionClear;
        r.depthAttachment.storeAction = both ? MTLStoreActionUnknown : MTLStoreActionMultisampleResolve;
        if (both) {
            r.stencilAttachment.texture = z;
            r.stencilAttachment.resolveTexture = to;
            r.stencilAttachment.clearStencil = 7;
            r.stencilAttachment.loadAction = MTLLoadActionClear;
            r.stencilAttachment.storeAction = MTLStoreActionUnknown;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
        [c setRenderPipelineState:p];
        [c setDepthStencilState:s];
        for (int i = 0; i < 2; i++) {
            [c setVertexBytes:(float[]){i ? -1 : 1, 1, i ? 0.5f : 0.25f, 0} length:16 atIndex:0];
            [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        if (both) { /* not stored as well: this Mac (M4 Max) then resolves the depth to a quarter of the texture */
            [c setDepthStoreAction:MTLStoreActionMultisampleResolve];
            [c setStencilStoreAction:MTLStoreActionMultisampleResolve];
        }
        [c endEncoding];
        id<MTLComputeCommandEncoder> k = [cb computeCommandEncoder];
        [k setComputePipelineState:reads];
        [k setTexture:to atIndex:0];
        [k setBuffer:planes[0] offset:0 atIndex:0];
        [k dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [k endEncoding];
        if (both) {
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:to sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(64, 64, 1) toBuffer:planes[1] destinationOffset:0
              destinationBytesPerRow:64 destinationBytesPerImage:4096 options:MTLBlitOptionStencilFromDepthStencil];
            [b endEncoding];
        }
        run(cb);
        keep(planes[0].contents, 64 * 64 * 4);
        keep(planes[1].contents, 64 * 64);
    }
}

/* Layers of an array, with depth and stencil in two textures: cleared and drawn by one pass, loaded by the next */
static void layered_two_textures(void) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"layered_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"flat_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
    d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    NSError *e = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    MTLDepthStencilDescriptor *zd = [MTLDepthStencilDescriptor new];
    zd.depthCompareFunction = MTLCompareFunctionLess;
    zd.depthWriteEnabled = YES;
    zd.frontFaceStencil.depthStencilPassOperation = zd.backFaceStencil.depthStencilPassOperation =
        MTLStencilOperationIncrementClamp;
    id<MTLDepthStencilState> nearest = [dev newDepthStencilStateWithDescriptor:zd];
    id<MTLTexture> t[3];
    static const MTLPixelFormat formats[3] = {MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float,
                                              MTLPixelFormatStencil8};
    for (int i = 0; i < 3; i++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[i]
                                                                                      width:64
                                                                                     height:64
                                                                                  mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = 3;
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = i ? MTLStorageModePrivate : MTLStorageModeShared;
        t[i] = [dev newTextureWithDescriptor:td];
        need(t[i], @"array texture", nil);
    }
    if (!need(p, @"layered pipeline", e) || problem) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int pass = 0; pass < 2; pass++) {
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.renderTargetArrayLength = 3;
        r.colorAttachments[0].texture = t[0];
        r.depthAttachment.texture = t[1];
        r.stencilAttachment.texture = t[2];
        r.colorAttachments[0].loadAction = r.depthAttachment.loadAction = r.stencilAttachment.loadAction =
            pass ? MTLLoadActionLoad : MTLLoadActionClear;
        r.colorAttachments[0].storeAction = r.depthAttachment.storeAction = r.stencilAttachment.storeAction =
            MTLStoreActionStore;
        r.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1);
        r.depthAttachment.clearDepth = 0.47;
        r.stencilAttachment.clearStencil = 7;
        id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
        const float tint[4] = {pass, 1, 1 - pass, 1};
        [c setRenderPipelineState:p];
        [c setDepthStencilState:nearest];
        [c setFragmentBytes:tint length:16 atIndex:0];
        [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3];
        [c endEncoding];
    }
    id<MTLBuffer> stencil = [dev newBufferWithLength:3 * 64 * 64 options:0];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    for (int k = 0; k < 3; k++)
        [b copyFromTexture:t[2]
                         sourceSlice:k
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(64, 64, 1)
                            toBuffer:stencil
                   destinationOffset:k * 64 * 64
              destinationBytesPerRow:64
            destinationBytesPerImage:0];
    [b endEncoding];
    run(cb);
    for (int k = 0; k < 3; k++) {
        NSMutableData *px = [NSMutableData dataWithLength:64 * 64 * 4];
        [t[0] getBytes:px.mutableBytes
              bytesPerRow:256
            bytesPerImage:0
               fromRegion:MTLRegionMake2D(0, 0, 64, 64)
              mipmapLevel:0
                    slice:k];
        [left appendData:px];
    }
    keep(stencil.contents, stencil.length);
}

/* Without a GPU: memory works, a copy and a pipeline are refused with a reason */
static void without(void) {
    const bool mac = [[(id)dev vendorName] hasPrefix:@"Apple"];
    id<MTLBuffer> a = buffer(4096, 5), b = buffer(4096, 0);
    id<MTLTexture> t = checkers(false);
    if (problem) return;
    keep(a.contents, 4096);
    keep_texture(t, 0);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
    [c copyFromBuffer:a sourceOffset:16 toBuffer:b destinationOffset:0 size:4000];
    [c endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!mac && (cb.status != MTLCommandBufferStatusError || !cb.error)) problem = @"a copy, or no error";
    /* WindowServer gets a pipeline that does not run: it does not start without */
    if (![dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"saxpy"] error:NULL])
        problem = @"no pipeline";
}

static const struct {
    const char *name;
    void (*run)(void);
    int apart; /* how far a byte may be off: the rounding of colours */
} tests[] = {{"compute", compute, 0},
             {"turned_bits", turned_bits, 0},
             {"bc_formats", bc_formats, 0},
             {"bc_srgb", bc_srgb, 1}, /* 1/255: the curve is rounded by each GPU in its own way */
             {"eight_targets", eight_targets, 0},
             {"bc_shapes", bc_shapes, 0},
             {"bc_copies", bc_copies, 0},
             {"resolved_depth", resolved_depth, 0},
             {"listed_draws", listed_draws, 0},
             {"listed_dispatches", listed_dispatches, 0},
             {"kernel_arguments", kernel_arguments, 0},
             {"chosen_kernels", chosen_kernels, 1},
             {"chosen_draws", chosen_draws, 1},
             {"chosen_samplers", chosen_samplers, 1},
             {"blits_between_passes", blits_between_passes, 1},
             {"signals_between_passes", signals_between_passes, 1},
             {"constants_copied_by_the_gpu", constants_copied_by_the_gpu, 1},
             {"waits_in_flight", waits_in_flight, 1},
             {"catches_up", catches_up, 1},
             {"arguments_from_the_gpu", arguments_from_the_gpu, 1},
             {"arguments_meanwhile", arguments_meanwhile, 1},
             {"address_in_flight", address_in_flight, 1},
             {"packed_pairs", packed_pairs, 0},
             {"whole_kernels", whole_kernels, 1},
             {"whole_draws", whole_draws, 1},
             {"described_arguments", described_arguments, 0},
             {"filled_draws", filled_draws, 0},
             {"filled_dispatches", filled_dispatches, 0},
             {"simd_lanes", simd_lanes, 0},
             {"simd_sums", simd_sums, 0},
             {"heap", heap, 0},
             {"blits", blits, 0},
             {"mipmaps", mipmaps, 1},
             {"depth_stencil_copies", depth_stencil_copies, 0},
             {"texture_kernel", texture_kernel, 1},
             {"render", render, 1},
             {"render_stencil", render_stencil, 1},
             {"ahead", ahead, 4}, /* 60 pictures over each other */
             {"side_by_side", side_by_side, 4},
             {"surface", surface, 1},
             {"two_planes", two_planes, 2},
             {"seeds", seeds, 0},
             {"archive_miss", archive_miss, 0},
             {"recorded", recorded, 0},
             {"four_samples", four_samples, 1},
             {"layered_two_textures", layered_two_textures, 1},
             {"tessellated_triangles", tessellated_triangles, 2},
             {"tessellated_quads", tessellated_quads, 2},
             {"tessellated_fractions", tessellated_fractions, 2},
             {"tessellated_limits", tessellated_limits, 2},
             {"tessellated_order", tessellated_order, 2},
             {"tessellated_powers", tessellated_powers, 2},
             {"tessellated_more", tessellated_more, 2},
             {"tessellation_reflection", tessellation_reflection, 0},
             {"tessellation_refused", tessellation_refused, 0},
             {"without", without, 0}};

static NSData *result(id<MTLDevice> d, NSString *source, unsigned i) {
    left = [NSMutableData data];
    problem = nil;
    dev = d;
    NSError *e = nil;
    lib = [dev newLibraryWithSource:source options:nil error:&e];
    queue = [dev newCommandQueue];
    if (need(lib, @"library", e) && need(queue, @"queue", nil)) @autoreleasepool {
            tests[i].run();
        }
    return left;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) return 2;
        NSString *source = [NSString stringWithContentsOfFile:@(argv[1])
                                                     encoding:NSUTF8StringEncoding
                                                        error:NULL];
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice();
        const char *bundle = getenv("MALUM_TEST_BUNDLE");
        if (bundle && ![[NSBundle bundleWithPath:@(bundle)] load])
            return printf("%s does not load\n", bundle), 1;
        const bool compare = !getenv("MALUM_TEST_RUNS_ONLY");
        Class device = NSClassFromString(@"MalumV3DMTLDevice");
        if (argc > 2 && !strcmp(argv[2], "without")) {
            /* an application draws on the CPU itself when it gets no device; WindowServer needs one */
            if ([[device alloc] initWithAcceleratorPort:PORT]) {
                printf("FAIL an application gets a device without a GPU\n");
                return 1;
            }
            setprogname("WindowServer");
        }
        id<MTLDevice> plugin = [[device alloc] initWithAcceleratorPort:PORT];
        if (!mac || !plugin) return printf("no device: %d %d\n", !!mac, !!plugin), 1;
        printf("%s and %s\n", mac.name.UTF8String, plugin.name.UTF8String);
        unsigned bad = 0;
        for (unsigned i = 0; i < sizeof tests / sizeof *tests; i++) {
            bool wanted = argc == 2 && tests[i].run != without;
            for (int a = 2; a < argc; a++)
                wanted |= !strcmp(argv[a], tests[i].name);
            if (!wanted) continue;
            NSData *want = result(mac, source, i);
            if (problem) return printf("%s on this Mac: %s\n", tests[i].name, problem.UTF8String), 1;
            NSData *got = result(plugin, source, i);
            const uint8_t *a = want.bytes, *b = got.bytes;
            size_t off = 0, first = 0;
            for (size_t k = 0; want.length == got.length && k < want.length; k++)
                if (compare && abs(a[k] - b[k]) > tests[i].apart && !off++) first = k;
            const bool ok = !problem && want.length && want.length == got.length && !off;
            printf("%s %s", ok ? "ok  " : "FAIL", tests[i].name);
            if (problem) printf(": %s", problem.UTF8String);
            if (off)
                printf(": %zu of %zu bytes differ, the first at %zu: %02x, not %02x", off, want.length, first,
                       b[first], a[first]);
            printf("\n");
            bad += !ok;
        }
        printf("%u failed", bad);
        if (refused_requests) printf("; %u requests refused by the display service", refused_requests());
        printf("\n");
        fflush(stdout);
        _exit(bad != 0); /* the plug-in's device is not made to be torn down */
    }
}

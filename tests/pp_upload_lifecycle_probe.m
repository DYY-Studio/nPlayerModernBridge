/* Real Metal probe for [R3] high-bit software upload, [R4]/[R10B] startup
 * recovery + zero-race snapshot hot-recompile, and [R5] deadlock-free purge. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static void *probe_base;
static void *probe_caller;
static int probe_dladdr(const void *address, Dl_info *info)
{
    (void)address;
    info->dli_fbase = probe_base;
    return 1;
}
#define dladdr probe_dladdr
#define __builtin_return_address(level) probe_caller
#include "../bridge/npa_renderer_pp_hdr_bridge.c"
#undef dladdr
#undef __builtin_return_address

@interface LifecycleView : NSObject {
@public
    CAMetalLayer *layer;
}
- (id)metalLayer;
@end
@implementation LifecycleView
- (id)metalLayer { return layer; }
@end

@interface LifecycleDisplayLink : NSObject {
@public
    int perform_calls;
}
- (void)performOnSize;
@end
@implementation LifecycleDisplayLink
- (void)performOnSize { perform_calls++; }
@end

typedef struct {
    void (**vtable)(void *);
    pthread_mutex_t mutex;
} ProbeMutex;

static void pm_noop(void *p) { (void)p; }
static void pm_lock(void *p) { pthread_mutex_lock(&((ProbeMutex *)p)->mutex); }
static void pm_unlock(void *p) { pthread_mutex_unlock(&((ProbeMutex *)p)->mutex); }
static void (*pm_vtable[11])(void *) = {
    [0] = pm_noop, [1] = pm_noop, [7] = pm_lock, [10] = pm_unlock
};

typedef struct {
    void (**vtable)(void *);
    uint8_t pad08[0x10];
    int32_t w;
    int32_t h;
    uint8_t pad20[0x0c];
    int32_t pix_fmt;
    uint8_t pad30[0x10];
    void *av_frame;
    NPAFramePlanes planes;
    int locked;
    int unlocked;
} ProbeFrame;

static void *pf_lock(void *f)
{
    ProbeFrame *pf = f;
    pf->locked++;
    return &pf->planes;
}
static void pf_unlock(void *f)
{
    ProbeFrame *pf = f;
    pf->unlocked++;
}
static void *pf_vtable[25] = {
    [23] = (void *)pf_lock,
    [24] = (void *)pf_unlock,
};

static int g_shader_calls;
static int g_last_shader_mode;
static int g_last_draw_pixfmt;
static id<MTLLibrary> g_last_draw_lib;
static id<MTLRenderPipelineState> g_last_draw_pipe;
static id<MTLTexture> g_readback_target;
static int g_draw_count;

static id probe_orig_shader_source(void *renderer, int mode, int flag)
{
    (void)flag;
    g_shader_calls++;
    g_last_shader_mode = mode;
    int transfer = *(int32_t *)((char *)renderer + NPA_RENDERER_TRANSFER);
    int biplanar = (mode == 23 || *(int32_t *)((char *)renderer + NPA_RENDERER_PIXEL_FORMAT) == 172);
    const char *tex_decl = biplanar
        ? "texture2d<float> textureY [[texture(0)]], texture2d<float> textureCbCr [[texture(1)]],"
        : "texture2d<float> textureY [[texture(0)]], texture2d<float> textureCb [[texture(1)]], texture2d<float> textureCr [[texture(2)]],";
    const char *sample = biplanar
        ? "float3 ycbcr1 = float3(textureY.sample(s, texcoord).r, textureCbCr.sample(s, texcoord).rg);\n"
        : "float3 ycbcr1 = float3(textureY.sample(s, texcoord).r, textureCb.sample(s, texcoord).r, textureCr.sample(s, texcoord).r);\n";
    NSMutableString *src = [NSMutableString stringWithFormat:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct Vertex { packed_float2 position; packed_float2 texcoord; };\n"
         "struct Varyings { float4 position [[position]]; float2 texcoord; };\n"
         "struct ColorConversion { float3x3 matrix; float3 offset; };\n"
         "vertex Varyings vertexPassthrough(const device Vertex *v [[buffer(0)]], uint i [[vertex_id]]) {\n"
         "  Varyings o; o.position = float4(float2(v[i].position), 0.0, 1.0); o.texcoord = v[i].texcoord; return o;\n}\n"
         "fragment half4 fragmentShader(Varyings in [[stage_in]],\n  %s\n"
         "  constant float3 &colorControl [[buffer(1)]]) {\n"
         "  constexpr sampler s(address::clamp_to_edge, filter::linear);\n"
         "  float2 texcoord = in.texcoord;\n  %s"
         "  ColorConversion colorConversion = { float3x3(1.0f), float3(0.0f) };\n"
         "  float3 rgb1 = colorConversion.matrix * ycbcr1;\n",
        tex_decl, sample];
    if (transfer == NPA_TRANSFER_PQ) {
        [src appendString:
            @"  const float trc_nom_peak = 100.0;\n"
             "  rgb1 *= float3(1.0/trc_nom_peak);\n"
             "  const float3 lessthanequal = float3(0.0);\n"
             "  rgb1 = mix(rgb1, rgb1, lessthanequal);\n"];
    }
    [src appendString:@"  return half4(half3(rgb1), 1.0);\n}\n"];
    return src;
}

static void probe_orig_draw(void *renderer)
{
    g_draw_count++;
    g_last_draw_pixfmt = *(int32_t *)((char *)renderer + NPA_RENDERER_PIXEL_FORMAT);
    g_last_draw_lib = *(id *)((char *)renderer + NPA_RENDERER_LIBRARY);
    g_last_draw_pipe = *(id *)((char *)renderer + NPA_RENDERER_PIPELINE);
    if (!g_readback_target || !g_last_draw_pipe) {
        return;
    }
    id<MTLCommandQueue> queue = *(id *)((char *)renderer + NPA_RENDERER_QUEUE);
    id<MTLBuffer> vb = *(id *)((char *)renderer + NPA_RENDERER_VERTEX_BUFFER);
    id<MTLBuffer> ctrl = *(id *)((char *)renderer + NPA_RENDERER_COLOR_CONTROL);
    if (!queue || !vb || !ctrl) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = g_readback_target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:g_last_draw_pipe];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setFragmentBuffer:ctrl offset:0 atIndex:1];
    [enc setFragmentTexture:*(id *)((char *)renderer + NPA_RENDERER_TEXTURE_Y) atIndex:0];
    if (g_last_draw_pixfmt == 172 || g_last_draw_pixfmt == 23) {
        [enc setFragmentTexture:*(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CBCR) atIndex:1];
    } else {
        [enc setFragmentTexture:*(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CB) atIndex:1];
        [enc setFragmentTexture:*(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CR) atIndex:2];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error);
}

static void bind_shader_caller(void)
{
    probe_base = (void *)((uintptr_t)probe_orig_shader_source - renderer_bindings[0].original);
    probe_caller = (void *)((uintptr_t)probe_base + renderer_bindings[0].caller);
}

static void bind_draw_caller(void)
{
    probe_base = (void *)((uintptr_t)probe_orig_draw - renderer_bindings[1].original);
    probe_caller = (void *)((uintptr_t)probe_base + renderer_bindings[1].caller);
}

/* Note: in this single-host test image, orig_shader and orig_draw must sit at
 * their manifest relative offsets if draw resolves shader via bindings. Use a
 * tiny trampoline check by verifying bindings directly or matching caller. */
static void test_upload_formats_and_clamping(id<MTLDevice> device)
{
    union { void *align; uint8_t bytes[0x280]; } r = {0};
    ProbeMutex mtx = { .vtable = pm_vtable };
    pthread_mutex_init(&mtx.mutex, NULL);
    *(void **)(r.bytes + NPA_RENDERER_MUTEX) = &mtx;
    *(uint8_t *)(r.bytes + NPA_RENDERER_NEEDS_TEX_ALLOC) = 1;

    /* 1. Device == nil must preserve +0x1C8 and balance lock/unlockPlanes. */
    uint16_t y10[32 * 16], u10[16 * 8], v10[16 * 8];
    for (int i = 0; i < 32 * 16; i++) y10[i] = 512;
    for (int i = 0; i < 16 * 8; i++) { u10[i] = 256; v10[i] = 768; }
    uint8_t avf[0x218] = {0};
    *(int32_t *)(avf + NPA_AVFRAME_W) = 32;
    *(int32_t *)(avf + NPA_AVFRAME_H) = 16;
    *(int32_t *)(avf + NPA_AVFRAME_COLOR_RANGE) = 1; /* MPEG video range */
    ProbeFrame f = {0};
    f.vtable = (void (**)(void *))pf_vtable;
    f.w = 32; f.h = 32; /* Deliberately oversized vs AVFrame height 16 ([R2]) */
    f.pix_fmt = 64; /* YUV420P10LE */
    f.av_frame = avf;
    f.planes.data[0] = (uint8_t *)y10; f.planes.linesize[0] = 32 * 2;
    f.planes.data[1] = (uint8_t *)u10; f.planes.linesize[1] = 16 * 2;
    f.planes.data[2] = (uint8_t *)v10; f.planes.linesize[2] = 16 * 2;

    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    assert(f.locked == 1 && f.unlocked == 1);
    assert(*(uint8_t *)(r.bytes + NPA_RENDERER_NEEDS_TEX_ALLOC) == 1);

    /* 2. YUV420P10LE Video-Range + [R2] height clamp (32 -> 16). */
    *(id *)(r.bytes + NPA_RENDERER_DEVICE) = device;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    assert(f.locked == 2 && f.unlocked == 2);
    assert(*(uint8_t *)(r.bytes + NPA_RENDERER_NEEDS_TEX_ALLOC) == 0);
    assert(*(int32_t *)(r.bytes + NPA_RENDERER_VIDEO_W) == 32);
    assert(*(int32_t *)(r.bytes + NPA_RENDERER_VIDEO_H) == 16);
    assert(*(int32_t *)(r.bytes + NPA_RENDERER_TARGET_H) == 16);
    assert(*(uint8_t *)(r.bytes + NPA_RENDERER_NEEDS_GEOM_REBUILD) == 1);
    id<MTLTexture> ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    id<MTLTexture> tu = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CB);
    id<MTLTexture> tv = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR);
    assert(*(id *)(r.bytes + NPA_RENDERER_TEXTURE_CBCR) == nil);
    assert(ty.pixelFormat == MTLPixelFormatR16Unorm && ty.width == 32 && ty.height == 16);
    assert(tu.pixelFormat == MTLPixelFormatR16Unorm && tu.width == 16 && tu.height == 8);
    uint16_t sample = 0;
    [ty getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (512 << 6));
    [tu getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (256 << 6));
    [tv getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (768 << 6));

    /* 3. YUV420P10LE Full-Range -> [4096..60160] / [4096..61440], neutral 512 -> 32768. */
    y10[0] = 0; y10[1] = 1023;
    u10[0] = 0; u10[1] = 512; u10[2] = 1023;
    *(int32_t *)(avf + NPA_AVFRAME_COLOR_RANGE) = NPA_AVCOL_RANGE_JPEG;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    uint16_t row_y[2], row_u[3];
    [ty getBytes:row_y bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
    [tu getBytes:row_u bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    assert(row_y[0] == 4096 && row_y[1] == 60160);
    assert(row_u[0] == 4096 && row_u[1] == 32768 && row_u[2] == 61440);

    /* 4. YUV444P10LE (70) -> full-resolution 3 planes R16Unorm. */
    uint16_t u444[32 * 16], v444[32 * 16];
    for (int i = 0; i < 32 * 16; i++) { y10[i] = 640; u444[i] = 512; v444[i] = 300; }
    *(int32_t *)(avf + NPA_AVFRAME_COLOR_RANGE) = 1;
    f.pix_fmt = 70; f.h = 16;
    f.planes.data[1] = (uint8_t *)u444; f.planes.linesize[1] = 32 * 2;
    f.planes.data[2] = (uint8_t *)v444; f.planes.linesize[2] = 32 * 2;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    tu = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CB);
    assert(tu.width == 32 && tu.height == 16 && tu.pixelFormat == MTLPixelFormatR16Unorm);
    [tu getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (512 << 6));

    /* 5. P010LE (161) Video-Range (zero-copy), negative stride, and Full-Range. */
    uint16_t p010_y[32 * 16], p010_uv[16 * 8 * 2];
    for (int row = 0; row < 16; row++)
        for (int x = 0; x < 32; x++)
            p010_y[row * 32 + x] = (uint16_t)((100 + row * 10) << 6);
    for (int i = 0; i < 16 * 8; i++) { p010_uv[i * 2] = (uint16_t)(400 << 6); p010_uv[i * 2 + 1] = (uint16_t)(600 << 6); }
    f.pix_fmt = 161;
    f.planes.data[0] = (uint8_t *)p010_y; f.planes.linesize[0] = 32 * 2;
    f.planes.data[1] = (uint8_t *)p010_uv; f.planes.linesize[1] = 16 * 4;
    f.planes.data[2] = NULL; f.planes.linesize[2] = 0;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    assert(*(id *)(r.bytes + NPA_RENDERER_TEXTURE_CB) == nil);
    assert(*(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR) == nil);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    id<MTLTexture> tc = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CBCR);
    assert(ty.pixelFormat == MTLPixelFormatR16Unorm);
    assert(tc.pixelFormat == MTLPixelFormatRG16Unorm && tc.width == 16 && tc.height == 8);
    [ty getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (100 << 6));
    uint16_t uv_sample[2] = {0};
    [tc getBytes:uv_sample bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(uv_sample[0] == (400 << 6) && uv_sample[1] == (600 << 6));

    /* Negative stride flips rows cleanly without crashing. */
    f.planes.data[0] = (uint8_t *)(p010_y + 15 * 32);
    f.planes.linesize[0] = -(32 * 2);
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    [ty getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (250 << 6));

    /* P010LE Full-Range */
    p010_y[0] = 0; p010_y[1] = (uint16_t)(1023 << 6);
    f.planes.data[0] = (uint8_t *)p010_y; f.planes.linesize[0] = 32 * 2;
    *(int32_t *)(avf + NPA_AVFRAME_COLOR_RANGE) = NPA_AVCOL_RANGE_JPEG;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    [ty getBytes:row_y bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
    assert(row_y[0] == 4096 && row_y[1] == 60160);

    /* 6. NV20LE (104, low 10 bits << 6). */
    uint16_t nv20_y[32 * 16], nv20_uv[16 * 16 * 2];
    for (int i = 0; i < 32 * 16; i++) nv20_y[i] = 512;
    for (int i = 0; i < 16 * 16; i++) { nv20_uv[i * 2] = 512; nv20_uv[i * 2 + 1] = 256; }
    *(int32_t *)(avf + NPA_AVFRAME_COLOR_RANGE) = 1;
    f.pix_fmt = 104;
    f.planes.data[0] = (uint8_t *)nv20_y; f.planes.linesize[0] = 32 * 2;
    f.planes.data[1] = (uint8_t *)nv20_uv; f.planes.linesize[1] = 16 * 4;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    tc = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CBCR);
    assert(tc.width == 16 && tc.height == 16);
    [ty getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == (512 << 6));
    [tc getBytes:uv_sample bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(uv_sample[0] == (512 << 6) && uv_sample[1] == (256 << 6));

    /* 7. GRAY8 (8) -> R8Unorm Y + 1x1 0x8000 neutral Cb/Cr. */
    uint8_t g8[32 * 16];
    memset(g8, 128, sizeof(g8));
    f.pix_fmt = 8;
    f.planes.data[0] = g8; f.planes.linesize[0] = 32;
    f.planes.data[1] = NULL; f.planes.linesize[1] = 0;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    tu = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CB);
    tv = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR);
    assert(ty.pixelFormat == MTLPixelFormatR8Unorm);
    assert(tu.width == 1 && tu.height == 1 && tu.pixelFormat == MTLPixelFormatR16Unorm);
    [tu getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == 0x8000);
    [tv getBytes:&sample bytesPerRow:2 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(sample == 0x8000);

    /* 8. RGB24 (2) -> BT.709 planar16 (black, white, red). */
    uint8_t rgb[32 * 16 * 3] = {0};
    rgb[0] = 0; rgb[1] = 0; rgb[2] = 0;
    rgb[3] = 255; rgb[4] = 255; rgb[5] = 255;
    rgb[6] = 255; rgb[7] = 0; rgb[8] = 0;
    f.pix_fmt = 2;
    f.planes.data[0] = rgb; f.planes.linesize[0] = 32 * 3;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    tu = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CB);
    tv = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR);
    uint16_t ry[3], ru[3], rv[3];
    [ty getBytes:ry bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    [tu getBytes:ru bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    [tv getBytes:rv bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    assert(ry[0] == 4096 && ru[0] == 32768 && rv[0] == 32768);
    assert(ry[1] == 60160 && ru[1] == 32768 && rv[1] == 32768);
    assert(rv[2] == 61440);

    /* 9. PAL8 (11): index 0=black, 1=white, 2=pure red in 0xAARRGGBB palette. */
    uint8_t pal_idx[32 * 16] = {0};
    uint32_t palette[256] = {0};
    palette[0] = 0xFF000000u;
    palette[1] = 0xFFFFFFFFu;
    palette[2] = 0xFFFF0000u;
    pal_idx[0] = 0; pal_idx[1] = 1; pal_idx[2] = 2;
    f.pix_fmt = 11;
    f.planes.data[0] = pal_idx; f.planes.linesize[0] = 32;
    f.planes.data[1] = (uint8_t *)palette; f.planes.linesize[1] = 1024;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    tv = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR);
    [ty getBytes:ry bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    [tv getBytes:rv bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    assert(ry[0] == 4096 && ry[1] == 60160 && rv[2] == 61440);

    /* 10. RGB565LE (37): black, white, pure red (0xF800). */
    uint16_t rgb565[32 * 16] = {0};
    rgb565[0] = 0x0000u; rgb565[1] = 0xFFFFu; rgb565[2] = 0xF800u;
    f.pix_fmt = 37;
    f.planes.data[0] = (uint8_t *)rgb565; f.planes.linesize[0] = 32 * 2;
    f.planes.data[1] = NULL; f.planes.linesize[1] = 0;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    tv = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR);
    [ty getBytes:ry bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    [tv getBytes:rv bytesPerRow:6 fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
    assert(ry[0] == 4096 && ry[1] == 60160 && rv[2] == 61440);

    /* 11. AYUV64LE (158): [A, Y, U, V] Video-Range direct 16-bit extraction. */
    uint16_t ayuv[32 * 16 * 4] = {0};
    ayuv[0] = 65535; ayuv[1] = 4096;  ayuv[2] = 32768; ayuv[3] = 32768;
    ayuv[4] = 65535; ayuv[5] = 60160; ayuv[6] = 10000; ayuv[7] = 50000;
    *(int32_t *)(avf + NPA_AVFRAME_COLOR_RANGE) = 1;
    f.pix_fmt = 158;
    f.planes.data[0] = (uint8_t *)ayuv; f.planes.linesize[0] = 32 * 8;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);
    ty = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_Y);
    tu = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CB);
    tv = *(id *)(r.bytes + NPA_RENDERER_TEXTURE_CR);
    [ty getBytes:ry bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
    [tu getBytes:ru bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
    [tv getBytes:rv bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
    assert(ry[0] == 4096 && ru[0] == 32768 && rv[0] == 32768);
    assert(ry[1] == 60160 && ru[1] == 10000 && rv[1] == 50000);

    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_Y), NULL);
    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_CBCR), NULL);
    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_CB), NULL);
    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_CR), NULL);
    puts("[R3] upload_textures (YUV420P10LE, YUV444P10LE, P010LE, NV20LE, GRAY8, RGB24, PAL8, RGB565LE, AYUV64LE, clamp, full-range) passed");
}

/* Dedicated helper for testing npa_override_compile + draw + purge directly
 * because macOS test binaries cannot place two arbitrary C functions at the
 * exact host Mach-O delta needed by both renderer_bindings[0] and [1]. */
static void test_startup_hot_recompile_and_purge(id<MTLDevice> device)
{
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSString *kScale = @NPA_PREF_SCALE_KERNEL;
    NSString *kDeband = @NPA_PREF_DEBAND;
    id oldScale = [[defaults objectForKey:kScale] retain];
    id oldDeband = [[defaults objectForKey:kDeband] retain];
    [defaults setInteger:0 forKey:kScale];
    [defaults setInteger:0 forKey:kDeband];

    npa_ensure_observers();
    npa_pipe_reset(&npa_pipe_state);
    npa_prepass_release(&npa_prepass);

    union { void *align; uint8_t bytes[0x280]; } r = {0};
    ProbeMutex mtx = { .vtable = pm_vtable };
    pthread_mutex_init(&mtx.mutex, NULL);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    const float vertices[][4] = {{-1,-1,0,1},{3,-1,2,1},{-1,3,0,-1}};
    id<MTLBuffer> vb = [device newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
    const float controls[3] = {0, 1, 1};
    id<MTLBuffer> ctrl = [device newBufferWithBytes:controls length:sizeof(controls) options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    g_readback_target = [device newTextureWithDescriptor:td];

    /* 1. Startup race: view == nil, device == nil, library == nil, pipeline == nil. */
    *(void **)(r.bytes + NPA_RENDERER_MUTEX) = &mtx;
    *(int32_t *)(r.bytes + NPA_RENDERER_PIXEL_FORMAT) = 64; /* YUV420P10LE */
    *(int32_t *)(r.bytes + NPA_RENDERER_TRANSFER) = 0;
    *(id *)(r.bytes + NPA_RENDERER_QUEUE) = queue;
    *(id *)(r.bytes + NPA_RENDERER_COLOR_CONTROL) = ctrl;
    LifecycleDisplayLink *dl = [LifecycleDisplayLink new];
    *(id *)(r.bytes + NPA_RENDERER_DISPLAY_LINK) = dl;

    bind_shader_caller();
    id s = npa_renderer_pp_hdr_shader_source(r.bytes, 64, 0);
    assert(s != nil && g_last_shader_mode == 0);
    assert(npa_pipe_state.host_shader_seen == 1);
    assert(npa_pipe_state.applied_valid == 0);

    /* Upload 10-bit YUV420P10LE frame once device becomes ready. */
    *(id *)(r.bytes + NPA_RENDERER_DEVICE) = device;
    uint16_t y10[32 * 16], u10[16 * 8], v10[16 * 8];
    for (int i = 0; i < 32 * 16; i++) y10[i] = 512;
    for (int i = 0; i < 16 * 8; i++) { u10[i] = 512; v10[i] = 512; }
    ProbeFrame f = {0};
    f.vtable = (void (**)(void *))pf_vtable;
    f.w = 32; f.h = 16; f.pix_fmt = 64;
    f.planes.data[0] = (uint8_t *)y10; f.planes.linesize[0] = 64;
    f.planes.data[1] = (uint8_t *)u10; f.planes.linesize[1] = 32;
    f.planes.data[2] = (uint8_t *)v10; f.planes.linesize[2] = 32;
    npa_renderer_pp_hdr_upload_textures(r.bytes, &f);

    /* Now view becomes ready while library/pipeline/vb remain nil! */
    LifecycleView *view = [LifecycleView new];
    view->layer = [CAMetalLayer new];
    view->layer.drawableSize = CGSizeMake(32, 16);
    *(id *)(r.bytes + NPA_RENDERER_VIEW) = view;

    /* Verify override compile produces RGBA16Float pipeline + snapshot renders non-black! */
    NPAPrefs prefs = npa_read_preferences();
    int compiled = npa_override_compile(&npa_pipe_state, r.bytes, device,
                                        probe_orig_shader_source, 0, 0, 0, 0, &prefs);
    assert(compiled == 1 && npa_pipe_state.override_library && npa_pipe_state.override_pipeline);
    id first_lib = npa_pipe_state.override_library;
    assert(*(id *)(r.bytes + NPA_RENDERER_LIBRARY) == nil);
    assert(*(id *)(r.bytes + NPA_RENDERER_PIPELINE) == nil);

    /* Populate vertex buffer, run snapshot draw directly against real Metal queue. */
    *(id *)(r.bytes + NPA_RENDERER_VERTEX_BUFFER) = vb;
    NPADrawSnapshot snap = {0};
    npa_host_mutex_call(&mtx, 0);
    npa_host_mutex_call(&mtx, 7);
    npa_snapshot_populate(r.bytes, &snap, &mtx,
                          npa_pipe_state.override_library,
                          npa_pipe_state.override_pipeline, 1, 0);
    probe_orig_draw(snap.words);
    npa_draw_snapshot_release(&snap);
    /* Real renderer +0x1C0 stays 64; snapshot got normalized to 0! */
    assert(*(int32_t *)(r.bytes + NPA_RENDERER_PIXEL_FORMAT) == 64);
    assert(g_last_draw_pixfmt == 0);
    uint16_t px[4] = {0};
    [g_readback_target getBytes:px bytesPerRow:8 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(px[0] > 0 && px[1] > 0 && px[2] > 0); /* Non-black RGBA16Float output! */

    /* 2. Hot-switch PQ transfer (0 -> 16) without calling shader_source. */
    *(int32_t *)(r.bytes + NPA_RENDERER_TRANSFER) = NPA_TRANSFER_PQ;
    compiled = npa_override_compile(&npa_pipe_state, r.bytes, device,
                                    probe_orig_shader_source, NPA_TRANSFER_PQ, 1, 0, 0, &prefs);
    assert(compiled == 1 && npa_pipe_state.override_library != first_lib);
    id pq_lib = npa_pipe_state.override_library;

    /* 3. Hot-switch NSUserDefaults (kernel=5, deband=1) via notification! */
    uint64_t gen_before = atomic_load(&npa_prefs_gen);
    [defaults setInteger:5 forKey:kScale];
    [defaults setInteger:1 forKey:kDeband];
    [NSNotificationCenter.defaultCenter postNotificationName:NSUserDefaultsDidChangeNotification object:nil];
    assert(atomic_load(&npa_prefs_gen) > gen_before);
    prefs = npa_read_preferences();
    assert(prefs.kernel == 5 && prefs.debanding == 1);
    compiled = npa_override_compile(&npa_pipe_state, r.bytes, device,
                                    probe_orig_shader_source, NPA_TRANSFER_PQ, 1, 0, 0, &prefs);
    assert(compiled == 1 && npa_pipe_state.override_library != pq_lib);

    /* Activate pre-pass on override library to allocate real Metal textures. */
    uint64_t probe_words[0x280 / sizeof(uint64_t)];
    memcpy(probe_words, r.bytes, sizeof(probe_words));
    *(id *)((char *)probe_words + NPA_RENDERER_LIBRARY) = npa_pipe_state.override_library;
    int active = npa_prepass_active_for(probe_words, r.bytes);
    assert(active == 3);
    assert(npa_prepass_run(probe_words, r.bytes) != nil);
    assert(npa_prepass.plane[0] != nil && npa_prepass.deband_plane[0] != nil);

    /* 4. [R5] Concurrent trylock deferred purge while mutex is held (no deadlock). */
    pthread_mutex_lock(&npa_prepass_mutex);
    npa_request_cache_purge(NULL);
    assert(atomic_load(&npa_purge_pending) == 2);
    assert(npa_prepass.plane[0] != nil); /* Still held until unlock drain */
    npa_drain_pending_purge_locked();
    pthread_mutex_unlock(&npa_prepass_mutex);
    assert(atomic_load(&npa_purge_pending) == 0);
    assert(npa_prepass.plane[0] == nil && npa_prepass.deband_plane[0] == nil);
    assert(npa_prepass.library == nil && npa_prepass.renderer == NULL);
    assert(npa_pipe_state.override_library == nil && npa_pipe_state.override_pipeline == nil);

    /* 5. [R5] Background notification immediately purges cache when unlocked. */
    compiled = npa_override_compile(&npa_pipe_state, r.bytes, device,
                                    probe_orig_shader_source, NPA_TRANSFER_PQ, 1, 0, 0, &prefs);
    assert(compiled == 1 && npa_pipe_state.override_library);
    memcpy(probe_words, r.bytes, sizeof(probe_words));
    *(id *)((char *)probe_words + NPA_RENDERER_LIBRARY) = npa_pipe_state.override_library;
    assert(npa_prepass_active_for(probe_words, r.bytes) == 3);
    assert(npa_prepass_run(probe_words, r.bytes) != nil);
    assert(npa_prepass.plane[0] != nil);
    [NSNotificationCenter.defaultCenter postNotificationName:@"UIApplicationDidEnterBackgroundNotification" object:nil];
    assert(npa_prepass.plane[0] == nil && npa_prepass.library == nil);
    assert(npa_pipe_state.override_library == nil && npa_pipe_state.override_pipeline == nil);

    /* 6. [R5] View sentinel dealloc purges ONLY its matching renderer cache! */
    compiled = npa_override_compile(&npa_pipe_state, r.bytes, device,
                                    probe_orig_shader_source, NPA_TRANSFER_PQ, 1, 0, 0, &prefs);
    assert(compiled == 1 && npa_pipe_state.override_library);
    memcpy(probe_words, r.bytes, sizeof(probe_words));
    *(id *)((char *)probe_words + NPA_RENDERER_LIBRARY) = npa_pipe_state.override_library;
    LifecycleView *other_view = [LifecycleView new];
    npa_attach_view_sentinel(view, r.bytes);
    npa_attach_view_sentinel(other_view, (void *)((char *)r.bytes + 0x10));
    assert(npa_prepass_active_for(probe_words, r.bytes) == 3);
    assert(npa_prepass_run(probe_words, r.bytes) != nil);
    assert(npa_prepass.plane[0] != nil);
    [other_view release]; /* Different renderer: must keep r's cache alive! */
    assert(npa_prepass.plane[0] != nil);
    [view->layer release];
    [view release]; /* Matching renderer: must immediately purge r's cache! */
    assert(npa_prepass.plane[0] == nil && npa_prepass.library == nil);
    assert(npa_pipe_state.override_library == nil && npa_pipe_state.override_pipeline == nil);

    /* 7. Startup draw with view + device ready and vb == nil sets +0x1C9 and notifies displayLink. */
    LifecycleView *view2 = [LifecycleView new];
    view2->layer = [CAMetalLayer new];
    view2->layer.drawableSize = CGSizeMake(32, 16);
    *(id *)(r.bytes + NPA_RENDERER_VIEW) = view2;
    *(id *)(r.bytes + NPA_RENDERER_VERTEX_BUFFER) = nil;
    *(uint8_t *)(r.bytes + NPA_RENDERER_NEEDS_GEOM_REBUILD) = 0;
    bind_draw_caller();
    /* Reinstall matching host library+pipeline so draw runs cleanly without calling mismatched shader offset. */
    [defaults setInteger:0 forKey:kScale];
    [defaults setInteger:0 forKey:kDeband];
    npa_pipe_reset(&npa_pipe_state);
    npa_pipe_state.renderer = r.bytes;
    id<MTLLibrary> dummy_lib = [device newLibraryWithSource:probe_orig_shader_source(r.bytes, 0, 0) options:nil error:nil];
    *(id *)(r.bytes + NPA_RENDERER_LIBRARY) = dummy_lib;
    npa_renderer_pp_hdr_draw(r.bytes);
    assert(*(uint8_t *)(r.bytes + NPA_RENDERER_NEEDS_GEOM_REBUILD) == 1);
    assert(dl->perform_calls == 1);
    assert(*(int32_t *)(r.bytes + NPA_RENDERER_PIXEL_FORMAT) == 64);

    npa_pipe_reset(&npa_pipe_state);
    npa_prepass_release(&npa_prepass);
    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_Y), NULL);
    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_CB), NULL);
    npa_replace_slot((id *)(r.bytes + NPA_RENDERER_TEXTURE_CR), NULL);
    if (oldScale) [defaults setObject:oldScale forKey:kScale]; else [defaults removeObjectForKey:kScale];
    if (oldDeband) [defaults setObject:oldDeband forKey:kDeband]; else [defaults removeObjectForKey:kDeband];
    [oldScale release]; [oldDeband release];
    [dummy_lib release];
    [view2->layer release]; [view2 release];
    [dl release]; [g_readback_target release]; [ctrl release]; [vb release]; [queue release];
    puts("[R4]/[R5]/[R10B] startup recovery, hot-recompile, deferred purge, bg notification, and sentinel dealloc passed");
}

int main(void)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { fprintf(stderr, "Metal device required\n"); return 2; }
        test_upload_formats_and_clamping(device);
        test_startup_hot_recompile_and_purge(device);
        return 0;
    }
}

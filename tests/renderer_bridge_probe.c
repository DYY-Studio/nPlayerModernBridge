/* Execute the production YUV420P8 path with controlled loader answers.
 * The original renderers are real typed functions; no fabricated code is executed. */
#include <assert.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdint.h>

static void *probe_caller;
static void *probe_base;
static int loader_ok = 1;
static int probe_dladdr(const void *address, Dl_info *info)
{
    assert(address == probe_caller);
    info->dli_fbase = probe_base;
    return loader_ok;
}
static const struct mach_header *probe_image_header(uint32_t index)
{
    (void)index;
    return NULL; /* Old dyld-index lookup must not work in this host. */
}
#define dladdr probe_dladdr
#define _dyld_get_image_header probe_image_header
#define __builtin_return_address(level) probe_caller
#include "../bridge/npa_renderer_highbit_dylib.c"
#undef dladdr
#undef _dyld_get_image_header
#undef __builtin_return_address

static NPAFFmpegVideoFrame *expected_frame;
static CVPixelBufferPoolRef expected_pool;
static int selected;
static int32_t observed_width;
static int32_t observed_height;
static CVPixelBufferRef original_standard(NPAFFmpegVideoFrame *frame, CVPixelBufferPoolRef pool)
{
    assert(frame == expected_frame && pool == expected_pool);
    observed_width = frame->width;
    observed_height = frame->height;
    selected = 1;
    return (CVPixelBufferRef)(uintptr_t)0x1234;
}
static CVPixelBufferRef original_plus(NPAFFmpegVideoFrame *frame, CVPixelBufferPoolRef pool)
{
    assert(frame == expected_frame && pool == expected_pool);
    observed_width = frame->width;
    observed_height = frame->height;
    selected = 2;
    return (CVPixelBufferRef)(uintptr_t)0x1234;
}

static void assert_highbit_paths(void)
{
    /* Standard host binding for fallback assertions. */
    probe_base = (void *)((uintptr_t)original_standard - renderer_bindings[0].original);
    probe_caller = (void *)((uintptr_t)probe_base + renderer_bindings[0].caller);

    /* [R9] source_pool carries MinimumBufferCount=5 and stale ExtendedPixelsRight=14. */
    int min_count = 5;
    int src_fmt = (int)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    int src_w = 16;
    int src_h = 16;
    int ext_right = 14;
    CFNumberRef min_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &min_count);
    CFNumberRef fmt_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &src_fmt);
    CFNumberRef w_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &src_w);
    CFNumberRef h_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &src_h);
    CFNumberRef ext_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ext_right);
    CFMutableDictionaryRef io_surface = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
    );
    CFMutableDictionaryRef src_pool_attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
    );
    CFMutableDictionaryRef src_pb_attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
    );
    assert(min_num && fmt_num && w_num && h_num && ext_num && io_surface && src_pool_attrs && src_pb_attrs);
    CFDictionarySetValue(src_pool_attrs, kCVPixelBufferPoolMinimumBufferCountKey, min_num);
    CFDictionarySetValue(src_pb_attrs, kCVPixelBufferPixelFormatTypeKey, fmt_num);
    CFDictionarySetValue(src_pb_attrs, kCVPixelBufferWidthKey, w_num);
    CFDictionarySetValue(src_pb_attrs, kCVPixelBufferHeightKey, h_num);
    CFDictionarySetValue(src_pb_attrs, kCVPixelBufferExtendedPixelsRightKey, ext_num);
    CFDictionarySetValue(src_pb_attrs, kCVPixelBufferIOSurfacePropertiesKey, io_surface);

    CVPixelBufferPoolRef source_pool = NULL;
    assert(CVPixelBufferPoolCreate(kCFAllocatorDefault, src_pool_attrs, src_pb_attrs, &source_pool) == kCVReturnSuccess);
    assert(source_pool != NULL);
    expected_pool = source_pool;

    CVPixelBufferPoolRef inherited_pool = npa_create_p010_pool(
        source_pool, 4, 2, kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    );
    assert(inherited_pool != NULL);
    CFDictionaryRef got_pool_attrs = CVPixelBufferPoolGetAttributes(inherited_pool);
    assert(got_pool_attrs != NULL);
    CFNumberRef got_min = (CFNumberRef)CFDictionaryGetValue(got_pool_attrs, kCVPixelBufferPoolMinimumBufferCountKey);
    int got_min_val = 0;
    assert(got_min && CFNumberGetValue(got_min, kCFNumberSInt32Type, &got_min_val) && got_min_val == 5);
    CFDictionaryRef got_pb_attrs = CVPixelBufferPoolGetPixelBufferAttributes(inherited_pool);
    assert(got_pb_attrs != NULL);
    assert(!CFDictionaryContainsKey(got_pb_attrs, kCVPixelBufferExtendedPixelsRightKey));
    int got_w = 0, got_h = 0, got_fmt = 0;
    CFNumberRef got_w_num = (CFNumberRef)CFDictionaryGetValue(got_pb_attrs, kCVPixelBufferWidthKey);
    CFNumberRef got_h_num = (CFNumberRef)CFDictionaryGetValue(got_pb_attrs, kCVPixelBufferHeightKey);
    CFNumberRef got_fmt_num = (CFNumberRef)CFDictionaryGetValue(got_pb_attrs, kCVPixelBufferPixelFormatTypeKey);
    assert(got_w_num && CFNumberGetValue(got_w_num, kCFNumberSInt32Type, &got_w) && got_w == 4);
    assert(got_h_num && CFNumberGetValue(got_h_num, kCFNumberSInt32Type, &got_h) && got_h == 2);
    assert(got_fmt_num && CFNumberGetValue(got_fmt_num, kCFNumberSInt32Type, &got_fmt)
        && (OSType)got_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange);
    assert(CFDictionaryContainsKey(got_pb_attrs, kCVPixelBufferIOSurfacePropertiesKey));
    CFRelease(inherited_pool);

    /* [R1] Full-range P010LE uses 'xf20' without fallback or quantization loss. */
    uint16_t p010_y[8] = {0x0000, 0x4000, 0x8000, 0xffc0, 0x0040, 0x2000, 0xc000, 0xeb00};
    uint16_t p010_uv[4] = {0x0000, 0xffc0, 0x8000, 0x4000};
    AVFrame av_frame = {0};
    av_frame.width = 4;
    av_frame.height = 2;
    av_frame.color_range = AVCOL_RANGE_JPEG;
    av_frame.data[0] = (uint8_t *)p010_y;
    av_frame.data[1] = (uint8_t *)p010_uv;
    av_frame.linesize[0] = 8;
    av_frame.linesize[1] = 8;

    NPAFFmpegVideoFrame frame = {0};
    frame.width = 4;
    frame.height = 2;
    frame.pixel_format = AV_PIX_FMT_P010LE;
    frame.av_frame = &av_frame;
    expected_frame = &frame;
    selected = 0;

    CVPixelBufferRef xf20_pb = npa_renderer_create_pixel_buffer(&frame, source_pool);
    assert(xf20_pb != NULL && selected == 0);
    assert(CVPixelBufferGetPixelFormatType(xf20_pb) == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange);
    assert(CVPixelBufferLockBaseAddress(xf20_pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const uint8_t *dy = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(xf20_pb, 0);
    const uint8_t *duv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(xf20_pb, 1);
    size_t dy_stride = CVPixelBufferGetBytesPerRowOfPlane(xf20_pb, 0);
    assert(memcmp(dy, p010_y, 8) == 0);
    assert(memcmp(dy + dy_stride, p010_y + 4, 8) == 0);
    assert(memcmp(duv, p010_uv, 8) == 0);
    CVPixelBufferUnlockBaseAddress(xf20_pb, kCVPixelBufferLock_ReadOnly);
    CFRelease(xf20_pb);

    /* [R1] All 6 supported pixel formats allocate distinct pools cleanly. */
    uint16_t planar_y[8] = {0};
    uint16_t planar_u[8] = {0};
    uint16_t planar_v[8] = {0};
    const struct {
        int av_fmt;
        enum AVColorRange range;
        OSType cv_fmt;
    } formats[] = {
        {AV_PIX_FMT_P010LE, AVCOL_RANGE_MPEG, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange},
        {AV_PIX_FMT_P010LE, AVCOL_RANGE_JPEG, kCVPixelFormatType_420YpCbCr10BiPlanarFullRange},
        {AV_PIX_FMT_YUV422P10LE, AVCOL_RANGE_MPEG, kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange},
        {AV_PIX_FMT_YUV444P10LE, AVCOL_RANGE_MPEG, kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange},
        {AV_PIX_FMT_YUV420P12LE, AVCOL_RANGE_MPEG, kCVPixelFormatType_422YpCbCr16BiPlanarVideoRange},
        {AV_PIX_FMT_YUV444P16LE, AVCOL_RANGE_MPEG, kCVPixelFormatType_444YpCbCr16BiPlanarVideoRange},
    };
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        av_frame.color_range = formats[i].range;
        av_frame.data[0] = formats[i].av_fmt == AV_PIX_FMT_P010LE ? (uint8_t *)p010_y : (uint8_t *)planar_y;
        av_frame.data[1] = formats[i].av_fmt == AV_PIX_FMT_P010LE ? (uint8_t *)p010_uv : (uint8_t *)planar_u;
        av_frame.data[2] = formats[i].av_fmt == AV_PIX_FMT_P010LE ? NULL : (uint8_t *)planar_v;
        av_frame.linesize[0] = 8;
        av_frame.linesize[1] = 8;
        av_frame.linesize[2] = 8;
        frame.pixel_format = formats[i].av_fmt;
        frame.width = 4;
        frame.height = 2;
        selected = 0;
        CVPixelBufferRef pb = npa_renderer_create_pixel_buffer(&frame, source_pool);
        assert(pb != NULL && selected == 0);
        assert(CVPixelBufferGetPixelFormatType(pb) == formats[i].cv_fmt);
        CFRelease(pb);
    }

    /* [R2] Oversized wrapper frame dimensions clamp safely to AVFrame size. */
    av_frame.color_range = AVCOL_RANGE_JPEG;
    av_frame.data[0] = (uint8_t *)p010_y;
    av_frame.data[1] = (uint8_t *)p010_uv;
    av_frame.data[2] = NULL;
    av_frame.linesize[0] = 8;
    av_frame.linesize[1] = 8;
    frame.pixel_format = AV_PIX_FMT_P010LE;
    frame.width = 8;
    frame.height = 6;
    selected = 0;
    CVPixelBufferRef clamped_pb = npa_renderer_create_pixel_buffer(&frame, source_pool);
    assert(clamped_pb != NULL && selected == 0);
    assert(CVPixelBufferGetWidth(clamped_pb) == 4 && CVPixelBufferGetHeight(clamped_pb) == 2);
    CFRelease(clamped_pb);

    /* [R1]+[R2] Recoverable copy failure falls back to original with clamped dimensions. */
    av_frame.linesize[0] = 2;
    selected = 0;
    observed_width = 0;
    observed_height = 0;
    assert(npa_renderer_create_pixel_buffer(&frame, source_pool) == (CVPixelBufferRef)(uintptr_t)0x1234);
    assert(selected == 1 && observed_width == 4 && observed_height == 2);
    assert(frame.width == 8 && frame.height == 6);

    CFRelease(source_pool);
    CFRelease(src_pb_attrs);
    CFRelease(src_pool_attrs);
    CFRelease(io_surface);
    CFRelease(ext_num);
    CFRelease(h_num);
    CFRelease(w_num);
    CFRelease(fmt_num);
    CFRelease(min_num);
}

int main(void)
{
    assert_highbit_paths();
    NPAFFmpegVideoFrame frame = {0};
    frame.pixel_format = AV_PIX_FMT_YUV420P;
    expected_frame = &frame;
    expected_pool = (CVPixelBufferPoolRef)(uintptr_t)0x5678;
    NPAOriginalPixelBufferFn functions[] = {original_standard, original_plus};
    for (size_t i = 0; i < 2; i++) {
        probe_base = (void *)((uintptr_t)functions[i] - renderer_bindings[i].original);
        probe_caller = (void *)((uintptr_t)probe_base + renderer_bindings[i].caller);
        selected = 0;
        assert(npa_renderer_create_pixel_buffer(&frame, expected_pool) == (CVPixelBufferRef)(uintptr_t)0x1234);
        assert(selected == (int)i + 1);
    }
    selected = 0;
    probe_caller = (void *)((uintptr_t)probe_caller + 4);
    assert(!npa_renderer_create_pixel_buffer(&frame, expected_pool));
    assert(!selected);
    loader_ok = 0;
    assert(!npa_renderer_create_pixel_buffer(&frame, expected_pool));
    loader_ok = 1;
    probe_base = NULL;
    assert(!npa_renderer_create_pixel_buffer(&frame, expected_pool));
    return 0;
}

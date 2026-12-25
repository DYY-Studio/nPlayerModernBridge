/* Metal renderer HDR output bridge (Post Processing path).
 *
 * nPlayer's Metal renderer hardcodes BGRA8Unorm output and tone-maps HDR to
 * SDR. This unit rewrites the runtime-generated MSL for linear extended-range
 * output and configures the CAMetalLayer accordingly; the manifests carry the
 * frozen instruction and call-site patches. */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "renderer-pp-hdr-bindings.h"

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

#define NPA_EXPORT __attribute__((visibility("default")))

/* Frozen renderer layout: transfer at +0x1B8, pixel format at +0x1C0,
 * allocation/geometry dirty flags at +0x1C8/+0x1C9, and MetalVideoView at +0x1E0. */
#define NPA_RENDERER_DISPLAY_LINK 0x170
#define NPA_RENDERER_TARGET_W 0x198
#define NPA_RENDERER_TARGET_H 0x19C
#define NPA_RENDERER_TRANSFER 0x1B8
#define NPA_RENDERER_PIXEL_FORMAT 0x1C0
#define NPA_RENDERER_NEEDS_TEX_ALLOC 0x1C8
#define NPA_RENDERER_NEEDS_GEOM_REBUILD 0x1C9
#define NPA_RENDERER_VIDEO_W 0x1D8
#define NPA_RENDERER_VIDEO_H 0x1DC
#define NPA_RENDERER_VIEW 0x1E0
#define NPA_RENDERER_DEVICE 0x1E8
#define NPA_RENDERER_QUEUE 0x1F0
#define NPA_RENDERER_LIBRARY 0x1F8
#define NPA_RENDERER_PIPELINE 0x200
#define NPA_RENDERER_VERTEX_BUFFER 0x208
#define NPA_RENDERER_COLOR_CONTROL 0x218
#define NPA_RENDERER_TEXTURE_Y 0x220
#define NPA_RENDERER_TEXTURE_CBCR 0x228
#define NPA_RENDERER_TEXTURE_CB 0x230
#define NPA_RENDERER_TEXTURE_CR 0x238
#define NPA_RENDERER_MUTEX 0x270

#define NPA_FRAME_W 0x18
#define NPA_FRAME_H 0x1C
#define NPA_FRAME_PIX_FMT 0x2C
#define NPA_FRAME_AVFRAME 0x40
#define NPA_FRAME_PLANES_OFFSET 0x48
#define NPA_AVFRAME_W 0x68
#define NPA_AVFRAME_H 0x6C
#define NPA_AVFRAME_COLOR_RANGE 0x180
#define NPA_AVCOL_RANGE_JPEG 2

#define NPA_MTL_R8_UNORM 10UL
#define NPA_MTL_R16_UNORM 20UL
#define NPA_MTL_RG8_UNORM 30UL
#define NPA_MTL_RG16_UNORM 60UL
#define NPA_MTL_RGBA16_FLOAT 115UL
#define NPA_MTL_TEX_USAGE_SHADER_READ 1UL
#define NPA_MAX_TEX_DIM 16384
#define NPA_STRIP_ROWS 64

#define NPA_TRANSFER_PQ 16
#define NPA_TRANSFER_HLG 18
#define NPA_UTF8_ENCODING 4
#define NPA_EDR_MIN_NITS 0.005f
#define NPA_EDR_MAX_NITS 10000.0f
/* The shader yields cd/m^2 / 100, so y = 1 maps to 100 cd/m^2. */
#define NPA_EDR_OPTICAL_SCALE 100.0f

/* The generator emits one string per branch; these anchors are its stable
 * text, so a rewritten shader always has exactly one interpretation. */
static const char NPA_TAIL_START[] = "  rgb1 *= float3(1.0/trc_nom_peak);\n";
static const char NPA_TAIL_END[] = ", lessthanequal);\n";
static const char NPA_MATRIX_RGB1[] =
    "  float3 rgb1 = colorConversion.matrix * ycbcr1;\n";
static const char NPA_MATRIX_RGB2[] =
    "  float3 rgb2 = colorConversion.matrix * ycbcr2;\n";
/* SDR output is interpreted as sRGB, as in the host. The layer expects linear.
 * Apple MSL specification, sRGB conversion: toe c/12.92 for c <= 0.04045. */
static const char NPA_LINEAR_RGB1[] =
    "  float3 rgb1 = colorConversion.matrix * ycbcr1;\n"
    "  rgb1 = max(rgb1, float3(0.0));\n"
    "  rgb1 = select(pow((rgb1 + float3(0.055)) / float3(1.055), float3(2.4)),\n"
    "                rgb1 / float3(12.92), rgb1 <= float3(0.04045));\n";
static const char NPA_LINEAR_RGB2[] =
    "  float3 rgb2 = colorConversion.matrix * ycbcr2;\n"
    "  rgb2 = max(rgb2, float3(0.0));\n"
    "  rgb2 = select(pow((rgb2 + float3(0.055)) / float3(1.055), float3(2.4)),\n"
    "                rgb2 / float3(12.92), rgb2 <= float3(0.04045));\n";
/* HLG keeps its nominal [0, 12] range; PQ already yields nits / 100. */
static const char NPA_HLG_SCALE[] = "  rgb1 *= float3(trc_nom_peak);\n";

/* Optional scaling kernel, chosen by a shared preference. Zero keeps the
 * host's bilinear sampling; the selection is baked into the generated MSL so
 * the tap loops stay compile-time constants. */
#define NPA_PREF_DEBAND "PPVideoDebanding"
#define NPA_PREF_SCALE_KERNEL "PPVideoScaleKernel"
#define NPA_PREF_SCALE_KERNEL_UP "PPVideoScaleKernelUpscale"
/* Downscaling anti-ringing keeps its original key so the existing switch
 * keeps working; upscaling anti-ringing is a separate decision. */
#define NPA_PREF_ANTIRING "PPVideoAntiRinging"
#define NPA_PREF_ANTIRING_UP "PPVideoAntiRingingUpscale"
#define NPA_PREF_ANTIALIASING "PPVideoAntiAliasing"

#define NPA_SAMPLER_ANCHOR \
    "  constexpr sampler s(address::clamp_to_edge, filter::linear);\n"
#define NPA_TEXCOORD_ANCHOR "  float2 texcoord = in.texcoord;\n"
#define NPA_NAMESPACE_ANCHOR "using namespace metal;\n"

/* Anti-aliasing strength for downscaling, as libplacebo models it: the kernel
 * is stretched by the footprint ratio so it low-passes the pixels it skips.
 * Skipping the stretch is libplacebo's skip_anti_aliasing, and the only cost
 * of the stronger settings is tap count, which grows linearly with the ratio. */
#define NPA_AA_SKIP 0
#define NPA_AA_BALANCE 1
#define NPA_AA_QUALITY 2
/* Bound tap growth for extreme source/destination ratios. 16 covers
 * 8K to 480p and is independent of the chosen kernel. */
#define NPA_AA_QUALITY_CAP 16.0f

static float npa_st_cap(int antialiasing)
{
    switch (antialiasing) {
    case NPA_AA_BALANCE: return 2.0f;
    case NPA_AA_QUALITY: return NPA_AA_QUALITY_CAP;
    default: return 1.0f;
    }
}

/* Mitchell-Netravali family: one function covers B-Spline (1,0),
 * Catmull-Rom (0,0.5), Keys a=-0.75 (0,0.75) and Mitchell (1/3,1/3). */
static const char NPA_WEIGHT_CUBIC[] =
    "  const float ax = fabs(x);\n"
    "  if (ax < 1.0f) {\n"
    "    return ((12.0f - 9.0f * NP_B - 6.0f * NP_C) * ax * ax * ax\n"
    "          + (-18.0f + 12.0f * NP_B + 6.0f * NP_C) * ax * ax\n"
    "          + (6.0f - 2.0f * NP_B)) / 6.0f;\n"
    "  }\n"
    "  if (ax < 2.0f) {\n"
    "    return ((-NP_B - 6.0f * NP_C) * ax * ax * ax\n"
    "          + (6.0f * NP_B + 30.0f * NP_C) * ax * ax\n"
    "          + (-12.0f * NP_B - 48.0f * NP_C) * ax\n"
    "          + (8.0f * NP_B + 24.0f * NP_C)) / 6.0f;\n"
    "  }\n"
    "  return 0.0f;\n"
    "}\n";

/* Spline36 / Spline64: the piecewise cubics from Avisynth, as in zimg. Each
 * segment is a cubic in the offset from its own left edge, and the segment
 * index is the integer part of |x|. Both interpolate, so w(0) == 1. */
static const char NPA_WEIGHT_SPLINE36[] =
    "  const float ax = fabs(x);\n"
    "  if (ax < 1.0f) {\n"
    "    return 1.0f + ax * (-3.0f / 209.0f + ax * (-453.0f / 209.0f\n"
    "           + ax * (13.0f / 11.0f)));\n"
    "  }\n"
    "  if (ax < 2.0f) {\n"
    "    const float t = ax - 1.0f;\n"
    "    return t * (-156.0f / 209.0f + t * (270.0f / 209.0f\n"
    "           + t * (-6.0f / 11.0f)));\n"
    "  }\n"
    "  if (ax < 3.0f) {\n"
    "    const float t = ax - 2.0f;\n"
    "    return t * (26.0f / 209.0f + t * (-45.0f / 209.0f\n"
    "           + t * (1.0f / 11.0f)));\n"
    "  }\n"
    "  return 0.0f;\n"
    "}\n";

static const char NPA_WEIGHT_SPLINE64[] =
    "  const float ax = fabs(x);\n"
    "  if (ax < 1.0f) {\n"
    "    return 1.0f + ax * (-3.0f / 2911.0f + ax * (-6387.0f / 2911.0f\n"
    "           + ax * (49.0f / 41.0f)));\n"
    "  }\n"
    "  if (ax < 2.0f) {\n"
    "    const float t = ax - 1.0f;\n"
    "    return t * (-2328.0f / 2911.0f + t * (4032.0f / 2911.0f\n"
    "           + t * (-24.0f / 41.0f)));\n"
    "  }\n"
    "  if (ax < 3.0f) {\n"
    "    const float t = ax - 2.0f;\n"
    "    return t * (582.0f / 2911.0f + t * (-1008.0f / 2911.0f\n"
    "           + t * (6.0f / 41.0f)));\n"
    "  }\n"
    "  if (ax < 4.0f) {\n"
    "    const float t = ax - 3.0f;\n"
    "    return t * (-97.0f / 2911.0f + t * (168.0f / 2911.0f\n"
    "           + t * (-1.0f / 41.0f)));\n"
    "  }\n"
    "  return 0.0f;\n"
    "}\n";

/* Lanczos: sinc(x) * sinc(x / a), normalised so w(0) == 1. */
static const char NPA_WEIGHT_LANCZOS[] =
    "  const float ax = fabs(x);\n"
    "  if (ax < 1e-5f) {\n"
    "    return 1.0f;\n"
    "  }\n"
    "  if (ax >= NP_A) {\n"
    "    return 0.0f;\n"
    "  }\n"
    "  const float px = M_PI_F * ax;\n"
    "  return (NP_A * sin(px) * sin(px / NP_A)) / (px * px);\n"
    "}\n";

/* One axis per pass. A separable kernel filters horizontally into an
 * intermediate, then vertically into the drawable, so the tap loop is
 * one-dimensional: the other axis is not filtered here at all.
 *
 * That is only sound because the intermediate keeps the source height and the
 * source plane's pixel format, while its width matches the effective video
 * width, including the host's fit/crop geometry. Both
 * passes normally land on a texel centre along the axis they do not filter.
 * The final pass keeps horizontal interpolation for fractional viewport edges.
 *
 * Folding: a tap pair folds into one bilinear fetch at w1/(w0+w1) scaled by
 * w0+w1, which is algebraically the same two taps. The hardware clamps that
 * fraction to [0,1], so a pair whose weights change sign cannot fold; it costs
 * two fetches instead of one. The test is per pair, not per kernel. */
static const char NPA_SCALE_AXIS[] =
    "\n"
    "struct NpaAxis {\n"
    "  float2 size;\n"
    "  float st;\n"
    "  float pos;\n"
    "  float base;\n"
    "  int k;\n"
    "  bool down;\n"
    "  bool antiring;\n"
    "};\n"
    "\n"
    /* Direction and widening are separate decisions. The geometry ratio says which
     * kernel applies, because that is a property of the geometry. Widening is
     * the anti-aliasing strength, and turning it off must not change which
     * kernel is chosen: with st pinned to 1 a footprint test on st would pick
     * the upscaling kernel for every downscale. */
    "static inline NpaAxis npa_axis(texture2d<float, access::sample> t,\n"
    "                               float2 uv, float output_extent) {\n"
    "  NpaAxis a;\n"
    "  a.size = float2(t.get_width(), t.get_height());\n"
    "  const float f = (NP_HORIZONTAL ? a.size.x : a.size.y) / output_extent;\n"
    "  a.down = f > 1.0f;\n"
    "  a.st = a.down ? min(f, NP_ST_CAP) : 1.0f;\n"
    "  a.k = int(ceil(npa_support(a.down) * a.st));\n"
    "  a.antiring = a.down ? (NP_ANTIRING_DOWN != 0) : (NP_ANTIRING_UP != 0);\n"
    "  const float at = NP_HORIZONTAL ? uv.x * a.size.x : uv.y * a.size.y;\n"
    "  a.pos = at - 0.5f;\n"
    "  a.base = floor(a.pos);\n"
    "  return a;\n"
    "}\n"
    "\n"
    "static inline float4 npa_tap(texture2d<float, access::sample> t, sampler sn,\n"
    "                             float2 uv, float output_extent) {\n"
    "  const NpaAxis a = npa_axis(t, uv, output_extent);\n"
    /* Snap rows in the pre-pass; preserve horizontal subpixel placement in
     * the final pass when the fitted video width rounds to an integer. */
    "  const float2 keep = NP_HORIZONTAL ? (floor(uv * a.size) + 0.5f) / a.size : uv;\n"
    "  float4 acc = float4(0.0f);\n"
    "  float wsum = 0.0f;\n"
    "  for (int j = 0; j < a.k; ++j) {\n"
    "    const int i0 = 1 - a.k + 2 * j;\n"
    "    const float w0 = npa_kernel_w((a.pos - (a.base + float(i0))) / a.st, a.down);\n"
    "    const float w1 = npa_kernel_w((a.pos - (a.base + float(i0 + 1))) / a.st, a.down);\n"
    "    const float s = w0 + w1;\n"
    "    const float first = a.base + float(i0) + 0.5f;\n"
    "    const float2 at0 = NP_HORIZONTAL ? float2(first / a.size.x, keep.y)\n"
    "                                     : float2(keep.x, first / a.size.y);\n"
    "    if (w0 * w1 >= 0.0f && fabs(s) > 1e-8f) {\n"
    "      const float folded = first + w1 / s;\n"
    "      const float2 at = NP_HORIZONTAL ? float2(folded / a.size.x, keep.y)\n"
    "                                      : float2(keep.x, folded / a.size.y);\n"
    "      acc += t.sample(sn, at) * s;\n"
    "    } else {\n"
    "      const float second = first + 1.0f;\n"
    "      const float2 at1 = NP_HORIZONTAL ? float2(second / a.size.x, keep.y)\n"
    "                                       : float2(keep.x, second / a.size.y);\n"
    "      acc += t.sample(sn, at0) * w0;\n"
    "      acc += t.sample(sn, at1) * w1;\n"
    "    }\n"
    "    wsum += s;\n"
    "  }\n"
    "  float4 result = acc / max(wsum, 1e-5f);\n"
    /* Anti-ringing clamps to the two texels that straddle the sample point, as
     * libplacebo does. Those are a.base and a.base + 1 whatever the tap count
     * is: the loop pairs texels at even offsets, so an odd k straddles the
     * boundary between two pairs and no single pair brackets the point. */
    "  if (a.antiring) {\n"
    "    const float2 c0 = NP_HORIZONTAL ? float2((a.base + 0.5f) / a.size.x, keep.y)\n"
    "                                    : float2(keep.x, (a.base + 0.5f) / a.size.y);\n"
    "    const float2 c1 = NP_HORIZONTAL ? float2((a.base + 1.5f) / a.size.x, keep.y)\n"
    "                                    : float2(keep.x, (a.base + 1.5f) / a.size.y);\n"
    "    const float4 t0 = t.sample(sn, c0);\n"
    "    const float4 t1 = t.sample(sn, c1);\n"
    "    result = clamp(result, min(t0, t1), max(t0, t1));\n"
    "  }\n"
    "  return result;\n"
    "}\n";

/* The fragment shader only ever filters vertically; the pre-pass filters
 * horizontally. Both are compiled from this one source, so the caller renames
 * the loop for the pre-pass and NP_HORIZONTAL selects the axis. */
static const char NPA_SCALE_WRAPPERS[] =
    "\n"
    "static inline float npa_scale1(texture2d<float, access::sample> t, sampler sn,\n"
    "                              float2 uv, float output_extent) {\n"
    "  return npa_tap(t, sn, uv, output_extent).r;\n"
    "}\n"
    "\n"
    "static inline float2 npa_scale2(texture2d<float, access::sample> t, sampler sn,\n"
    "                               float2 uv, float output_extent) {\n"
    "  return npa_tap(t, sn, uv, output_extent).rg;\n"
    "}\n";

static const char NPA_PREPASS_VERTEX[] =
    "\n"
    "vertex Varyings npaHorizontalVertex(uint vid [[vertex_id]]) {\n"
    "  const float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "  Varyings out;\n"
    "  out.position = float4(p * 2.0f - 1.0f, 0.0f, 1.0f);\n"
    "  out.texcoord = float2(p.x, 1.0f - p.y);\n"
    "  return out;\n"
    "}\n"
    "\n"
    "";

static const char NPA_SCALE_HORIZONTAL[] =
    "fragment float4 npaHorizontal(Varyings in [[ stage_in ]],\n"
    "                              texture2d<float, access::sample> src [[ texture(0) ]],\n"
    "                              constant uint &width [[buffer(0)]]) {\n"
    "  constexpr sampler sn(address::clamp_to_edge, filter::linear);\n"
    "  const float2 uv = in.texcoord;\n"
    "  return npa_h_tap(src, sn, uv, float(width));\n"
    "}\n";

typedef struct {
    const char *parameters;
    const char *weight;
    float support;
    /* Anti-ringing clamps to the two centre texels. That only removes anything
     * for a kernel with negative lobes; an all-positive kernel cannot ring, so
     * the clamp would cost fetches and change nothing. */
    int rings;
} NPAKernelSpec;

/* Every kernel runs as two passes: one axis into an intermediate, the other
 * into the drawable. A single 2D pass costs k^2 tap blocks while two passes
 * cost k per pass, at the cost of intermediate texture reads and writes. */
static const NPAKernelSpec NPA_KERNELS[] = {
    {NULL, NULL, 0.0f, 0},
    {"#define NP_B 0.0f\n#define NP_C 0.5f\n", NPA_WEIGHT_CUBIC, 2.0f, 1},
    {"#define NP_B 0.33333334f\n#define NP_C 0.33333334f\n", NPA_WEIGHT_CUBIC, 2.0f, 1},
    {"#define NP_B 0.0f\n#define NP_C 0.75f\n", NPA_WEIGHT_CUBIC, 2.0f, 1},
    {"#define NP_A 2.0f\n", NPA_WEIGHT_LANCZOS, 2.0f, 1},
    {"#define NP_A 3.0f\n", NPA_WEIGHT_LANCZOS, 3.0f, 1},
    {"#define NP_B 1.0f\n#define NP_C 0.0f\n", NPA_WEIGHT_CUBIC, 2.0f, 0},
    {"", NPA_WEIGHT_SPLINE36, 3.0f, 1},
    {"", NPA_WEIGHT_SPLINE64, 4.0f, 1},
};

#define NPA_KERNEL_COUNT (sizeof(NPA_KERNELS) / sizeof(NPA_KERNELS[0]))

typedef id (*NPAOriginalShaderSourceFn)(void *renderer, int mode, int flag);
/* Same frozen lookup serves the draw wrapper through the caller table. */
typedef void (*NPAOriginalDrawFn)(void *renderer);

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} NPABuffer;

typedef struct {
    id view;
    int transfer;
    int hdr;
} NPALayerContext;

typedef struct {
    int debanding;
    int kernel;
    int kernel_up;
    int antiring_down;
    int antiring_up;
    int antialiasing;
    int edr;
} NPAPrefs;

typedef struct {
    uint8_t *data[4];
    int32_t linesize[4];
} NPAFramePlanes;

typedef enum {
    NPA_SW_KIND_UNSUPPORTED = 0,
    NPA_SW_KIND_BIPLANAR,
    NPA_SW_KIND_PLANAR_YUV,
    NPA_SW_KIND_GRAY,
    NPA_SW_KIND_PACKED_422,
    NPA_SW_KIND_RGB_PACKED,
    NPA_SW_KIND_RGB_PLANAR,
    NPA_SW_KIND_PAL8,
    NPA_SW_KIND_AYUV64,
} NPASwKind;

enum {
    NPA_PACK_YUYV422 = 1,
    NPA_PACK_UYVY422 = 2,
    NPA_PACK_YVYU422 = 3,
    NPA_PACK_Y210 = 4,

    NPA_RGB_24 = 1,
    NPA_BGR_24 = 2,
    NPA_ARGB_32 = 3,
    NPA_RGBA_32 = 4,
    NPA_ABGR_32 = 5,
    NPA_BGRA_32 = 6,
    NPA_RGB_48 = 7,
    NPA_BGR_48 = 8,
    NPA_RGBA_64 = 9,
    NPA_BGRA_64 = 10,
    NPA_RGB_565 = 11,
    NPA_BGR_565 = 12,
    NPA_RGB_555 = 13,
    NPA_BGR_555 = 14,
    NPA_RGB_444 = 15,
    NPA_BGR_444 = 16,
    NPA_X2RGB10 = 17,
    NPA_XYZ12 = 18,
};

typedef struct {
    NPASwKind kind;
    int depth;
    int shift_in;
    int big_endian;
    int hsub;
    int vsub;
    int swap_uv;
    int force_full;
    int layout;
    int sample_step;
} NPASwFormatInfo;

static SEL npa_sel(const char *name)
{
    return sel_registerName(name);
}

static id npa_nsstring(const char *text)
{
    return ((id (*)(id, SEL, const char *))objc_msgSend)(
        (id)objc_getClass("NSString"), npa_sel("stringWithUTF8String:"), text
    );
}

static void npa_hdr_log(const char *message, int status)
{
    fprintf(stderr, "[npa-pp-hdr] %s (status=%d)\n", message, status);
}

/* One line per generated shader, so the active kernel is observable without a
 * debugger: the choice is otherwise only visible in the MSL text. */
static void npa_hdr_log_kernel(int kernel, int kernel_up, int antiring,
                               int antiring_up, int antialiasing,
                               int transfer, int hdr, int edr)
{
    fprintf(stderr,
            "[npa-pp-hdr] shader down=%d up=%d antiring=%d/%d aa=%d"
            " transfer=%d hdr=%d edr=%d\n",
            kernel, kernel_up, antiring, antiring_up, antialiasing,
            transfer, hdr, edr);
}

/* Resolve the calling site against the frozen binding table. */
static int npa_find_caller_binding(void *caller, uintptr_t *out_base, size_t *out_index)
{
    Dl_info info;
    if (!dladdr(caller, &info) || !info.dli_fbase) {
        npa_hdr_log("renderer caller image is unavailable", -1);
        return 0;
    }
    uintptr_t base = (uintptr_t)info.dli_fbase;
    uintptr_t address = (uintptr_t)caller;
    size_t count = sizeof(renderer_bindings) / sizeof(renderer_bindings[0]);
    for (size_t index = 0; index < count; index++) {
        const struct renderer_binding *binding = &renderer_bindings[index];
        if (address >= base && address - base == binding->caller) {
            *out_base = base;
            *out_index = index;
            return 1;
        }
    }
    npa_hdr_log("shader caller does not match a supported host", -1);
    return 0;
}

static NPAOriginalShaderSourceFn npa_call_original_shader_source(void *caller)
{
    uintptr_t base = 0;
    size_t index = 0;
    if (!npa_find_caller_binding(caller, &base, &index)) {
        return NULL;
    }
    return (NPAOriginalShaderSourceFn)(base + renderer_bindings[index].original);
}

static NPAOriginalShaderSourceFn npa_host_shader_source_for_binding(uintptr_t base, size_t index)
{
    size_t count = sizeof(renderer_bindings) / sizeof(renderer_bindings[0]);
    for (size_t first = 0; first < count; first++) {
        if (memcmp(renderer_bindings[first].pin, renderer_bindings[index].pin, 32) == 0) {
            return (NPAOriginalShaderSourceFn)(base + renderer_bindings[first].original);
        }
    }
    return NULL;
}

/* Classify legacy FFmpeg 4.4.x AVPixelFormat IDs (LIBAVUTIL_VERSION_MAJOR=56). */
static NPASwFormatInfo npa_classify_sw_format(int pix_fmt)
{
    NPASwFormatInfo f = {0};
    switch (pix_fmt) {
    /* Biplanar 2-plane Y + interleaved CbCr */
    case 23:  /* NV12 */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 8, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 24:  /* NV21 */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 8, 0, 0, 1, 1, 1, 0, 0, 0}; break;
    case 103: /* NV16 (4:2:2) */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 8, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 191: /* NV24 (4:4:4) */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 8, 0, 0, 0, 0, 0, 0, 0, 0}; break;
    case 192: /* NV42 (4:4:4, swapped UV) */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 8, 0, 0, 0, 0, 1, 0, 0, 0}; break;
    case 161: /* P010LE (high 10 bits) */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 10, 6, 0, 1, 1, 0, 0, 0, 0}; break;
    case 162: /* P010BE */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 10, 6, 1, 1, 1, 0, 0, 0, 0}; break;
    case 172: /* P016LE (also host VT 'x420' 10-bit code) */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 16, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 173: /* P016BE */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 16, 0, 1, 1, 1, 0, 0, 0, 0}; break;
    case 104: /* NV20LE (4:2:2, low 10 bits -> <<6) */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 10, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 105: /* NV20BE */
        f = (NPASwFormatInfo){NPA_SW_KIND_BIPLANAR, 10, 0, 1, 1, 0, 0, 0, 0, 0}; break;

    /* Planar 8-bit YUV / YUVA (alpha ignored) */
    case 0:  case 33: /* YUV420P, YUVA420P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 4:  case 80: /* YUV422P, YUVA422P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 5:  case 81: /* YUV444P, YUVA444P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 0, 0, 0, 0, 0, 0}; break;
    case 6:  /* YUV410P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 2, 2, 0, 0, 0, 0}; break;
    case 7:  /* YUV411P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 2, 0, 0, 0, 0, 0}; break;
    case 31: /* YUV440P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 0, 1, 0, 0, 0, 0}; break;
    case 12: /* YUVJ420P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 1, 1, 0, 1, 0, 0}; break;
    case 13: /* YUVJ422P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 1, 0, 0, 1, 0, 0}; break;
    case 14: /* YUVJ444P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 0, 0, 0, 1, 0, 0}; break;
    case 32: /* YUVJ440P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 0, 1, 0, 1, 0, 0}; break;
    case 140: /* YUVJ411P */
        f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 8, 0, 0, 2, 0, 0, 1, 0, 0}; break;

    /* Planar 9-bit YUV / YUVA */
    case 61: case 82: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 9, 0, 1, 1, 1, 0, 0, 0, 0}; break;
    case 62: case 83: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 9, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 71: case 84: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 9, 0, 1, 1, 0, 0, 0, 0, 0}; break;
    case 72: case 85: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 9, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 67: case 86: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 9, 0, 1, 0, 0, 0, 0, 0, 0}; break;
    case 68: case 87: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 9, 0, 0, 0, 0, 0, 0, 0, 0}; break;

    /* Planar 10-bit YUV / YUVA */
    case 63: case 88: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 1, 1, 1, 0, 0, 0, 0}; break;
    case 64: case 89: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 65: case 90: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 1, 1, 0, 0, 0, 0, 0}; break;
    case 66: case 91: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 69: case 92: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 1, 0, 0, 0, 0, 0, 0}; break;
    case 70: case 93: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 0, 0, 0, 0, 0, 0, 0}; break;
    case 154:         f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 0, 0, 1, 0, 0, 0, 0}; break;
    case 155:         f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 10, 0, 1, 0, 1, 0, 0, 0, 0}; break;

    /* Planar 12-bit YUV / YUVA */
    case 124:          f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 1, 1, 1, 0, 0, 0, 0}; break;
    case 125:          f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 128: case 187:f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 1, 1, 0, 0, 0, 0, 0}; break;
    case 129: case 188:f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 132: case 189:f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 1, 0, 0, 0, 0, 0, 0}; break;
    case 133: case 190:f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 0, 0, 0, 0, 0, 0, 0}; break;
    case 156:          f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 0, 0, 1, 0, 0, 0, 0}; break;
    case 157:          f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 12, 0, 1, 0, 1, 0, 0, 0, 0}; break;

    /* Planar 14-bit YUV */
    case 126: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 14, 0, 1, 1, 1, 0, 0, 0, 0}; break;
    case 127: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 14, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 130: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 14, 0, 1, 1, 0, 0, 0, 0, 0}; break;
    case 131: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 14, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 134: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 14, 0, 1, 0, 0, 0, 0, 0, 0}; break;
    case 135: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 14, 0, 0, 0, 0, 0, 0, 0, 0}; break;

    /* Planar 16-bit YUV / YUVA (47..52 are LE then BE; 94..99 are BE then LE) */
    case 47: case 95: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 16, 0, 0, 1, 1, 0, 0, 0, 0}; break;
    case 48: case 94: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 16, 0, 1, 1, 1, 0, 0, 0, 0}; break;
    case 49: case 97: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 16, 0, 0, 1, 0, 0, 0, 0, 0}; break;
    case 50: case 96: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 16, 0, 1, 1, 0, 0, 0, 0, 0}; break;
    case 51: case 99: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 16, 0, 0, 0, 0, 0, 0, 0, 0}; break;
    case 52: case 98: f = (NPASwFormatInfo){NPA_SW_KIND_PLANAR_YUV, 16, 0, 1, 0, 0, 0, 0, 0, 0}; break;

    /* Grayscale (+ ignored alpha) */
    case 8:   f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 8,  0, 0, 0, 0, 0, 0, 0, 1}; break;
    case 58:  f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 8,  0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 175: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 9,  0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 176: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 9,  0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 170: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 10, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 171: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 10, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 168: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 12, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 169: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 12, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 183: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 14, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 184: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 14, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 29:  f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 16, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 30:  f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 16, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 111: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 16, 0, 1, 0, 0, 0, 0, 0, 4}; break;
    case 112: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 16, 0, 0, 0, 0, 0, 0, 0, 4}; break;

    /* Packed 4:2:2 YUV */
    case 1:   f = (NPASwFormatInfo){NPA_SW_KIND_PACKED_422, 8,  0, 0, 1, 0, 0, 0, NPA_PACK_YUYV422, 4}; break;
    case 15:  f = (NPASwFormatInfo){NPA_SW_KIND_PACKED_422, 8,  0, 0, 1, 0, 0, 0, NPA_PACK_UYVY422, 4}; break;
    case 110: f = (NPASwFormatInfo){NPA_SW_KIND_PACKED_422, 8,  0, 0, 1, 0, 0, 0, NPA_PACK_YVYU422, 4}; break;
    case 194: f = (NPASwFormatInfo){NPA_SW_KIND_PACKED_422, 10, 6, 1, 1, 0, 0, 0, NPA_PACK_Y210,    8}; break;
    case 195: f = (NPASwFormatInfo){NPA_SW_KIND_PACKED_422, 10, 6, 0, 1, 0, 0, 0, NPA_PACK_Y210,    8}; break;

    /* Packed RGB */
    case 2:   f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 8,  0, 0, 0, 0, 0, 0, NPA_RGB_24,  3}; break;
    case 3:   f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 8,  0, 0, 0, 0, 0, 0, NPA_BGR_24,  3}; break;
    case 25: case 120: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 8,  0, 0, 0, 0, 0, 0, NPA_ARGB_32, 4}; break;
    case 26: case 121: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 8,  0, 0, 0, 0, 0, 0, NPA_RGBA_32, 4}; break;
    case 27: case 122: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 8,  0, 0, 0, 0, 0, 0, NPA_ABGR_32, 4}; break;
    case 28: case 123: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 8,  0, 0, 0, 0, 0, 0, NPA_BGRA_32, 4}; break;
    case 34:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_RGB_48,  6}; break;
    case 35:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_RGB_48,  6}; break;
    case 59:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_BGR_48,  6}; break;
    case 60:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_BGR_48,  6}; break;
    case 106: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_RGBA_64, 8}; break;
    case 107: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_RGBA_64, 8}; break;
    case 108: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_BGRA_64, 8}; break;
    case 109: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_BGRA_64, 8}; break;

    /* Planar GBR / GBRA (data[0]=G, data[1]=B, data[2]=R, alpha ignored) */
    case 73:  case 113: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 8,  0, 0, 0, 0, 0, 0, 0, 1}; break;
    case 74:            f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 9,  0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 75:            f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 9,  0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 76:  case 165: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 10, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 77:  case 166: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 10, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 136: case 163: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 12, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 137: case 164: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 12, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 138:           f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 14, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 139:           f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 14, 0, 0, 0, 0, 0, 0, 0, 2}; break;
    case 78:  case 114: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 16, 0, 1, 0, 0, 0, 0, 0, 2}; break;
    case 79:  case 115: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 16, 0, 0, 0, 0, 0, 0, 0, 2}; break;

    /* Palette RGB (data[0]=indices, data[1]=256x uint32 0xAARRGGBB) */
    case 11:  f = (NPASwFormatInfo){NPA_SW_KIND_PAL8, 8, 0, 0, 0, 0, 0, 0, 0, 1}; break;

    /* 15/16-bit packed RGB (36..43 BE then LE; 54..57 LE then BE) */
    case 36:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_RGB_565, 2}; break;
    case 37:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_RGB_565, 2}; break;
    case 38:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_RGB_555, 2}; break;
    case 39:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_RGB_555, 2}; break;
    case 40:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_BGR_565, 2}; break;
    case 41:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_BGR_565, 2}; break;
    case 42:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_BGR_555, 2}; break;
    case 43:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_BGR_555, 2}; break;
    case 54:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_RGB_444, 2}; break;
    case 55:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_RGB_444, 2}; break;
    case 56:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 0, 0, 0, 0, 0, NPA_BGR_444, 2}; break;
    case 57:  f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 16, 0, 1, 0, 0, 0, 0, NPA_BGR_444, 2}; break;

    /* Packed 10-bit RGB & 12-bit XYZ */
    case 196: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 10, 0, 0, 0, 0, 0, 0, NPA_X2RGB10, 4}; break;
    case 197: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 10, 0, 1, 0, 0, 0, 0, NPA_X2RGB10, 4}; break;
    case 101: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 12, 4, 0, 0, 0, 0, 0, NPA_XYZ12,   6}; break;
    case 102: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PACKED, 12, 4, 1, 0, 0, 0, 0, NPA_XYZ12,   6}; break;

    /* Packed 16-bit AYUV 4:4:4 ([A, Y, Cb, Cr]) */
    case 158: f = (NPASwFormatInfo){NPA_SW_KIND_AYUV64, 16, 0, 0, 0, 0, 0, 0, 0, 8}; break;
    case 159: f = (NPASwFormatInfo){NPA_SW_KIND_AYUV64, 16, 0, 1, 0, 0, 0, 0, 0, 8}; break;

    /* IEEE-754 float grayscale & planar GBR(A) */
    case 185: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 32, 0, 1, 0, 0, 0, 0, 0, 4}; break;
    case 186: f = (NPASwFormatInfo){NPA_SW_KIND_GRAY, 32, 0, 0, 0, 0, 0, 0, 0, 4}; break;
    case 177: case 179: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 32, 0, 1, 0, 0, 0, 0, 0, 4}; break;
    case 178: case 180: f = (NPASwFormatInfo){NPA_SW_KIND_RGB_PLANAR, 32, 0, 0, 0, 0, 0, 0, 0, 4}; break;
    default:
        break;
    }
    return f;
}

typedef void *(*NPASwsGetCachedContextFn)(
    void *ctx, int srcW, int srcH, int srcFormat,
    int dstW, int dstH, int dstFormat, int flags,
    void *srcFilter, void *dstFilter, const double *param
);
typedef int (*NPASwsScaleFn)(
    void *ctx, const uint8_t *const srcSlice[], const int srcStride[],
    int srcSliceY, int srcSliceH, uint8_t *const dst[], const int dstStride[]
);
typedef void (*NPASwsFreeContextFn)(void *ctx);

static int npa_resolve_sws(NPASwsGetCachedContextFn *get_ctx,
                           NPASwsScaleFn *scale,
                           NPASwsFreeContextFn *free_ctx)
{
    *get_ctx = (NPASwsGetCachedContextFn)dlsym(RTLD_DEFAULT, "npa_sws_getCachedContext");
    *scale = (NPASwsScaleFn)dlsym(RTLD_DEFAULT, "npa_sws_scale");
    *free_ctx = (NPASwsFreeContextFn)dlsym(RTLD_DEFAULT, "npa_sws_freeContext");
    return *get_ctx && *scale && *free_ctx;
}

static int npa_effective_shader_mode(int raw_pixfmt, int passed_mode)
{
    NPASwFormatInfo info = npa_classify_sw_format(raw_pixfmt);
    if (info.kind == NPA_SW_KIND_BIPLANAR) {
        return 23;
    }
    if (info.kind != NPA_SW_KIND_UNSUPPORTED && raw_pixfmt != 172) {
        return 0;
    }
    if (raw_pixfmt >= 0 && raw_pixfmt != 172) {
        NPASwsGetCachedContextFn g = NULL;
        NPASwsScaleFn s = NULL;
        NPASwsFreeContextFn f = NULL;
        if (npa_resolve_sws(&g, &s, &f)) {
            return 0;
        }
    }
    return passed_mode;
}

static int npa_append(NPABuffer *buffer, const char *text, size_t length)
{
    if (buffer->length + length + 1 > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 2048;
        while (capacity < buffer->length + length + 1) {
            capacity *= 2;
        }
        char *data = realloc(buffer->data, capacity);
        if (!data) {
            return 0;
        }
        buffer->data = data;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return 1;
}

static char *npa_replace_all(
    const char *source,
    const char *needle,
    const char *replacement,
    size_t *hits
)
{
    NPABuffer buffer = {0};
    const char *cursor = source;
    *hits = 0;
    for (;;) {
        const char *hit = strstr(cursor, needle);
        if (!hit) {
            break;
        }
        (*hits)++;
        if (!npa_append(&buffer, cursor, (size_t)(hit - cursor))
            || !npa_append(&buffer, replacement, strlen(replacement))) {
            free(buffer.data);
            return NULL;
        }
        cursor = hit + strlen(needle);
    }
    if (!npa_append(&buffer, cursor, strlen(cursor))) {
        free(buffer.data);
        return NULL;
    }
    return buffer.data;
}

/* Replace the whole [start, end] span, so the tone-map tail disappears in one
 * step instead of matching each of its lines. */
static char *npa_replace_span(
    const char *source,
    const char *start,
    const char *end,
    const char *replacement
)
{
    const char *first = strstr(source, start);
    const char *last = first ? strstr(first, end) : NULL;
    if (!last) {
        return NULL;
    }
    last += strlen(end);
    NPABuffer buffer = {0};
    if (!npa_append(&buffer, source, (size_t)(first - source))
        || !npa_append(&buffer, replacement, strlen(replacement))
        || !npa_append(&buffer, last, strlen(last))) {
        free(buffer.data);
        return NULL;
    }
    return buffer.data;
}

/* `required` separates the always-present anchors from the 3D-only ones. */
static int npa_sub(char **stage, const char *needle, const char *replacement, int required)
{
    size_t hits = 0;
    char *next = npa_replace_all(*stage, needle, replacement, &hits);
    if (!next) {
        return 0;
    }
    if (required && !hits) {
        free(next);
        return 0;
    }
    free(*stage);
    *stage = next;
    return 1;
}

static int npa_sub_span(char **stage, const char *start, const char *end, const char *replacement)
{
    char *next = npa_replace_span(*stage, start, end, replacement);
    if (!next) {
        return 0;
    }
    free(*stage);
    *stage = next;
    return 1;
}

/* Rewrite every `.sample(s, uv).r` / `.rg` into a kernel tap. The host only
 * ever samples through the one linear sampler `s`, so the pattern is
 * unambiguous; the argument is copied verbatim, which keeps the 3D branch's
 * texcoordAbove/texcoordBelow working. */
static char *npa_scale_samples(const char *source)
{
    NPABuffer out = {0};
    const char *cursor = source;
    for (;;) {
        const char *hit = strstr(cursor, ".sample(s,");
        if (!hit) {
            break;
        }
        /* Walk back over the receiver identifier. */
        const char *name_end = hit;
        const char *name_start = name_end;
        while (name_start > cursor
               && (name_start[-1] == '_' || name_start[-1] == '.'
                   || (name_start[-1] >= '0' && name_start[-1] <= '9')
                   || (name_start[-1] >= 'a' && name_start[-1] <= 'z')
                   || (name_start[-1] >= 'A' && name_start[-1] <= 'Z'))) {
            name_start--;
        }
        /* Find the argument and the closing paren. */
        const char *arg = hit + strlen(".sample(s,");
        while (*arg == ' ') {
            arg++;
        }
        const char *close = arg;
        int depth = 0;
        while (*close) {
            if (*close == '(') {
                depth++;
            } else if (*close == ')') {
                if (depth == 0) {
                    break;
                }
                depth--;
            }
            close++;
        }
        if (!*close) {
            free(out.data);
            return NULL;
        }
        const char *accessor = close + 1;
        const char *fn = NULL;
        size_t accessor_length = 0;
        if (accessor[0] == '.' && accessor[1] == 'r'
            && !(accessor[2] == 'g' || accessor[2] == 'b' || accessor[2] == 'a')) {
            fn = "npa_scale1";
            accessor_length = 2;
        } else if (accessor[0] == '.' && accessor[1] == 'r' && accessor[2] == 'g'
                   && !(accessor[3] == 'b' || accessor[3] == 'a')) {
            fn = "npa_scale2";
            accessor_length = 3;
        }
        if (!fn) {
            /* Not a scalar or rg accessor: leave it alone. */
            if (!npa_append(&out, cursor, (size_t)(hit + 1 - cursor))) {
                free(out.data);
                return NULL;
            }
            cursor = hit + 1;
            continue;
        }
        const size_t name_length = (size_t)(name_end - name_start);
        const size_t arg_length = (size_t)(close - arg);
        if (!npa_append(&out, cursor, (size_t)(name_start - cursor))
            || !npa_append(&out, fn, strlen(fn))
            || !npa_append(&out, "(", 1)
            || !npa_append(&out, name_start, name_length)
            || !npa_append(&out, ", sn, ", 6)
            || !npa_append(&out, arg, arg_length)
            || !npa_append(&out, ", npa_output_height)",
                          strlen(", npa_output_height)"))) {
            free(out.data);
            return NULL;
        }
        cursor = accessor + accessor_length;
    }
    if (!npa_append(&out, cursor, strlen(cursor))) {
        free(out.data);
        return NULL;
    }
    return out.data;
}

/* Bake one kernel into the shader. Selection happens once per generation, so
 * the tap bounds become compile-time constants and the GPU pays nothing for
 * the choice. */
static int npa_apply_scale(char **stage, int kernel, int kernel_up,
                           int antiring_down, int antiring_up, int antialiasing)
{
    if (kernel <= 0 || (size_t)kernel >= NPA_KERNEL_COUNT) {
        return 0;
    }
    const NPAKernelSpec *spec = &NPA_KERNELS[kernel];
    const NPAKernelSpec *spec_up = &NPA_KERNELS[kernel_up];

    char *samples = npa_scale_samples(*stage);
    if (!samples) {
        return 0;
    }
    free(*stage);
    *stage = samples;

    /* The host binds its color-control buffer at fragment index 1. The draw
     * wrapper supplies an extended copy: xyz are unchanged, w is the stable
     * effective video height. No per-quad derivative can change kernel choice. */
    if (!npa_sub(stage, "constant float3 &colorControl", "constant float4 &colorControl", 1)
        || !npa_sub(stage, NPA_TEXCOORD_ANCHOR,
                    NPA_TEXCOORD_ANCHOR "  const float npa_output_height = colorControl.w;\n", 1)) {
        return 0;
    }
    if (!npa_sub(stage, NPA_SAMPLER_ANCHOR,
                 NPA_SAMPLER_ANCHOR
                 "  constexpr sampler sn(address::clamp_to_edge, filter::linear);\n",
                 1)) {
        return 0;
    }

    NPABuffer helper = {0};
    char constants[256];
    /* Both kernels are baked, because the drawable can be resized while the
     * shader stays: direction and tap count are selected at sample time.
     *
     * NP_ST_CAP is the anti-aliasing strength, not a kernel property: 1 keeps
     * the filter at its base width, 2 is the historical cap, and the quality
     * setting only exists to bound a degenerate derivative. */
    snprintf(constants, sizeof(constants),
             "#define NP_ST_CAP %.1ff\n"
             "#define NP_SUPPORT_DOWN %.1ff\n#define NP_SUPPORT_UP %.1ff\n"
             "#define NP_ANTIRING_DOWN %d\n#define NP_ANTIRING_UP %d\n"
             "#define NP_HORIZONTAL 0\n",
             npa_st_cap(antialiasing), spec->support, spec_up->support,
             antiring_down && spec->rings ? 1 : 0,
             antiring_up && spec_up->rings ? 1 : 0);
    int ok = npa_append(&helper, constants, strlen(constants));

    /* One weight function per kernel under its own name, plus the dispatcher
     * the tap loop calls. A disabled side still compiles; it is never taken. */
    static const char names[2][12] = {"npa_w_down", "npa_w_up"};
    const NPAKernelSpec *specs[2] = {spec, spec_up};
    for (int side = 0; ok && side < 2; side++) {
        char open[96];
        snprintf(open, sizeof(open), "\nstatic inline float %s(float x) {\n", names[side]);
        ok = npa_append(&helper, open, strlen(open))
             && npa_append(&helper, specs[side]->parameters, strlen(specs[side]->parameters))
             && npa_append(&helper, specs[side]->weight, strlen(specs[side]->weight));
    }
    /* st > 1 is a downscale: the source is larger than the drawable. */
    static const char dispatch[] =
        "\n/* down is the axis direction, not the widening amount, so pinning the\n"
        " * anti-aliasing strength cannot change which kernel is chosen. */\n"
        "static inline float npa_kernel_w(float x, bool down) {\n"
        "  return down ? npa_w_down(x) : npa_w_up(x);\n"
        "}\n"
        "\nstatic inline float npa_support(bool down) {\n"
        "  return down ? NP_SUPPORT_DOWN : NP_SUPPORT_UP;\n"
        "}\n";
    if (ok) {
        ok = npa_append(&helper, dispatch, strlen(dispatch));
    }
    if (ok) {
        /* The pre-pass filters the other axis, so the loop is emitted twice
         * with NP_HORIZONTAL flipped and the second copy renamed. */
        static const char pre[] =
            "\n#undef NP_HORIZONTAL\n#define NP_HORIZONTAL 1\n"
            "#define NpaAxis NpaAxisH\n#define npa_axis npa_h_axis\n"
            "#define npa_tap npa_h_tap\n";
        static const char post[] =
            "\n#undef npa_tap\n#undef npa_axis\n#undef NpaAxis\n"
            "#undef NP_HORIZONTAL\n#define NP_HORIZONTAL 0\n";
        /* Vertical definitions first: the wrappers below bind to them, and the
         * horizontal copy is renamed so both stay in one translation unit. */
        ok = npa_append(&helper, NPA_SCALE_AXIS, strlen(NPA_SCALE_AXIS))
             && npa_append(&helper, NPA_SCALE_WRAPPERS, strlen(NPA_SCALE_WRAPPERS))
             && npa_append(&helper, pre, strlen(pre))
             && npa_append(&helper, NPA_SCALE_AXIS, strlen(NPA_SCALE_AXIS))
             && npa_append(&helper, post, strlen(post));
    }
    if (!ok) {
        free(helper.data);
        return 0;
    }
    /* The helpers must precede the shader bodies, so they go right after the
     * namespace declaration. */
    NPABuffer merged = {0};
    ok = npa_append(&merged, NPA_NAMESPACE_ANCHOR, strlen(NPA_NAMESPACE_ANCHOR))
         && npa_append(&merged, helper.data, helper.length);
    free(helper.data);
    if (!ok) {
        free(merged.data);
        return 0;
    }
    merged.data[merged.length] = '\0';
    int applied = npa_sub(stage, NPA_NAMESPACE_ANCHOR, merged.data, 1);
    free(merged.data);
    if (!applied) {
        return 0;
    }
    {
        /* The pre-pass takes Varyings, which the host declares after the
         * namespace, so this function goes in front of the fragment shader
         * instead of into the helper block. */
        static const char anchor[] = "fragment ";
        static const char replacement[] = "fragment ";
        NPABuffer spliced = {0};
        applied = npa_append(&spliced, NPA_PREPASS_VERTEX, strlen(NPA_PREPASS_VERTEX))
                  && npa_append(&spliced, NPA_SCALE_HORIZONTAL, strlen(NPA_SCALE_HORIZONTAL))
                  && npa_append(&spliced, replacement, strlen(replacement));
        if (applied) {
            spliced.data[spliced.length] = '\0';
            applied = npa_sub(stage, anchor, spliced.data, 1);
        }
        free(spliced.data);
    }
    return applied;
}

/* This MSL fragment is derived from libplacebo under LGPL-2.1-or-later.
 * See THIRD-PARTY.md and LICENSES/libplacebo-LGPL-2.1.txt. */
static const char NPA_DEBAND_SHADER[] =
    "// Debanding / PCG adapted from libplacebo bb4d5a48980458e65d44b3a98674a5cddeb85597,\n"
    "// src/shaders/sampling.c and src/shaders.c, LGPL-2.1-or-later.\n"
    "// This port fixes iterations=1, threshold=3, radius=16, grain=0.\n"
    "static inline float3 npaDebandRandom(thread uint3 &s) {\n"
    "  s = 1664525u * s + uint3(1013904223u);\n"
    "  s.x += s.y * s.z; s.y += s.z * s.x; s.z += s.x * s.y;\n"
    "  s ^= s >> 16u;\n"
    "  s.x += s.y * s.z; s.y += s.z * s.x; s.z += s.x * s.y;\n"
    "  return float3(s) * (1.0f / float(0xFFFFFFFFu));\n"
    "}\n"
    "fragment float4 npaDeband(Varyings in [[stage_in]],\n"
    "                          texture2d<float> src [[texture(0)]],\n"
    "                          constant uint &frame [[buffer(0)]]) {\n"
    "  constexpr sampler sn(address::clamp_to_edge, filter::nearest);\n"
    "  const float2 uv = in.texcoord;\n"
    "  const float2 pt = 1.0f / float2(src.get_width(), src.get_height());\n"
    "  uint3 state = uint3(uint2(in.position.xy), frame);\n"
    "  const float2 random = npaDebandRandom(state).xy;\n"
    "  const float angle = random.y * (2.0f * M_PI_F);\n"
    "  const float2 d = (16.0f * random.x) * float2(cos(angle), sin(angle)) * pt;\n"
    "  const float4 value = src.sample(sn, uv, level(0.0f));\n"
    "  const float4 avg = 0.25f * (src.sample(sn, uv + d, level(0.0f))\n"
    "      + src.sample(sn, uv + float2(-d.x, d.y), level(0.0f))\n"
    "      + src.sample(sn, uv - d, level(0.0f))\n"
    "      + src.sample(sn, uv + float2(d.x, -d.y), level(0.0f)));\n"
    "  return select(avg, value, abs(value - avg) > float4(0.003f));\n"
    "}\n"
    ;

static int npa_apply_deband(char **stage, int scaling)
{
    const char *fragment = strstr(*stage, "fragment ");
    if (!fragment) return 0;
    NPABuffer shader = {0};
    int ok = npa_append(&shader, *stage, (size_t)(fragment - *stage))
        && (scaling || npa_append(&shader, NPA_PREPASS_VERTEX, strlen(NPA_PREPASS_VERTEX)))
        && npa_append(&shader, NPA_DEBAND_SHADER, strlen(NPA_DEBAND_SHADER))
        && npa_append(&shader, fragment, strlen(fragment));
    if (!ok) { free(shader.data); return 0; }
    free(*stage);
    *stage = shader.data;
    return 1;
}

/* Reads one integer preference. A missing key yields 0, which every caller
 * treats as "off" or "keep the host behaviour". */
static int npa_int_preference(const char *key)
{
    id defaults = ((id (*)(id, SEL))objc_msgSend)(
        (id)objc_getClass("NSUserDefaults"), npa_sel("standardUserDefaults")
    );
    if (!defaults) {
        return 0;
    }
    id value = ((id (*)(id, SEL, id))objc_msgSend)(
        defaults, npa_sel("objectForKey:"),
        ((id (*)(id, SEL, const char *))objc_msgSend)(
            (id)objc_getClass("NSString"), npa_sel("stringWithUTF8String:"), key
        )
    );
    if (!value) {
        return 0;
    }
    return (int)((long (*)(id, SEL))objc_msgSend)(value, npa_sel("integerValue"));
}

/* Zero means the host's bilinear sampling; anything else indexes NPA_KERNELS. */
static int npa_kernel_or_zero(int kernel)
{
    return (kernel > 0 && (size_t)kernel < NPA_KERNEL_COUNT) ? kernel : 0;
}

static int npa_scale_kernel_preference(void)
{
    return npa_kernel_or_zero(npa_int_preference(NPA_PREF_SCALE_KERNEL));
}

/* The upscaling kernel falls back to the downscaling choice, so a single
 * setting still governs both directions until the two are set apart. */
static int npa_scale_kernel_up_preference(void)
{
    const int up = npa_kernel_or_zero(npa_int_preference(NPA_PREF_SCALE_KERNEL_UP));
    return up ? up : npa_scale_kernel_preference();
}

/* Produce linear-light MSL for a floating-point extended-range drawable.
 * A missing anchor fails instead of emitting a shader with mixed encodings. */
static char *npa_rewrite_shader(
    const char *source,
    int transfer,
    int hdr,
    int edr,
    int kernel,
    int kernel_up,
    int antiring_down,
    int antiring_up,
    int antialiasing,
    int debanding
)
{
    char *stage = strdup(source);
    if (!stage) {
        return NULL;
    }
    /* Both the fragment return type and every return value must widen. */
    if (!npa_sub(&stage, "half4", "float4", 1)
        || !npa_sub(&stage, "half3", "float3", 1)) {
        goto fail;
    }
    if (edr) {
        if (hdr) {
            /* The host tone-maps rgb1 only; a 3D return would mix a linear
             * left eye with an encoded right eye, so 3D keeps the original
             * shader. */
            if (strstr(stage, NPA_MATRIX_RGB2)) {
                npa_hdr_log("3D HDR output keeps the tone-mapped shader", transfer);
                goto fail;
            }
            const char *tail = transfer == NPA_TRANSFER_HLG ? NPA_HLG_SCALE : "";
            if (!npa_sub_span(&stage, NPA_TAIL_START, NPA_TAIL_END, tail)) {
                goto fail;
            }
        } else if (!npa_sub(&stage, NPA_MATRIX_RGB1, NPA_LINEAR_RGB1, 1)
                   || !npa_sub(&stage, NPA_MATRIX_RGB2, NPA_LINEAR_RGB2, 0)) {
            goto fail;
        }
    }
    if (kernel > 0
        && !npa_apply_scale(&stage, kernel, kernel_up,
                            antiring_down, antiring_up, antialiasing)) {
        goto fail;
    }
    if (debanding && !npa_apply_deband(&stage, kernel > 0)) goto fail;
    return stage;
fail:
    free(stage);
    return NULL;
}

static int npa_edr_available(void)
{
    Class metadata = objc_getClass("CAEDRMetadata");
    if (!metadata) {
        return 0;
    }
    SEL selector = npa_sel("isAvailable");
    if (!class_respondsToSelector(object_getClass((id)metadata), selector)) {
        return 0;
    }
    return ((BOOL (*)(id, SEL))objc_msgSend)((id)metadata, selector) ? 1 : 0;
}

static id npa_edr_metadata(int transfer)
{
    Class metadata = objc_getClass("CAEDRMetadata");
    if (!metadata) {
        return NULL;
    }
    if (transfer == NPA_TRANSFER_HLG) {
        return ((id (*)(id, SEL))objc_msgSend)((id)metadata, npa_sel("HLGMetadata"));
    }
    if (transfer == NPA_TRANSFER_PQ) {
        return ((id (*)(id, SEL, float, float, float))objc_msgSend)(
            (id)metadata,
            npa_sel("HDR10MetadataWithMinLuminance:maxLuminance:opticalOutputScale:"),
            NPA_EDR_MIN_NITS,
            NPA_EDR_MAX_NITS,
            NPA_EDR_OPTICAL_SCALE
        );
    }
    return NULL;
}

/* Layer properties are UIKit-adjacent state, so they are only ever touched on
 * the main queue. The view is retained for the hop. A negative mode restores
 * the default SDR layer, which is what a shader that keeps the host tone
 * mapping needs. */
static void npa_configure_layer(void *context)
{
    NPALayerContext *config = context;
    id layer = ((id (*)(id, SEL))objc_msgSend)(config->view, npa_sel("metalLayer"));
    if (!layer) {
        npa_hdr_log("MetalVideoView has no metal layer", -1);
        goto done;
    }

    if (config->hdr < 0) {
        ((void (*)(id, SEL, CGColorSpaceRef))objc_msgSend)(
            layer, npa_sel("setColorspace:"), NULL
        );
        ((void (*)(id, SEL, BOOL))objc_msgSend)(
            layer, npa_sel("setWantsExtendedDynamicRangeContent:"), NO
        );
        ((void (*)(id, SEL, id))objc_msgSend)(layer, npa_sel("setEDRMetadata:"), (id)0);
        goto done;
    }

    CGColorSpaceRef space = CGColorSpaceCreateWithName(
        config->hdr ? kCGColorSpaceExtendedLinearITUR_2020
                    : kCGColorSpaceExtendedLinearSRGB
    );
    if (!space) {
        npa_hdr_log("extended linear colour space is unavailable", -1);
        goto done;
    }
    ((void (*)(id, SEL, CGColorSpaceRef))objc_msgSend)(
        layer, npa_sel("setColorspace:"), space
    );
    CGColorSpaceRelease(space);

    /* A previous video may have left HDR metadata on this layer; SDR content
     * must not keep it, or the system tone-maps it as HDR. */
    id metadata = npa_edr_metadata(config->transfer);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(
        layer, npa_sel("setWantsExtendedDynamicRangeContent:"), YES
    );
    ((void (*)(id, SEL, id))objc_msgSend)(layer, npa_sel("setEDRMetadata:"), metadata);
    if (config->hdr && !metadata) {
        npa_hdr_log("no EDR metadata for this transfer function", config->transfer);
    }

done:
    ((void (*)(id, SEL))objc_msgSend)(config->view, npa_sel("release"));
    free(config);
}

static void npa_configure_layer_async(void *renderer, int transfer, int hdr)
{
    id view = *(id *)((char *)renderer + NPA_RENDERER_VIEW);
    if (!view) {
        npa_hdr_log("renderer has no video view yet", -1);
        return;
    }
    NPALayerContext *config = malloc(sizeof(*config));
    if (!config) {
        npa_hdr_log("layer configuration allocation failed", -1);
        return;
    }
    config->view = ((id (*)(id, SEL))objc_msgSend)(view, npa_sel("retain"));
    config->transfer = transfer;
    config->hdr = hdr;
    dispatch_async_f(dispatch_get_main_queue(), config, npa_configure_layer);
}

/* ---- Software upload helpers (high-bit planar & biplanar pass-through) -- */

static int npa_valid_plane_stride(int stride, size_t row_bytes)
{
    if (stride == INT_MIN) {
        return 0;
    }
    int magnitude = stride < 0 ? -stride : stride;
    return (size_t)magnitude >= row_bytes;
}

static inline uint16_t npa_read_u16(const uint8_t *p, int big_endian)
{
    if (big_endian) {
        return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
    }
    return (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
}

static inline uint32_t npa_read_u32(const uint8_t *p, int big_endian)
{
    if (big_endian) {
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
             | ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
    }
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[1] << 8)  | (uint32_t)p[0];
}

static inline uint32_t npa_read_f32_u16(const uint8_t *p, int big_endian)
{
    uint32_t bits = npa_read_u32(p, big_endian);
    float val = 0.0f;
    memcpy(&val, &bits, sizeof(val));
    if (!(val > 0.0f)) return 0u;
    if (val >= 1.0f) return 65535u;
    return (uint32_t)lroundf(val * 65535.0f);
}

static inline uint32_t npa_srgb_encode_u16(float c)
{
    if (!(c > 0.0f)) return 0u;
    if (c >= 1.0f) return 65535u;
    float e = (c <= 0.0031308f) ? (12.92f * c) : (1.055f * powf(c, 1.0f / 2.4f) - 0.055f);
    if (e >= 1.0f) return 65535u;
    return (uint32_t)lroundf(e * 65535.0f);
}

static inline uint16_t npa_full_to_video_y16(uint32_t raw, int depth)
{
    uint32_t maxv = (1u << depth) - 1u;
    if (raw > maxv) raw = maxv;
    return (uint16_t)(4096u + ((uint64_t)raw * 56064u + (maxv >> 1)) / maxv);
}

static inline uint16_t npa_full_to_video_c16(uint32_t raw, int depth)
{
    uint32_t maxv = (1u << depth) - 1u;
    uint32_t mid = 1u << (depth - 1);
    if (raw > maxv) raw = maxv;
    if (raw <= mid) {
        return (uint16_t)(32768u - ((uint64_t)(mid - raw) * 28672u + (mid >> 1)) / mid);
    }
    uint32_t span = maxv - mid;
    return (uint16_t)(32768u + ((uint64_t)(raw - mid) * 28672u + (span >> 1)) / span);
}

static inline uint32_t npa_norm_rgb16(uint32_t raw, int depth)
{
    if (depth == 16) return raw > 65535u ? 65535u : raw;
    if (depth == 8) return (raw & 0xFFu) * 257u;
    uint32_t maxv = (1u << depth) - 1u;
    if (raw > maxv) raw = maxv;
    return (uint32_t)(((uint64_t)raw * 65535u + (maxv >> 1)) / maxv);
}

static inline void npa_rgb_to_ycbcr16(uint32_t r, uint32_t g, uint32_t b,
                                    uint16_t *out_y, uint16_t *out_cb, uint16_t *out_cr)
{
    int64_t y = 4096 + (11919 * (int64_t)r + 40097 * (int64_t)g + 4048 * (int64_t)b + 32767) / 65535;
    int64_t cb = 32768 + (-6570 * (int64_t)r - 22102 * (int64_t)g + 28672 * (int64_t)b) / 65535;
    int64_t cr = 32768 + (28672 * (int64_t)r - 26042 * (int64_t)g - 2630 * (int64_t)b) / 65535;
    *out_y = (uint16_t)(y < 4096 ? 4096 : (y > 60160 ? 60160 : y));
    *out_cb = (uint16_t)(cb < 4096 ? 4096 : (cb > 61440 ? 61440 : cb));
    *out_cr = (uint16_t)(cr < 4096 ? 4096 : (cr > 61440 ? 61440 : cr));
}

static void npa_release(void *object);

static void npa_replace_slot(id *slot, id value)
{
    id old = *slot;
    if (old == value) {
        return;
    }
    *slot = value;
    npa_release(old);
}

static id npa_ensure_texture(id device, id *slot, int *created,
                             unsigned long format, int width, int height,
                             int force_realloc)
{
    *created = 0;
    id current = *slot;
    if (!force_realloc && current) {
        unsigned long cw = ((unsigned long (*)(id, SEL))objc_msgSend)(current, npa_sel("width"));
        unsigned long ch = ((unsigned long (*)(id, SEL))objc_msgSend)(current, npa_sel("height"));
        unsigned long cf = ((unsigned long (*)(id, SEL))objc_msgSend)(current, npa_sel("pixelFormat"));
        if (cw == (unsigned long)width && ch == (unsigned long)height && cf == format) {
            return current;
        }
    }
    void *pool = objc_autoreleasePoolPush();
    id desc = ((id (*)(id, SEL, unsigned long, unsigned long, unsigned long, BOOL))objc_msgSend)(
        (id)objc_getClass("MTLTextureDescriptor"),
        npa_sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
        format, (unsigned long)width, (unsigned long)height, NO
    );
    if (!desc) {
        objc_autoreleasePoolPop(pool);
        return NULL;
    }
    ((void (*)(id, SEL, unsigned long))objc_msgSend)(desc, npa_sel("setUsage:"), NPA_MTL_TEX_USAGE_SHADER_READ);
    id tex = ((id (*)(id, SEL, id))objc_msgSend)(device, npa_sel("newTextureWithDescriptor:"), desc);
    objc_autoreleasePoolPop(pool);
    if (!tex) {
        return NULL;
    }
    npa_replace_slot(slot, tex);
    *created = 1;
    return tex;
}

typedef struct {
    struct { unsigned long x, y, z; } origin;
    struct { unsigned long width, height, depth; } size;
} NPAMTLRegion;

static void npa_tex_replace_rows(id tex, int y, int width, int rows,
                                 const void *bytes, unsigned long bytes_per_row)
{
    NPAMTLRegion region = {{0UL, (unsigned long)y, 0UL}, {(unsigned long)width, (unsigned long)rows, 1UL}};
    ((void (*)(id, SEL, NPAMTLRegion, unsigned long, const void *, unsigned long))objc_msgSend)(
        tex, npa_sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
        region, 0UL, bytes, bytes_per_row
    );
}

static int npa_upload_single_plane(id tex, const uint8_t *src, int stride,
                                   int width, int height, int depth, int shift_in,
                                   int big_endian, int full_range, int is_chroma,
                                   int is_biplanar_chroma, int swap_uv,
                                   int dst_is_16bit, int src_sample_step)
{
    int comps = is_biplanar_chroma ? 2 : 1;
    int src_bpp = src_sample_step > 0 ? src_sample_step : (depth > 8 ? 2 : 1) * comps;
    size_t src_row_bytes = (size_t)width * (size_t)src_bpp;
    if (!src || !npa_valid_plane_stride(stride, src_row_bytes)) {
        return 0;
    }
    int need_convert = (stride < 0) || big_endian || full_range || swap_uv
        || (src_sample_step > 0 && src_sample_step != (depth > 8 ? 2 : 1))
        || (depth > 8 && ((16 - depth) != shift_in))
        || (depth == 8 && dst_is_16bit);
    if (!need_convert) {
        npa_tex_replace_rows(tex, 0, width, height, src, (unsigned long)stride);
        return 1;
    }

    size_t dst_bpp = (dst_is_16bit ? 2U : 1U) * (size_t)comps;
    size_t dst_row_bytes = (size_t)width * dst_bpp;
    int strip_h = height < NPA_STRIP_ROWS ? height : NPA_STRIP_ROWS;
    uint8_t *strip = malloc(dst_row_bytes * (size_t)strip_h);
    if (!strip) {
        return 0;
    }
    int shift_out = depth < 16 ? (16 - depth) : 0;
    uint32_t mask = depth < 32 ? ((1u << depth) - 1u) : 0xFFFFFFFFu;
    for (int y0 = 0; y0 < height; y0 += strip_h) {
        int nh = height - y0 < strip_h ? height - y0 : strip_h;
        for (int r = 0; r < nh; r++) {
            const uint8_t *sp = src + (ptrdiff_t)(y0 + r) * (ptrdiff_t)stride;
            uint8_t *dp = strip + (size_t)r * dst_row_bytes;
            if (!dst_is_16bit) {
                if (is_biplanar_chroma && swap_uv) {
                    for (int x = 0; x < width; x++) {
                        dp[x * 2] = sp[x * 2 + 1];
                        dp[x * 2 + 1] = sp[x * 2];
                    }
                } else if (src_sample_step > 1 && comps == 1) {
                    for (int x = 0; x < width; x++) {
                        dp[x] = sp[(size_t)x * (size_t)src_sample_step];
                    }
                } else {
                    memcpy(dp, sp, dst_row_bytes);
                }
            } else {
                uint16_t *dp16 = (uint16_t *)dp;
                if (depth == 32 && !is_biplanar_chroma) {
                    for (int x = 0; x < width; x++) {
                        uint32_t s = npa_read_f32_u16(sp + (size_t)x * 4U, big_endian);
                        dp16[x] = full_range
                            ? (is_chroma ? npa_full_to_video_c16(s, 16) : npa_full_to_video_y16(s, 16))
                            : (uint16_t)s;
                    }
                } else if (depth == 8) {
                    if (is_biplanar_chroma) {
                        for (int x = 0; x < width; x++) {
                            uint32_t u = sp[x * 2 + (swap_uv ? 1 : 0)];
                            uint32_t v = sp[x * 2 + (swap_uv ? 0 : 1)];
                            dp16[x * 2] = full_range ? npa_full_to_video_c16(u, 8) : (uint16_t)(u << 8);
                            dp16[x * 2 + 1] = full_range ? npa_full_to_video_c16(v, 8) : (uint16_t)(v << 8);
                        }
                    } else {
                        size_t step = src_sample_step > 0 ? (size_t)src_sample_step : 1U;
                        for (int x = 0; x < width; x++) {
                            uint32_t s = sp[(size_t)x * step];
                            dp16[x] = full_range
                                ? (is_chroma ? npa_full_to_video_c16(s, 8) : npa_full_to_video_y16(s, 8))
                                : (uint16_t)(s << 8);
                        }
                    }
                } else if (is_biplanar_chroma) {
                    for (int x = 0; x < width; x++) {
                        uint32_t u = (npa_read_u16(sp + x * 4 + (swap_uv ? 2 : 0), big_endian) >> shift_in) & mask;
                        uint32_t v = (npa_read_u16(sp + x * 4 + (swap_uv ? 0 : 2), big_endian) >> shift_in) & mask;
                        dp16[x * 2] = full_range ? npa_full_to_video_c16(u, depth) : (uint16_t)(u << shift_out);
                        dp16[x * 2 + 1] = full_range ? npa_full_to_video_c16(v, depth) : (uint16_t)(v << shift_out);
                    }
                } else {
                    size_t step = src_sample_step > 0 ? (size_t)src_sample_step : 2U;
                    for (int x = 0; x < width; x++) {
                        uint32_t s = (npa_read_u16(sp + (size_t)x * step, big_endian) >> shift_in) & mask;
                        dp16[x] = full_range
                            ? (is_chroma ? npa_full_to_video_c16(s, depth) : npa_full_to_video_y16(s, depth))
                            : (uint16_t)(s << shift_out);
                    }
                }
            }
        }
        npa_tex_replace_rows(tex, y0, width, nh, strip, (unsigned long)dst_row_bytes);
    }
    free(strip);
    return 1;
}

static int npa_upload_packed_422(id tex_y, id tex_cb, id tex_cr,
                                 const NPAFramePlanes *planes, int width, int height,
                                 const NPASwFormatInfo *fmt, int full_range)
{
    int cw = (width + 1) >> 1;
    size_t src_row_bytes = (size_t)cw * (size_t)fmt->sample_step;
    if (!planes->data[0] || !npa_valid_plane_stride(planes->linesize[0], src_row_bytes)) {
        return 0;
    }
    int strip_h = height < NPA_STRIP_ROWS ? height : NPA_STRIP_ROWS;
    uint16_t *sy = malloc((size_t)width * 2U * (size_t)strip_h);
    uint16_t *su = malloc((size_t)cw * 2U * (size_t)strip_h);
    uint16_t *sv = malloc((size_t)cw * 2U * (size_t)strip_h);
    if (!sy || !su || !sv) {
        free(sy); free(su); free(sv);
        return 0;
    }
    for (int y0 = 0; y0 < height; y0 += strip_h) {
        int nh = height - y0 < strip_h ? height - y0 : strip_h;
        for (int r = 0; r < nh; r++) {
            const uint8_t *sp = planes->data[0] + (ptrdiff_t)(y0 + r) * (ptrdiff_t)planes->linesize[0];
            uint16_t *dy = sy + (size_t)r * (size_t)width;
            uint16_t *du = su + (size_t)r * (size_t)cw;
            uint16_t *dv = sv + (size_t)r * (size_t)cw;
            for (int pair = 0; pair < cw; pair++) {
                uint32_t y_a, y_b, u, v;
                if (fmt->layout == NPA_PACK_Y210) {
                    const uint8_t *p = sp + (size_t)pair * 8U;
                    y_a = (npa_read_u16(p + 0, fmt->big_endian) >> 6) & 0x3FFu;
                    u   = (npa_read_u16(p + 2, fmt->big_endian) >> 6) & 0x3FFu;
                    y_b = (npa_read_u16(p + 4, fmt->big_endian) >> 6) & 0x3FFu;
                    v   = (npa_read_u16(p + 6, fmt->big_endian) >> 6) & 0x3FFu;
                    dy[pair * 2] = full_range ? npa_full_to_video_y16(y_a, 10) : (uint16_t)(y_a << 6);
                    if (pair * 2 + 1 < width) {
                        dy[pair * 2 + 1] = full_range ? npa_full_to_video_y16(y_b, 10) : (uint16_t)(y_b << 6);
                    }
                    du[pair] = full_range ? npa_full_to_video_c16(u, 10) : (uint16_t)(u << 6);
                    dv[pair] = full_range ? npa_full_to_video_c16(v, 10) : (uint16_t)(v << 6);
                } else {
                    const uint8_t *p = sp + (size_t)pair * 4U;
                    if (fmt->layout == NPA_PACK_UYVY422) {
                        u = p[0]; y_a = p[1]; v = p[2]; y_b = p[3];
                    } else if (fmt->layout == NPA_PACK_YVYU422) {
                        y_a = p[0]; v = p[1]; y_b = p[2]; u = p[3];
                    } else {
                        y_a = p[0]; u = p[1]; y_b = p[2]; v = p[3];
                    }
                    dy[pair * 2] = full_range ? npa_full_to_video_y16(y_a, 8) : (uint16_t)(y_a << 8);
                    if (pair * 2 + 1 < width) {
                        dy[pair * 2 + 1] = full_range ? npa_full_to_video_y16(y_b, 8) : (uint16_t)(y_b << 8);
                    }
                    du[pair] = full_range ? npa_full_to_video_c16(u, 8) : (uint16_t)(u << 8);
                    dv[pair] = full_range ? npa_full_to_video_c16(v, 8) : (uint16_t)(v << 8);
                }
            }
        }
        npa_tex_replace_rows(tex_y, y0, width, nh, sy, (unsigned long)((size_t)width * 2U));
        npa_tex_replace_rows(tex_cb, y0, cw, nh, su, (unsigned long)((size_t)cw * 2U));
        npa_tex_replace_rows(tex_cr, y0, cw, nh, sv, (unsigned long)((size_t)cw * 2U));
    }
    free(sy); free(su); free(sv);
    return 1;
}

static int npa_upload_rgb_to_planar16(id tex_y, id tex_cb, id tex_cr,
                                      const NPAFramePlanes *planes, int width, int height,
                                      const NPASwFormatInfo *fmt)
{
    size_t row_bytes = (size_t)width * (size_t)fmt->sample_step;
    if (fmt->kind == NPA_SW_KIND_RGB_PLANAR) {
        if (!planes->data[0] || !planes->data[1] || !planes->data[2]
            || !npa_valid_plane_stride(planes->linesize[0], row_bytes)
            || !npa_valid_plane_stride(planes->linesize[1], row_bytes)
            || !npa_valid_plane_stride(planes->linesize[2], row_bytes)) {
            return 0;
        }
    } else if (!planes->data[0] || !npa_valid_plane_stride(planes->linesize[0], row_bytes)) {
        return 0;
    }

    int strip_h = height < NPA_STRIP_ROWS ? height : NPA_STRIP_ROWS;
    size_t plane_strip = (size_t)width * 2U * (size_t)strip_h;
    uint16_t *sy = malloc(plane_strip);
    uint16_t *su = malloc(plane_strip);
    uint16_t *sv = malloc(plane_strip);
    if (!sy || !su || !sv) {
        free(sy); free(su); free(sv);
        return 0;
    }
    uint32_t mask = fmt->depth < 32 ? ((1u << fmt->depth) - 1u) : 0xFFFFFFFFu;
    for (int y0 = 0; y0 < height; y0 += strip_h) {
        int nh = height - y0 < strip_h ? height - y0 : strip_h;
        for (int r = 0; r < nh; r++) {
            int row = y0 + r;
            uint16_t *dy = sy + (size_t)r * (size_t)width;
            uint16_t *du = su + (size_t)r * (size_t)width;
            uint16_t *dv = sv + (size_t)r * (size_t)width;
            if (fmt->kind == NPA_SW_KIND_RGB_PLANAR) {
                const uint8_t *pg = planes->data[0] + (ptrdiff_t)row * (ptrdiff_t)planes->linesize[0];
                const uint8_t *pb = planes->data[1] + (ptrdiff_t)row * (ptrdiff_t)planes->linesize[1];
                const uint8_t *pr = planes->data[2] + (ptrdiff_t)row * (ptrdiff_t)planes->linesize[2];
                for (int x = 0; x < width; x++) {
                    uint32_t rv, gv, bv;
                    if (fmt->depth == 32) {
                        gv = npa_read_f32_u16(pg + (size_t)x * 4U, fmt->big_endian);
                        bv = npa_read_f32_u16(pb + (size_t)x * 4U, fmt->big_endian);
                        rv = npa_read_f32_u16(pr + (size_t)x * 4U, fmt->big_endian);
                    } else if (fmt->depth == 8) {
                        gv = npa_norm_rgb16(pg[x], 8);
                        bv = npa_norm_rgb16(pb[x], 8);
                        rv = npa_norm_rgb16(pr[x], 8);
                    } else {
                        gv = npa_norm_rgb16(npa_read_u16(pg + x * 2, fmt->big_endian) & mask, fmt->depth);
                        bv = npa_norm_rgb16(npa_read_u16(pb + x * 2, fmt->big_endian) & mask, fmt->depth);
                        rv = npa_norm_rgb16(npa_read_u16(pr + x * 2, fmt->big_endian) & mask, fmt->depth);
                    }
                    npa_rgb_to_ycbcr16(rv, gv, bv, &dy[x], &du[x], &dv[x]);
                }
            } else {
                const uint8_t *sp = planes->data[0] + (ptrdiff_t)row * (ptrdiff_t)planes->linesize[0];
                for (int x = 0; x < width; x++) {
                    const uint8_t *p = sp + (size_t)x * (size_t)fmt->sample_step;
                    uint32_t rv = 0, gv = 0, bv = 0;
                    switch (fmt->layout) {
                    case NPA_RGB_24:  rv = p[0] * 257u; gv = p[1] * 257u; bv = p[2] * 257u; break;
                    case NPA_BGR_24:  bv = p[0] * 257u; gv = p[1] * 257u; rv = p[2] * 257u; break;
                    case NPA_ARGB_32: rv = p[1] * 257u; gv = p[2] * 257u; bv = p[3] * 257u; break;
                    case NPA_RGBA_32: rv = p[0] * 257u; gv = p[1] * 257u; bv = p[2] * 257u; break;
                    case NPA_ABGR_32: bv = p[1] * 257u; gv = p[2] * 257u; rv = p[3] * 257u; break;
                    case NPA_BGRA_32: bv = p[0] * 257u; gv = p[1] * 257u; rv = p[2] * 257u; break;
                    case NPA_RGB_48:
                    case NPA_RGBA_64:
                        rv = npa_read_u16(p + 0, fmt->big_endian);
                        gv = npa_read_u16(p + 2, fmt->big_endian);
                        bv = npa_read_u16(p + 4, fmt->big_endian);
                        break;
                    case NPA_BGR_48:
                    case NPA_BGRA_64:
                        bv = npa_read_u16(p + 0, fmt->big_endian);
                        gv = npa_read_u16(p + 2, fmt->big_endian);
                        rv = npa_read_u16(p + 4, fmt->big_endian);
                        break;
                    case NPA_RGB_565: {
                        uint16_t v = npa_read_u16(p, fmt->big_endian);
                        rv = npa_norm_rgb16((v >> 11) & 0x1Fu, 5);
                        gv = npa_norm_rgb16((v >> 5)  & 0x3Fu, 6);
                        bv = npa_norm_rgb16(v & 0x1Fu, 5);
                        break;
                    }
                    case NPA_BGR_565: {
                        uint16_t v = npa_read_u16(p, fmt->big_endian);
                        bv = npa_norm_rgb16((v >> 11) & 0x1Fu, 5);
                        gv = npa_norm_rgb16((v >> 5)  & 0x3Fu, 6);
                        rv = npa_norm_rgb16(v & 0x1Fu, 5);
                        break;
                    }
                    case NPA_RGB_555: {
                        uint16_t v = npa_read_u16(p, fmt->big_endian);
                        rv = npa_norm_rgb16((v >> 10) & 0x1Fu, 5);
                        gv = npa_norm_rgb16((v >> 5)  & 0x1Fu, 5);
                        bv = npa_norm_rgb16(v & 0x1Fu, 5);
                        break;
                    }
                    case NPA_BGR_555: {
                        uint16_t v = npa_read_u16(p, fmt->big_endian);
                        bv = npa_norm_rgb16((v >> 10) & 0x1Fu, 5);
                        gv = npa_norm_rgb16((v >> 5)  & 0x1Fu, 5);
                        rv = npa_norm_rgb16(v & 0x1Fu, 5);
                        break;
                    }
                    case NPA_RGB_444: {
                        uint16_t v = npa_read_u16(p, fmt->big_endian);
                        rv = npa_norm_rgb16((v >> 8) & 0x0Fu, 4);
                        gv = npa_norm_rgb16((v >> 4) & 0x0Fu, 4);
                        bv = npa_norm_rgb16(v & 0x0Fu, 4);
                        break;
                    }
                    case NPA_BGR_444: {
                        uint16_t v = npa_read_u16(p, fmt->big_endian);
                        bv = npa_norm_rgb16((v >> 8) & 0x0Fu, 4);
                        gv = npa_norm_rgb16((v >> 4) & 0x0Fu, 4);
                        rv = npa_norm_rgb16(v & 0x0Fu, 4);
                        break;
                    }
                    case NPA_X2RGB10: {
                        uint32_t v = npa_read_u32(p, fmt->big_endian);
                        rv = npa_norm_rgb16((v >> 20) & 0x3FFu, 10);
                        gv = npa_norm_rgb16((v >> 10) & 0x3FFu, 10);
                        bv = npa_norm_rgb16(v & 0x3FFu, 10);
                        break;
                    }
                    case NPA_XYZ12: {
                        float x_lin = powf((float)((npa_read_u16(p + 0, fmt->big_endian) >> 4) & 0xFFFu) / 4095.0f, 2.6f);
                        float y_lin = powf((float)((npa_read_u16(p + 2, fmt->big_endian) >> 4) & 0xFFFu) / 4095.0f, 2.6f);
                        float z_lin = powf((float)((npa_read_u16(p + 4, fmt->big_endian) >> 4) & 0xFFFu) / 4095.0f, 2.6f);
                        rv = npa_srgb_encode_u16( 3.2404542f * x_lin - 1.5371385f * y_lin - 0.4985314f * z_lin);
                        gv = npa_srgb_encode_u16(-0.9692660f * x_lin + 1.8760108f * y_lin + 0.0415560f * z_lin);
                        bv = npa_srgb_encode_u16( 0.0556434f * x_lin - 0.2040259f * y_lin + 1.0572252f * z_lin);
                        break;
                    }
                    default: break;
                    }
                    npa_rgb_to_ycbcr16(rv, gv, bv, &dy[x], &du[x], &dv[x]);
                }
            }
        }
        unsigned long bpr = (unsigned long)((size_t)width * 2U);
        npa_tex_replace_rows(tex_y, y0, width, nh, sy, bpr);
        npa_tex_replace_rows(tex_cb, y0, width, nh, su, bpr);
        npa_tex_replace_rows(tex_cr, y0, width, nh, sv, bpr);
    }
    free(sy); free(su); free(sv);
    return 1;
}

static int npa_upload_pal8_to_planar16(id tex_y, id tex_cb, id tex_cr,
                                       const NPAFramePlanes *planes, int width, int height)
{
    if (!planes->data[0] || !planes->data[1]
        || !npa_valid_plane_stride(planes->linesize[0], (size_t)width)) {
        return 0;
    }
    int strip_h = height < NPA_STRIP_ROWS ? height : NPA_STRIP_ROWS;
    size_t plane_strip = (size_t)width * 2U * (size_t)strip_h;
    uint16_t *sy = malloc(plane_strip);
    uint16_t *su = malloc(plane_strip);
    uint16_t *sv = malloc(plane_strip);
    if (!sy || !su || !sv) {
        free(sy); free(su); free(sv);
        return 0;
    }
    for (int y0 = 0; y0 < height; y0 += strip_h) {
        int nh = height - y0 < strip_h ? height - y0 : strip_h;
        for (int r = 0; r < nh; r++) {
            const uint8_t *sp = planes->data[0] + (ptrdiff_t)(y0 + r) * (ptrdiff_t)planes->linesize[0];
            uint16_t *dy = sy + (size_t)r * (size_t)width;
            uint16_t *du = su + (size_t)r * (size_t)width;
            uint16_t *dv = sv + (size_t)r * (size_t)width;
            for (int x = 0; x < width; x++) {
                uint32_t pal = 0;
                memcpy(&pal, planes->data[1] + (size_t)sp[x] * 4U, sizeof(pal));
                npa_rgb_to_ycbcr16(((pal >> 16) & 0xFFu) * 257u,
                                   ((pal >> 8)  & 0xFFu) * 257u,
                                   (pal & 0xFFu) * 257u,
                                   &dy[x], &du[x], &dv[x]);
            }
        }
        unsigned long bpr = (unsigned long)((size_t)width * 2U);
        npa_tex_replace_rows(tex_y, y0, width, nh, sy, bpr);
        npa_tex_replace_rows(tex_cb, y0, width, nh, su, bpr);
        npa_tex_replace_rows(tex_cr, y0, width, nh, sv, bpr);
    }
    free(sy); free(su); free(sv);
    return 1;
}

static int npa_upload_ayuv64_to_planar16(id tex_y, id tex_cb, id tex_cr,
                                         const NPAFramePlanes *planes, int width, int height,
                                         int big_endian, int full_range)
{
    if (!planes->data[0] || !npa_valid_plane_stride(planes->linesize[0], (size_t)width * 8U)) {
        return 0;
    }
    int strip_h = height < NPA_STRIP_ROWS ? height : NPA_STRIP_ROWS;
    size_t plane_strip = (size_t)width * 2U * (size_t)strip_h;
    uint16_t *sy = malloc(plane_strip);
    uint16_t *su = malloc(plane_strip);
    uint16_t *sv = malloc(plane_strip);
    if (!sy || !su || !sv) {
        free(sy); free(su); free(sv);
        return 0;
    }
    for (int y0 = 0; y0 < height; y0 += strip_h) {
        int nh = height - y0 < strip_h ? height - y0 : strip_h;
        for (int r = 0; r < nh; r++) {
            const uint8_t *sp = planes->data[0] + (ptrdiff_t)(y0 + r) * (ptrdiff_t)planes->linesize[0];
            uint16_t *dy = sy + (size_t)r * (size_t)width;
            uint16_t *du = su + (size_t)r * (size_t)width;
            uint16_t *dv = sv + (size_t)r * (size_t)width;
            for (int x = 0; x < width; x++) {
                const uint8_t *p = sp + (size_t)x * 8U;
                uint32_t yv = npa_read_u16(p + 2, big_endian);
                uint32_t uv = npa_read_u16(p + 4, big_endian);
                uint32_t vv = npa_read_u16(p + 6, big_endian);
                dy[x] = full_range ? npa_full_to_video_y16(yv, 16) : (uint16_t)yv;
                du[x] = full_range ? npa_full_to_video_c16(uv, 16) : (uint16_t)uv;
                dv[x] = full_range ? npa_full_to_video_c16(vv, 16) : (uint16_t)vv;
            }
        }
        unsigned long bpr = (unsigned long)((size_t)width * 2U);
        npa_tex_replace_rows(tex_y, y0, width, nh, sy, bpr);
        npa_tex_replace_rows(tex_cb, y0, width, nh, su, bpr);
        npa_tex_replace_rows(tex_cr, y0, width, nh, sv, bpr);
    }
    free(sy); free(su); free(sv);
    return 1;
}

static int npa_upload_sws_fallback(id device, id *slot_y, id *slot_cbcr, id *slot_cb, id *slot_cr,
                                   const NPAFramePlanes *planes, int width, int height,
                                   int pix_fmt, int force_realloc)
{
    NPASwsGetCachedContextFn sws_get = NULL;
    NPASwsScaleFn sws_scale = NULL;
    NPASwsFreeContextFn sws_free = NULL;
    if (!npa_resolve_sws(&sws_get, &sws_scale, &sws_free)) {
        return 0;
    }
    int cw = (width + 1) >> 1;
    int ch = (height + 1) >> 1;
    void *ctx = sws_get(NULL, width, height, pix_fmt, width, height, 0, 2 /* SWS_BILINEAR */, NULL, NULL, NULL);
    if (!ctx) {
        return 0;
    }
    uint8_t *dy = malloc((size_t)width * (size_t)height);
    uint8_t *du = malloc((size_t)cw * (size_t)ch);
    uint8_t *dv = malloc((size_t)cw * (size_t)ch);
    if (!dy || !du || !dv) {
        free(dy); free(du); free(dv);
        sws_free(ctx);
        return 0;
    }
    const uint8_t *const src_slice[4] = { planes->data[0], planes->data[1], planes->data[2], planes->data[3] };
    uint8_t *const dst_slice[4] = { dy, du, dv, NULL };
    const int dst_stride[4] = { width, cw, cw, 0 };
    int scaled = sws_scale(ctx, src_slice, planes->linesize, 0, height, dst_slice, dst_stride);
    sws_free(ctx);
    int ok = 0;
    if (scaled > 0) {
        int created = 0;
        id ty = npa_ensure_texture(device, slot_y, &created, NPA_MTL_R8_UNORM, width, height, force_realloc);
        id tu = npa_ensure_texture(device, slot_cb, &created, NPA_MTL_R8_UNORM, cw, ch, force_realloc);
        id tv = npa_ensure_texture(device, slot_cr, &created, NPA_MTL_R8_UNORM, cw, ch, force_realloc);
        npa_replace_slot(slot_cbcr, NULL);
        if (ty && tu && tv) {
            npa_tex_replace_rows(ty, 0, width, height, dy, (unsigned long)width);
            npa_tex_replace_rows(tu, 0, cw, ch, du, (unsigned long)cw);
            npa_tex_replace_rows(tv, 0, cw, ch, dv, (unsigned long)cw);
            ok = 1;
        }
    }
    free(dy); free(du); free(dv);
    return ok;
}

/* ---- Separable pre-pass -------------------------------------------------
 *
 * A separable kernel filters one axis into an intermediate and the other axis
 * into the drawable. The intermediate keeps the source plane layout (Y plus
 * one chroma plane) and the source pixel format unless Debanding promotes it to 16-bit UNorm.
 * An optional source-sized Debanding stage precedes horizontal scaling in the
 * same command buffer. UNorm intermediates retain the source precision and
 * clamp out-of-range values; they are not lossless for negative-lobe filters.
 *
 * The pre-pass runs as its own command buffer on the renderer's queue, which
 * Metal executes in submission order, so the draw that follows sees a finished
 * intermediate without an extra wait.
 *
 * State is keyed on the renderer and rebuilt whenever a size, format or
 * library changes. The host rebuilds its library on every pixel-format change,
 * so the cached pipeline is dropped by comparing the library pointer. */

typedef struct {
    void *renderer;
    id library;
    int active;
    id pipeline[2][3];
    uint64_t pipeline_format[2][3];
    id plane[3];
    id deband_plane[3];
    id color_control;
    uint32_t frame;
    int plane_count;
} NPAPrepass;

/* The scratch cache and private snapshot form one draw transaction. Separate
 * renderer display-link threads can overlap during startup/video handoff.
 * Lock order is strictly: npa_prepass_mutex -> renderer+0x270 mutex. */
typedef struct {
    void *renderer;
    int host_shader_seen;
    int pending_host_compile;
    id host_before_library;      /* pointer comparison only, never dereferenced */
    id host_compiled_library;    /* retained snapshot of last compiled host library */
    int host_compiled_valid;
    int host_compiled_transfer;
    int host_compiled_hdr;
    int host_compiled_mode;
    int host_compiled_deint;
    NPAPrefs host_compiled_prefs;

    id override_library;         /* owned (+1) */
    id override_pipeline;        /* owned (+1) */
    int override_attempted;
    int override_ok;
    int override_transfer;
    int override_hdr;            /* -1 = SDR fallback, 0 = ext sRGB, 1 = HDR */
    int override_mode;
    int override_deint;
    NPAPrefs override_prefs;

    id applied_view;             /* pointer comparison only, never dereferenced */
    int applied_valid;
    int applied_transfer;
    int applied_hdr;

    int prefs_cached;
    uint64_t prefs_gen;
    NPAPrefs prefs;
} NPAPipelineState;

static pthread_mutex_t npa_prepass_mutex = PTHREAD_MUTEX_INITIALIZER;
static NPAPrepass npa_prepass;
static NPAPipelineState npa_pipe_state;

static pthread_once_t npa_observer_once = PTHREAD_ONCE_INIT;
static atomic_uint_fast64_t npa_prefs_gen;
static atomic_int npa_purge_pending;
static atomic_uintptr_t npa_purge_renderer;
static atomic_int npa_logged_non_yuv;
static id npa_observer_instance;
static Class npa_sentinel_class;
static char npa_sentinel_key;

static id npa_msg_id(id object, const char *selector)
{
    return ((id (*)(id, SEL))objc_msgSend)(object, npa_sel(selector));
}

static void npa_release(void *object)
{
    if (object) {
        ((void (*)(id, SEL))objc_msgSend)((id)object, npa_sel("release"));
    }
}

static NPAPrefs npa_read_preferences(void)
{
    NPAPrefs prefs;
    prefs.debanding = npa_int_preference(NPA_PREF_DEBAND) != 0;
    prefs.kernel = npa_scale_kernel_preference();
    prefs.kernel_up = npa_scale_kernel_up_preference();
    prefs.antiring_down = npa_int_preference(NPA_PREF_ANTIRING) != 0;
    prefs.antiring_up = npa_int_preference(NPA_PREF_ANTIRING_UP) != 0;
    prefs.antialiasing = npa_int_preference(NPA_PREF_ANTIALIASING);
    prefs.edr = npa_edr_available();
    return prefs;
}

static int npa_prefs_equal(const NPAPrefs *a, const NPAPrefs *b)
{
    return a->debanding == b->debanding
        && a->kernel == b->kernel
        && a->kernel_up == b->kernel_up
        && a->antiring_down == b->antiring_down
        && a->antiring_up == b->antiring_up
        && a->antialiasing == b->antialiasing
        && a->edr == b->edr;
}

static void npa_prepass_reset(NPAPrepass *state)
{
    for (int index = 0; index < 3; index++) {
        for (int stage = 0; stage < 2; stage++) {
            npa_release(state->pipeline[stage][index]);
            state->pipeline[stage][index] = NULL;
        }
        npa_release(state->plane[index]);
        npa_release(state->deband_plane[index]);
        state->plane[index] = NULL;
        state->deband_plane[index] = NULL;
    }
    npa_release(state->color_control);
    state->color_control = NULL;
    state->plane_count = 0;
}

static void npa_prepass_release(NPAPrepass *state)
{
    npa_prepass_reset(state);
    npa_release(state->library);
    state->library = NULL;
    state->renderer = NULL;
    state->active = 0;
    state->frame = 0;
}

static void npa_pipe_release_override(NPAPipelineState *state)
{
    npa_release(state->override_library);
    npa_release(state->override_pipeline);
    state->override_library = NULL;
    state->override_pipeline = NULL;
    state->override_attempted = 0;
    state->override_ok = 0;
}

static void npa_pipe_reset(NPAPipelineState *state)
{
    npa_pipe_release_override(state);
    npa_release(state->host_compiled_library);
    memset(state, 0, sizeof(*state));
}

/* Non-blocking purge safe to call from main-queue notifications and view
 * dealloc: avoids AB-BA deadlock with IOSDisplayLink holding npa_prepass_mutex. */
static void npa_request_cache_purge(void *only_if_renderer)
{
    if (pthread_mutex_trylock(&npa_prepass_mutex) == 0) {
        if (!only_if_renderer || npa_prepass.renderer == only_if_renderer) {
            npa_prepass_release(&npa_prepass);
        }
        if (!only_if_renderer) {
            npa_pipe_release_override(&npa_pipe_state);
        } else if (npa_pipe_state.renderer == only_if_renderer) {
            npa_pipe_reset(&npa_pipe_state);
        }
        pthread_mutex_unlock(&npa_prepass_mutex);
        return;
    }
    if (!only_if_renderer) {
        atomic_store_explicit(&npa_purge_pending, 2, memory_order_release);
        return;
    }
    uintptr_t prev = atomic_exchange_explicit(
        &npa_purge_renderer, (uintptr_t)only_if_renderer, memory_order_acq_rel
    );
    if (prev && prev != (uintptr_t)only_if_renderer) {
        atomic_store_explicit(&npa_purge_pending, 2, memory_order_release);
    } else {
        int expected = 0;
        atomic_compare_exchange_strong_explicit(
            &npa_purge_pending, &expected, 1, memory_order_acq_rel, memory_order_relaxed
        );
    }
}

static void npa_drain_pending_purge_locked(void)
{
    int mode = atomic_exchange_explicit(&npa_purge_pending, 0, memory_order_acq_rel);
    if (mode == 2) {
        atomic_store_explicit(&npa_purge_renderer, 0, memory_order_release);
        npa_prepass_release(&npa_prepass);
        npa_pipe_release_override(&npa_pipe_state);
    } else if (mode == 1) {
        void *target = (void *)atomic_exchange_explicit(&npa_purge_renderer, 0, memory_order_acq_rel);
        if (target && npa_prepass.renderer == target) {
            npa_prepass_release(&npa_prepass);
        }
        if (target && npa_pipe_state.renderer == target) {
            npa_pipe_reset(&npa_pipe_state);
        }
    }
}

static void npa_unlock_recheck_purge(void)
{
    pthread_mutex_unlock(&npa_prepass_mutex);
    if (atomic_load_explicit(&npa_purge_pending, memory_order_acquire) != 0
        && pthread_mutex_trylock(&npa_prepass_mutex) == 0) {
        npa_drain_pending_purge_locked();
        pthread_mutex_unlock(&npa_prepass_mutex);
    }
}

static void npa_obs_defaults_changed(id self, SEL _cmd, id note)
{
    (void)self; (void)_cmd; (void)note;
    atomic_fetch_add_explicit(&npa_prefs_gen, 1, memory_order_release);
}

static void npa_obs_cache_purge(id self, SEL _cmd, id note)
{
    (void)self; (void)_cmd; (void)note;
    npa_request_cache_purge(NULL);
}

static void npa_sentinel_dealloc(id self, SEL _cmd)
{
    (void)_cmd;
    Ivar iv = class_getInstanceVariable(object_getClass(self), "_renderer");
    void *renderer = iv ? *(void **)((char *)self + ivar_getOffset(iv)) : NULL;
    if (renderer) {
        npa_request_cache_purge(renderer);
    }
    struct objc_super sup = { self, objc_getClass("NSObject") };
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, npa_sel("dealloc"));
}

static void npa_register_observers(void)
{
    void *pool = objc_autoreleasePoolPush();
    Class ns_object = objc_getClass("NSObject");
    Class obs_cls = objc_getClass("NPAPPHDRObserver");
    if (!obs_cls && ns_object) {
        obs_cls = objc_allocateClassPair(ns_object, "NPAPPHDRObserver", 0);
        if (obs_cls) {
            class_addMethod(obs_cls, npa_sel("onDefaultsChanged:"), (IMP)npa_obs_defaults_changed, "v@:@");
            class_addMethod(obs_cls, npa_sel("onCachePurge:"), (IMP)npa_obs_cache_purge, "v@:@");
            objc_registerClassPair(obs_cls);
        }
    }
    Class sent_cls = objc_getClass("NPAPPHDRViewSentinel");
    if (!sent_cls && ns_object) {
        sent_cls = objc_allocateClassPair(ns_object, "NPAPPHDRViewSentinel", 0);
        if (sent_cls) {
            class_addIvar(sent_cls, "_renderer", sizeof(void *), 3, "^v");
            class_addMethod(sent_cls, npa_sel("dealloc"), (IMP)npa_sentinel_dealloc, "v@:");
            objc_registerClassPair(sent_cls);
        }
    }
    npa_sentinel_class = sent_cls;
    if (obs_cls) {
        id obs = npa_msg_id(npa_msg_id((id)obs_cls, "alloc"), "init");
        id center = ((id (*)(id, SEL))objc_msgSend)(
            (id)objc_getClass("NSNotificationCenter"), npa_sel("defaultCenter")
        );
        if (obs && center) {
            npa_observer_instance = obs;
            ((void (*)(id, SEL, id, SEL, id, id))objc_msgSend)(
                center, npa_sel("addObserver:selector:name:object:"),
                obs, npa_sel("onDefaultsChanged:"),
                npa_nsstring("NSUserDefaultsDidChangeNotification"), NULL
            );
            ((void (*)(id, SEL, id, SEL, id, id))objc_msgSend)(
                center, npa_sel("addObserver:selector:name:object:"),
                obs, npa_sel("onCachePurge:"),
                npa_nsstring("UIApplicationDidEnterBackgroundNotification"), NULL
            );
            ((void (*)(id, SEL, id, SEL, id, id))objc_msgSend)(
                center, npa_sel("addObserver:selector:name:object:"),
                obs, npa_sel("onCachePurge:"),
                npa_nsstring("UIApplicationDidReceiveMemoryWarningNotification"), NULL
            );
        } else {
            npa_release(obs);
        }
    }
    objc_autoreleasePoolPop(pool);
}

static void npa_ensure_observers(void)
{
    pthread_once(&npa_observer_once, npa_register_observers);
}

static void npa_attach_view_sentinel(id view, void *renderer)
{
    if (!view || !renderer || !npa_sentinel_class) {
        return;
    }
    id existing = objc_getAssociatedObject(view, &npa_sentinel_key);
    if (existing) {
        Ivar iv = class_getInstanceVariable(object_getClass(existing), "_renderer");
        if (iv) {
            *(void **)((char *)existing + ivar_getOffset(iv)) = renderer;
        }
        return;
    }
    id sentinel = npa_msg_id(npa_msg_id((id)npa_sentinel_class, "alloc"), "init");
    if (!sentinel) {
        return;
    }
    Ivar iv = class_getInstanceVariable(object_getClass(sentinel), "_renderer");
    if (iv) {
        *(void **)((char *)sentinel + ivar_getOffset(iv)) = renderer;
    }
    objc_setAssociatedObject(view, &npa_sentinel_key, sentinel, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    npa_release(sentinel);
}

/* Preferences are baked when the host compiles its library, not per frame.
 * Retaining this one library also prevents pointer reuse from hitting the
 * cache after the host rebuilds it. A host-only library needs no pre-pass. */
static int npa_prepass_active_for(void *renderer, void *owner)
{
    if (!renderer) return 0;
    NPAPrepass *state = &npa_prepass;
    id library = *(id *)((char *)renderer + NPA_RENDERER_LIBRARY);
    if (state->renderer == owner && state->library == library) return state->active;
    npa_prepass_reset(state);
    npa_release(state->library);
    state->renderer = owner;
    state->library = library ? npa_msg_id(library, "retain") : NULL;
    state->frame = 0;
    state->active = 0;
    if (!library) return 0;
    const char *names[] = {"npaHorizontal", "npaDeband"};
    for (int stage = 0; stage < 2; stage++) {
        id function = ((id (*)(id, SEL, id))objc_msgSend)(
            library, npa_sel("newFunctionWithName:"), npa_nsstring(names[stage]));
        if (function) state->active |= 1 << stage;
        npa_release(function);
    }
    return state->active;
}

static int npa_prepass_active(void *renderer)
{
    return npa_prepass_active_for(renderer, renderer);
}

/* The frozen host draw only reads this 0x280-byte prefix and writes shared
 * Metal objects. Its upload and library rebuild own the real texture slots
 * through ARC. Never expose our scratch textures to those strong stores. */
typedef struct {
    uint64_t words[0x280 / sizeof(uint64_t)];
    id held[14];
    void *mutex;
} NPADrawSnapshot;

static const unsigned npa_draw_objects[] = {
    NPA_RENDERER_VIEW, NPA_RENDERER_DEVICE, NPA_RENDERER_QUEUE,
    NPA_RENDERER_LIBRARY, 0x200, NPA_RENDERER_VERTEX_BUFFER,
    0x210, NPA_RENDERER_COLOR_CONTROL, NPA_RENDERER_TEXTURE_Y,
    NPA_RENDERER_TEXTURE_CBCR, NPA_RENDERER_TEXTURE_CB,
    NPA_RENDERER_TEXTURE_CR, 0x248, 0x278
};

static void npa_host_mutex_call(void *mutex, unsigned slot)
{
    void (**vtable)(void *) = *(void (***)(void *))mutex;
    vtable[slot](mutex);
}

/* The real non-recursive upload mutex stays locked through pre-pass and host
 * draw. The frozen draw's guard uses only retain/release/lock/unlock, so its
 * private guard represents that already-held scope rather than locking twice. */
static void npa_already_locked(void *guard) { (void)guard; }
static void (*const npa_locked_guard_vtable[11])(void *) = {
    [0] = npa_already_locked, [1] = npa_already_locked,
    [7] = npa_already_locked, [10] = npa_already_locked
};
static void (*const *const npa_locked_guard)(void *) = npa_locked_guard_vtable;

static void npa_snapshot_populate(void *renderer, NPADrawSnapshot *snapshot,
                                  void *mutex, id override_lib, id override_pipe,
                                  int norm_pixfmt, int pixfmt_value)
{
    memcpy(snapshot->words, renderer, sizeof(snapshot->words));
    snapshot->mutex = mutex;
    *(const void **)((char *)snapshot->words + NPA_RENDERER_MUTEX) = &npa_locked_guard;
    if (override_lib && override_pipe) {
        *(id *)((char *)snapshot->words + NPA_RENDERER_LIBRARY) = override_lib;
        *(id *)((char *)snapshot->words + NPA_RENDERER_PIPELINE) = override_pipe;
    }
    if (norm_pixfmt) {
        *(int32_t *)((char *)snapshot->words + NPA_RENDERER_PIXEL_FORMAT) = pixfmt_value;
    }
    for (unsigned index = 0; index < 14; index++) {
        id object = *(id *)((char *)snapshot->words + npa_draw_objects[index]);
        snapshot->held[index] = object ? npa_msg_id(object, "retain") : NULL;
    }
}

static void npa_draw_snapshot_release(NPADrawSnapshot *snapshot)
{
    for (unsigned index = 0; index < 14; index++) npa_release(snapshot->held[index]);
    npa_host_mutex_call(snapshot->mutex, 10);
    npa_host_mutex_call(snapshot->mutex, 1);
}

static int npa_override_compile(NPAPipelineState *state, void *renderer_copy,
                                id device, NPAOriginalShaderSourceFn orig_shader,
                                int transfer, int hdr, int effective_mode,
                                int deint_flag, const NPAPrefs *prefs)
{
    npa_pipe_release_override(state);
    state->override_attempted = 1;
    state->override_ok = 0;
    state->override_transfer = transfer;
    state->override_hdr = (prefs->edr && hdr) ? 1 : 0;
    state->override_mode = effective_mode;
    state->override_deint = deint_flag;
    state->override_prefs = *prefs;

    if (!orig_shader || !device) {
        return 0;
    }
    void *pool = objc_autoreleasePoolPush();
    id raw_source = orig_shader(renderer_copy, effective_mode, deint_flag);
    const char *utf8 = raw_source
        ? ((const char *(*)(id, SEL))objc_msgSend)(raw_source, npa_sel("UTF8String"))
        : NULL;
    if (!utf8) {
        npa_hdr_log("override shader source unavailable", effective_mode);
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    char *rewritten = NULL;
    int eff_hdr = 0;
    if (!prefs->edr && prefs->kernel == 0 && prefs->kernel_up == 0 && !prefs->debanding) {
        rewritten = strdup(utf8);
        eff_hdr = 0;
    } else {
        rewritten = npa_rewrite_shader(utf8, transfer, hdr, prefs->edr,
                                       prefs->kernel, prefs->kernel_up,
                                       prefs->antiring_down, prefs->antiring_up,
                                       prefs->antialiasing, prefs->debanding);
        if (rewritten) {
            eff_hdr = prefs->edr ? hdr : 0;
        } else {
            npa_hdr_log("override rewrite failed; falling back to host shader", transfer);
            rewritten = strdup(utf8);
            eff_hdr = prefs->edr ? -1 : 0;
        }
    }
    if (!rewritten) {
        objc_autoreleasePoolPop(pool);
        return 0;
    }
    id msl = ((id (*)(id, SEL, const void *, unsigned long, unsigned long))objc_msgSend)(
        (id)objc_getClass("NSMutableString"),
        npa_sel("stringWithBytes:length:encoding:"),
        rewritten, (unsigned long)strlen(rewritten), NPA_UTF8_ENCODING
    );
    free(rewritten);
    if (!msl) {
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    id options = npa_msg_id(npa_msg_id((id)objc_getClass("MTLCompileOptions"), "alloc"), "init");
    if (options) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(options, npa_sel("setFastMathEnabled:"), YES);
    }
    id error = NULL;
    id lib = ((id (*)(id, SEL, id, id, void **))objc_msgSend)(
        device, npa_sel("newLibraryWithSource:options:error:"), msl, options, (void **)&error
    );
    npa_release(options);
    if (!lib) {
        npa_hdr_log("override Metal library compilation failed", effective_mode);
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    id vfn = ((id (*)(id, SEL, id))objc_msgSend)(
        lib, npa_sel("newFunctionWithName:"), npa_nsstring("vertexPassthrough")
    );
    id ffn = ((id (*)(id, SEL, id))objc_msgSend)(
        lib, npa_sel("newFunctionWithName:"), npa_nsstring("fragmentShader")
    );
    id desc = npa_msg_id(npa_msg_id((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
    if (!vfn || !ffn || !desc) {
        npa_hdr_log("override pipeline descriptor setup failed", effective_mode);
        npa_release(vfn);
        npa_release(ffn);
        npa_release(desc);
        npa_release(lib);
        objc_autoreleasePoolPop(pool);
        return 0;
    }
    ((void (*)(id, SEL, id))objc_msgSend)(desc, npa_sel("setVertexFunction:"), vfn);
    ((void (*)(id, SEL, id))objc_msgSend)(desc, npa_sel("setFragmentFunction:"), ffn);
    ((void (*)(id, SEL, unsigned long))objc_msgSend)(desc, npa_sel("setSampleCount:"), 1UL);
    id att = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
        npa_msg_id(desc, "colorAttachments"), npa_sel("objectAtIndexedSubscript:"), 0UL
    );
    if (att) {
        ((void (*)(id, SEL, unsigned long))objc_msgSend)(att, npa_sel("setPixelFormat:"), NPA_MTL_RGBA16_FLOAT);
    }
    error = NULL;
    id pipe = ((id (*)(id, SEL, id, void **))objc_msgSend)(
        device, npa_sel("newRenderPipelineStateWithDescriptor:error:"), desc, (void **)&error
    );
    npa_release(vfn);
    npa_release(ffn);
    npa_release(desc);
    if (!pipe) {
        npa_hdr_log("override pipeline compilation failed", effective_mode);
        npa_release(lib);
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    state->override_library = lib;
    state->override_pipeline = pipe;
    state->override_hdr = eff_hdr;
    state->override_ok = 1;
    objc_autoreleasePoolPop(pool);
    return 1;
}

/* One pipeline per pixel format: the attachment format is part of the pipeline
 * descriptor, and the source planes differ between 8- and 10-bit content. */
static id npa_prepass_pipeline(NPAPrepass *state, id device, uint64_t format, int stage)
{
    for (int index = 0; index < state->plane_count; index++) {
        if (state->pipeline[stage][index] && state->pipeline_format[stage][index] == format) {
            return state->pipeline[stage][index];
        }
    }
    id function = ((id (*)(id, SEL, id))objc_msgSend)(
        state->library, npa_sel("newFunctionWithName:"),
        ((id (*)(id, SEL, const char *))objc_msgSend)(
            (id)objc_getClass("NSString"), npa_sel("stringWithUTF8String:"),
            stage ? "npaDeband" : "npaHorizontal"
        )
    );
    if (!function) {
        npa_hdr_log("separable pre-pass function is missing", -1);
        return NULL;
    }
    id vertex = ((id (*)(id, SEL, id))objc_msgSend)(
        state->library, npa_sel("newFunctionWithName:"),
        ((id (*)(id, SEL, const char *))objc_msgSend)(
            (id)objc_getClass("NSString"), npa_sel("stringWithUTF8String:"),
            "npaHorizontalVertex"
        )
    );
    id descriptor = npa_msg_id((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc");
    descriptor = npa_msg_id(descriptor, "init");
    if (!vertex || !descriptor) {
        npa_hdr_log("separable pre-pass pipeline could not be built", -1);
        npa_release(function);
        npa_release(vertex);
        npa_release(descriptor);
        return NULL;
    }
    ((void (*)(id, SEL, id))objc_msgSend)(descriptor, npa_sel("setVertexFunction:"), vertex);
    ((void (*)(id, SEL, id))objc_msgSend)(descriptor, npa_sel("setFragmentFunction:"), function);
    ((void (*)(id, SEL, unsigned long))objc_msgSend)(descriptor, npa_sel("setSampleCount:"), 1);
    id attachment = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
        npa_msg_id(descriptor, "colorAttachments"), npa_sel("objectAtIndexedSubscript:"), 0UL
    );
    if (attachment) {
        ((void (*)(id, SEL, unsigned long))objc_msgSend)(
            attachment, npa_sel("setPixelFormat:"), (unsigned long)format
        );
    }
    id error = NULL;
    id pipeline = ((id (*)(id, SEL, id, void **))objc_msgSend)(
        device, npa_sel("newRenderPipelineStateWithDescriptor:error:"), descriptor, (void **)&error
    );
    if (!pipeline) {
        npa_hdr_log("separable pre-pass pipeline compilation failed", (int)format);
    }
    npa_release(function);
    npa_release(vertex);
    npa_release(descriptor);

    /* Reuse the first free slot; there is at most one format per frame in
     * practice, and the array is only a small cache. */
    for (int index = 0; index < 3; index++) {
        if (!state->pipeline[stage][index]) {
            state->pipeline[stage][index] = pipeline;
            state->pipeline_format[stage][index] = format;
            return pipeline;
        }
    }
    npa_hdr_log("separable pre-pass pipeline cache is full", -1);
    npa_release(pipeline);
    return NULL;
}

static id npa_prepass_texture(id device, uint64_t format, int width, int height)
{
    id descriptor = ((id (*)(id, SEL, unsigned long, unsigned long, unsigned long, unsigned long))objc_msgSend)(
        (id)objc_getClass("MTLTextureDescriptor"),
        npa_sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
        (unsigned long)format, (unsigned long)width, (unsigned long)height, 0UL
    );
    if (!descriptor) {
        return NULL;
    }
    /* The pre-pass renders into it and the draw samples it. */
    ((void (*)(id, SEL, unsigned long))objc_msgSend)(descriptor, npa_sel("setUsage:"), 5);
    return ((id (*)(id, SEL, id))objc_msgSend)(device, npa_sel("newTextureWithDescriptor:"), descriptor);
}

/* Recover pixels per source u/v from the affine host triangle. Compute in
 * double precision once per draw; preserve fractional fit/crop extents. */
static CGSize npa_prepass_geometry(id vertex_buffer, CGSize drawable)
{
    const unsigned long length = ((unsigned long (*)(id, SEL))objc_msgSend)(vertex_buffer, npa_sel("length"));
    const float (*v)[4] = ((const void *(*)(id, SEL))objc_msgSend)(vertex_buffer, npa_sel("contents"));
    CGSize extent = {0, 0};
    if (!v || length < 3 * 4 * sizeof(float)) return extent;
    const double x1 = v[1][0] - v[0][0], y1 = v[1][1] - v[0][1];
    const double x2 = v[2][0] - v[0][0], y2 = v[2][1] - v[0][1];
    const double det = x1 * y2 - x2 * y1;
    if (det == 0.0) return extent;
    double spans[2];
    for (int axis = 0; axis < 2; axis++) {
        const double t1 = v[1][axis + 2] - v[0][axis + 2];
        const double t2 = v[2][axis + 2] - v[0][axis + 2];
        const double dx = (t1 * y2 - t2 * y1) / det * 2.0 / drawable.width;
        const double dy = (x1 * t2 - x2 * t1) / det * 2.0 / drawable.height;
        spans[axis] = 1.0 / hypot(dx, dy);
        if (!isfinite(spans[axis]) || spans[axis] < 0.5 || spans[axis] > 16384.0) return extent;
    }
    extent.width = spans[0];
    extent.height = spans[1];
    return extent;
}

/* Returns 0 when the pre-pass could not run; the caller skips the frame and
 * logs, because the fragment shader is already vertical-only.
 * On success the private snapshot's texture slots point at the intermediates.
 * The real renderer's source slots are never changed. */
static id npa_prepass_run(void *renderer, void *owner)
{
    NPAPrepass *state = &npa_prepass;
    if (!npa_prepass_active_for(renderer, owner)) {
        npa_hdr_log("pre-pass requires a processing library", -1);
        return 0;
    }

    id device = *(id *)((char *)renderer + NPA_RENDERER_DEVICE);
    id queue = *(id *)((char *)renderer + NPA_RENDERER_QUEUE);
    id vertex_buffer = *(id *)((char *)renderer + NPA_RENDERER_VERTEX_BUFFER);
    id view = *(id *)((char *)renderer + NPA_RENDERER_VIEW);
    if (!device || !queue || !vertex_buffer || !view) {
        npa_hdr_log("separable pre-pass is missing renderer state", -1);
        return 0;
    }

    /* Plane 0 is luma, plane 1 is either interleaved chroma or Cb, plane 2 is
     * Cr. The host clears all four slots on a format change, so an empty slot
     * means that layout is not in use. */
    /* Two layouts share these slots: NV12/P010 put chroma in one interleaved
     * texture, planar 4:4:4 / 4:2:0 use separate Cb and Cr. The host clears
     * every slot on a format change, so the populated ones identify the
     * layout: interleaved fills CbCr and leaves Cb/Cr empty. */
    id sources[3];
    int plane_count;
    const id luma = *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_Y);
    const id chroma = *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CBCR);
    if (chroma) {
        sources[0] = luma;
        sources[1] = chroma;
        plane_count = 2;
    } else {
        sources[0] = luma;
        sources[1] = *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CB);
        sources[2] = *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CR);
        plane_count = 3;
    }
    if (!sources[0] || !sources[1] || (plane_count == 3 && !sources[2])) {
        npa_hdr_log("separable pre-pass found no source planes", -1);
        return 0;
    }

    const int scaling = state->active & 1;
    const int debanding = state->active & 2;
    int intermediate_width = 0;
    float output_height = 0;
    if (scaling) {
        id layer = npa_msg_id(view, "metalLayer");
        CGSize drawable = {0, 0};
        if (layer) drawable = ((CGSize (*)(id, SEL))objc_msgSend)(layer, npa_sel("drawableSize"));
        if (drawable.width < 1.0 || drawable.height < 1.0) {
            npa_hdr_log("pre-pass has no drawable size", -1);
            return 0;
        }
        const CGSize extent = npa_prepass_geometry(vertex_buffer, drawable);
        intermediate_width = (int)lround(extent.width);
        output_height = (float)extent.height;
        if (!intermediate_width || output_height <= 0) {
            npa_hdr_log("pre-pass has invalid video geometry", -1);
            return 0;
        }
    }
    uint64_t formats[3] = {0};
    int sizes[3][2] = {{0}};
    int rebuild = state->plane_count != plane_count;
    for (int index = 0; index < plane_count; index++) {
        const unsigned long format = ((unsigned long (*)(id, SEL))objc_msgSend)(sources[index], npa_sel("pixelFormat"));
        formats[index] = format;
        if (debanding) {
            /* R8/R16 and RG8/RG16 UNorm. The high-bit bridge packs MSBs into
             * the same normalized signal domain (npa_highbit_copy.c). */
            switch (format) {
            case 10: case 20: formats[index] = 20; break;
            case 30: case 60: formats[index] = 60; break;
            default:
                npa_hdr_log("Debanding source format is unsupported", (int)format);
                return 0;
            }
        }
        sizes[index][0] = (int)((unsigned long (*)(id, SEL))objc_msgSend)(sources[index], npa_sel("width"));
        sizes[index][1] = (int)((unsigned long (*)(id, SEL))objc_msgSend)(sources[index], npa_sel("height"));
        if (sizes[index][0] < 1 || sizes[index][1] < 1) {
            npa_hdr_log("pre-pass source plane is empty", index);
            return 0;
        }
        for (int stage = debanding ? 1 : 0; stage >= 0; stage--) {
            if (!stage && !scaling) continue;
            id target = stage ? state->deband_plane[index] : state->plane[index];
            int width = stage ? sizes[index][0] : intermediate_width;
            rebuild |= !target
                || ((unsigned long (*)(id, SEL))objc_msgSend)(target, npa_sel("width")) != (unsigned long)width
                || ((unsigned long (*)(id, SEL))objc_msgSend)(target, npa_sel("height")) != (unsigned long)sizes[index][1]
                || ((unsigned long (*)(id, SEL))objc_msgSend)(target, npa_sel("pixelFormat")) != formats[index];
        }
    }
    if (rebuild) {
        npa_prepass_reset(state);
        state->plane_count = plane_count;
        for (int stage = debanding ? 1 : 0; stage >= 0; stage--) {
            if (!stage && !scaling) continue;
            id *targets = stage ? state->deband_plane : state->plane;
            for (int index = 0; index < plane_count; index++) {
                targets[index] = npa_prepass_texture(device, formats[index],
                    stage ? sizes[index][0] : intermediate_width, sizes[index][1]);
                if (!targets[index]) {
                    npa_hdr_log("pre-pass texture allocation failed", index);
                    npa_prepass_reset(state);
                    return 0;
                }
            }
        }
    }

    id controls = *(id *)((char *)renderer + NPA_RENDERER_COLOR_CONTROL);
    if (scaling) {
        const unsigned long length = ((unsigned long (*)(id, SEL))objc_msgSend)(controls, npa_sel("length"));
        const void *values = ((const void *(*)(id, SEL))objc_msgSend)(controls, npa_sel("contents"));
        if (!values || length < 3 * sizeof(float)) {
            npa_hdr_log("scaling color-control buffer is unavailable", -1);
            return 0;
        }
        if (!state->color_control) state->color_control = ((id (*)(id, SEL, unsigned long, unsigned long))objc_msgSend)(
            device, npa_sel("newBufferWithLength:options:"), 4 * sizeof(float), 0UL);
        float *extended = ((void *(*)(id, SEL))objc_msgSend)(state->color_control, npa_sel("contents"));
        if (!extended) {
            npa_hdr_log("scaling geometry buffer allocation failed", -1);
            return 0;
        }
        memcpy(extended, values, 3 * sizeof(float));
        extended[3] = output_height;
    }

    id command_buffer = npa_msg_id(queue, "commandBuffer");
    if (!command_buffer) {
        npa_hdr_log("pre-pass could not get a command buffer", -1);
        return 0;
    }
    id filtered[3] = {sources[0], sources[1], plane_count == 3 ? sources[2] : NULL};
    for (int stage = debanding ? 1 : 0; stage >= 0; stage--) {
        if (!stage && !scaling) continue;
        id *targets = stage ? state->deband_plane : state->plane;
        for (int index = 0; index < plane_count; index++) {
            id pipeline = npa_prepass_pipeline(state, device, formats[index], stage);
            if (!pipeline) return 0;
            id descriptor = npa_msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
            if (!descriptor) {
                npa_hdr_log("pre-pass could not get a pass descriptor", -1);
                return 0;
            }
            id attachment = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
                npa_msg_id(descriptor, "colorAttachments"), npa_sel("objectAtIndexedSubscript:"), 0UL);
            ((void (*)(id, SEL, id))objc_msgSend)(attachment, npa_sel("setTexture:"), targets[index]);
            ((void (*)(id, SEL, unsigned long))objc_msgSend)(attachment, npa_sel("setLoadAction:"), 2);
            ((void (*)(id, SEL, unsigned long))objc_msgSend)(attachment, npa_sel("setStoreAction:"), 1);
            id encoder = ((id (*)(id, SEL, id))objc_msgSend)(command_buffer,
                npa_sel("renderCommandEncoderWithDescriptor:"), descriptor);
            if (!encoder) {
                npa_hdr_log("pre-pass could not get an encoder", -1);
                return 0;
            }
            ((void (*)(id, SEL, id))objc_msgSend)(encoder, npa_sel("setRenderPipelineState:"), pipeline);
            ((void (*)(id, SEL, id, unsigned long))objc_msgSend)(encoder,
                npa_sel("setFragmentTexture:atIndex:"), filtered[index], 0);
            const uint32_t parameter = stage ? state->frame : (uint32_t)intermediate_width;
            ((void (*)(id, SEL, const void *, unsigned long, unsigned long))objc_msgSend)(encoder,
                npa_sel("setFragmentBytes:length:atIndex:"), &parameter, sizeof(parameter), 0);
            ((void (*)(id, SEL, unsigned long, unsigned long, unsigned long, unsigned long))objc_msgSend)(encoder,
                npa_sel("drawPrimitives:vertexStart:vertexCount:instanceCount:"), 3, 0, 3, 1);
            ((void (*)(id, SEL))objc_msgSend)(encoder, npa_sel("endEncoding"));
            filtered[index] = targets[index];
        }
    }
    /* Nothing waits on this buffer. Metal holds a committed buffer until its
     * work completes, and the queue runs buffers in submission order, so the
     * host draw that follows is already ordered after this one. Blocking here
     * would serialise the GPU with the CPU every frame. */
    ((void (*)(id, SEL))objc_msgSend)(command_buffer, npa_sel("commit"));

    if (debanding) state->frame++;

    /* These are private snapshot slots. Their original objects remain held
     * separately until the synchronous host draw returns. */
    if (scaling) *(id *)((char *)renderer + NPA_RENDERER_COLOR_CONTROL) = state->color_control;
    *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_Y) = filtered[0];
    *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CBCR) =
        plane_count == 2 ? filtered[1] : NULL;
    *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CB) =
        plane_count == 3 ? filtered[1] : NULL;
    *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CR) =
        plane_count == 3 ? filtered[2] : NULL;
    return command_buffer;
}

/* Draw wrapper. Runs optional hot-recompile, snapshot pixel-format
 * normalization, late view/layer recovery, and separable/deband pre-pass
 * without mutating the real renderer's library/pipeline/+0x1C0 slots. */
NPA_EXPORT __attribute__((noinline)) void npa_renderer_pp_hdr_draw(void *renderer)
{
    uintptr_t base = 0;
    size_t bind_index = 0;
    if (!npa_find_caller_binding(__builtin_return_address(0), &base, &bind_index)) {
        return;
    }
    NPAOriginalDrawFn draw = (NPAOriginalDrawFn)(base + renderer_bindings[bind_index].original);
    NPAOriginalShaderSourceFn orig_shader = npa_host_shader_source_for_binding(base, bind_index);
    if (!renderer) {
        draw(renderer);
        return;
    }
    npa_ensure_observers();

    id dl_to_notify = NULL;
    pthread_mutex_lock(&npa_prepass_mutex);
    void *mutex = *(void **)((char *)renderer + NPA_RENDERER_MUTEX);
    if (!mutex) {
        npa_hdr_log("draw snapshot has no host mutex", -1);
        npa_drain_pending_purge_locked();
        npa_unlock_recheck_purge();
        return;
    }

    npa_host_mutex_call(mutex, 0); /* core::RefCount::retain */
    npa_host_mutex_call(mutex, 7); /* lock, vtable +0x38 */

    id view = *(id *)((char *)renderer + NPA_RENDERER_VIEW);
    id device = *(id *)((char *)renderer + NPA_RENDERER_DEVICE);
    id host_lib = *(id *)((char *)renderer + NPA_RENDERER_LIBRARY);
    id host_pipe = *(id *)((char *)renderer + NPA_RENDERER_PIPELINE);
    id vb = *(id *)((char *)renderer + NPA_RENDERER_VERTEX_BUFFER);
    int raw_pixfmt = *(int32_t *)((char *)renderer + NPA_RENDERER_PIXEL_FORMAT);
    int transfer = *(int32_t *)((char *)renderer + NPA_RENDERER_TRANSFER);
    int hdr = (transfer == NPA_TRANSFER_PQ || transfer == NPA_TRANSFER_HLG);

    if (view) {
        npa_attach_view_sentinel(view, renderer);
    }
    if (view && device && !vb) {
        *(uint8_t *)((char *)renderer + NPA_RENDERER_NEEDS_GEOM_REBUILD) = 1;
        id dl = *(id *)((char *)renderer + NPA_RENDERER_DISPLAY_LINK);
        SEL sel_size = npa_sel("performOnSize");
        if (dl && class_respondsToSelector(object_getClass(dl), sel_size)) {
            dl_to_notify = npa_msg_id(dl, "retain");
        }
    }

    NPAPipelineState *ps = &npa_pipe_state;
    if (ps->renderer != renderer) {
        npa_pipe_reset(ps);
        ps->renderer = renderer;
    }

    uint64_t cur_gen = atomic_load_explicit(&npa_prefs_gen, memory_order_acquire);
    if (!ps->prefs_cached || ps->prefs_gen != cur_gen) {
        ps->prefs = npa_read_preferences();
        ps->prefs_gen = cur_gen;
        ps->prefs_cached = 1;
    }
    NPAPrefs prefs = ps->prefs;

    int eff_mode = npa_effective_shader_mode(
        raw_pixfmt,
        *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CBCR) ? 23 : 0
    );
    if (!ps->host_shader_seen && host_lib) {
        /* Compatibility guard for unit probes that construct a renderer
         * fixture with a pre-compiled library and never call shader_source.
         * Value 2 freezes the baseline without requiring host_pipe. */
        id retained_lib = npa_msg_id(host_lib, "retain");
        npa_release(ps->host_compiled_library);
        ps->host_compiled_library = retained_lib;
        ps->host_shader_seen = 2;
        ps->host_compiled_valid = 1;
        ps->host_compiled_transfer = transfer;
        ps->host_compiled_hdr = prefs.edr ? hdr : 0;
        ps->host_compiled_mode = eff_mode;
        ps->host_compiled_deint = 0;
        ps->host_compiled_prefs = prefs;
        ps->pending_host_compile = 0;
    }
    int baseline_only = (ps->host_shader_seen == 2);
    if (ps->pending_host_compile && host_lib && host_lib != ps->host_before_library) {
        id retained_lib = npa_msg_id(host_lib, "retain");
        npa_release(ps->host_compiled_library);
        ps->host_compiled_library = retained_lib;
        ps->pending_host_compile = 0;
    }

    int deint_flag = ps->host_compiled_deint;
    int host_matches = host_lib != NULL
        && (baseline_only || (host_pipe != NULL && !ps->pending_host_compile))
        && host_lib == ps->host_compiled_library
        && ps->host_compiled_transfer == transfer
        && ps->host_compiled_mode == eff_mode
        && npa_prefs_equal(&ps->host_compiled_prefs, &prefs);

    id use_lib = host_lib;
    id use_pipe = host_pipe;
    int using_override = 0;
    int target_hdr = prefs.edr ? ps->host_compiled_hdr : 0;

    if (host_matches) {
        if (ps->override_library || ps->override_pipeline || ps->override_attempted) {
            npa_pipe_release_override(ps);
        }
    } else if (device && raw_pixfmt >= 0) {
        int override_matches = ps->override_attempted
            && ps->override_transfer == transfer
            && ps->override_mode == eff_mode
            && ps->override_deint == deint_flag
            && npa_prefs_equal(&ps->override_prefs, &prefs);
        if (!override_matches) {
            uint64_t copy_words[0x280 / sizeof(uint64_t)];
            memcpy(copy_words, renderer, sizeof(copy_words));
            npa_override_compile(ps, copy_words, device, orig_shader,
                                 transfer, hdr, eff_mode, deint_flag, &prefs);
        }
        if (ps->override_ok && ps->override_library && ps->override_pipeline) {
            use_lib = ps->override_library;
            use_pipe = ps->override_pipeline;
            using_override = 1;
            target_hdr = ps->override_hdr;
        }
    }

    if (view && (!baseline_only || using_override)) {
        int desired_hdr = prefs.edr ? target_hdr : (ps->applied_valid && ps->applied_hdr >= 0 ? -1 : target_hdr);
        if (prefs.edr || (ps->applied_valid && ps->applied_hdr >= 0)) {
            if (!ps->applied_valid || ps->applied_view != view
                || ps->applied_transfer != transfer || ps->applied_hdr != desired_hdr) {
                npa_configure_layer_async(renderer, transfer, desired_hdr);
                ps->applied_valid = 1;
                ps->applied_view = view;
                ps->applied_transfer = transfer;
                ps->applied_hdr = desired_hdr;
            }
        }
    }

    int norm_pixfmt = (raw_pixfmt != 0 && raw_pixfmt != 23 && raw_pixfmt != 172);
    int norm_value = *(id *)((char *)renderer + NPA_RENDERER_TEXTURE_CBCR) ? 172 : 0;

    if (!use_lib || (!baseline_only && !use_pipe)) {
        npa_host_mutex_call(mutex, 10);
        npa_host_mutex_call(mutex, 1);
        npa_drain_pending_purge_locked();
        npa_unlock_recheck_purge();
        if (dl_to_notify) {
            ((void (*)(id, SEL))objc_msgSend)(dl_to_notify, npa_sel("performOnSize"));
            npa_release(dl_to_notify);
        }
        return;
    }

    uint64_t probe_words[0x280 / sizeof(uint64_t)];
    void *active_probe = renderer;
    if (using_override) {
        memcpy(probe_words, renderer, sizeof(probe_words));
        *(id *)((char *)probe_words + NPA_RENDERER_LIBRARY) = use_lib;
        active_probe = probe_words;
    }
    const int active = npa_prepass_active_for(active_probe, renderer);

    if (active || using_override || norm_pixfmt) {
        NPADrawSnapshot snapshot = {0};
        npa_snapshot_populate(renderer, &snapshot, mutex,
                              using_override ? use_lib : NULL,
                              using_override ? use_pipe : NULL,
                              norm_pixfmt, norm_value);
        if (active) {
            id submitted = npa_prepass_run(snapshot.words, renderer);
            if (submitted) {
                npa_msg_id(submitted, "retain");
                draw(snapshot.words);
                unsigned long status = ((unsigned long (*)(id, SEL))objc_msgSend)(submitted, npa_sel("status"));
                if (status < 4) {
                    npa_hdr_log("host draw returned before pre-pass completion; waiting", -1);
                    ((void (*)(id, SEL))objc_msgSend)(submitted, npa_sel("waitUntilCompleted"));
                    status = ((unsigned long (*)(id, SEL))objc_msgSend)(submitted, npa_sel("status"));
                }
                if (status == 5) npa_hdr_log("pre-pass GPU execution failed", (int)status);
                npa_release(submitted);
            } else {
                npa_hdr_log("pre-pass failed; frame skipped", -1);
            }
        } else {
            draw(snapshot.words);
        }
        npa_draw_snapshot_release(&snapshot);
    } else {
        npa_host_mutex_call(mutex, 10);
        npa_host_mutex_call(mutex, 1);
        draw(renderer);
    }

    npa_drain_pending_purge_locked();
    npa_unlock_recheck_purge();
    if (dl_to_notify) {
        ((void (*)(id, SEL))objc_msgSend)(dl_to_notify, npa_sel("performOnSize"));
        npa_release(dl_to_notify);
    }
}

NPA_EXPORT __attribute__((noinline)) id npa_renderer_pp_hdr_shader_source(
    void *renderer,
    int mode,
    int flag
)
{
    NPAOriginalShaderSourceFn original =
        npa_call_original_shader_source(__builtin_return_address(0));
    if (!original) {
        return NULL;
    }
    if (!renderer) {
        return original(renderer, mode, flag);
    }
    npa_ensure_observers();

    int raw_pixfmt = *(int32_t *)((char *)renderer + NPA_RENDERER_PIXEL_FORMAT);
    int effective_mode = npa_effective_shader_mode(raw_pixfmt, mode);
    id before_lib = *(id *)((char *)renderer + NPA_RENDERER_LIBRARY);
    id source = original(renderer, effective_mode, flag);
    if (!source) {
        return source;
    }

    uint64_t cur_gen = atomic_load_explicit(&npa_prefs_gen, memory_order_acquire);
    NPAPrefs prefs = npa_read_preferences();
    int transfer = *(int32_t *)((char *)renderer + NPA_RENDERER_TRANSFER);
    int hdr = transfer == NPA_TRANSFER_PQ || transfer == NPA_TRANSFER_HLG;

    id result = source;
    int compiled_valid = 1;
    int layer_hdr = prefs.edr ? hdr : 0;
    int should_config_layer = 0;

    if (prefs.edr || prefs.kernel != 0 || prefs.kernel_up != 0 || prefs.debanding) {
        const char *utf8 = ((const char *(*)(id, SEL))objc_msgSend)(
            source, npa_sel("UTF8String")
        );
        if (!utf8) {
            npa_hdr_log("shader source is not a UTF-8 string", -1);
            compiled_valid = 0;
            if (prefs.edr) {
                layer_hdr = -1;
                should_config_layer = 1;
            }
        } else {
            npa_hdr_log_kernel(prefs.kernel, prefs.kernel_up, prefs.antiring_down,
                               prefs.antiring_up, prefs.antialiasing, transfer, hdr, prefs.edr);
            fprintf(stderr, "[npa-pp-hdr] debanding=%d\n", prefs.debanding);
            char *rewritten = npa_rewrite_shader(utf8, transfer, hdr, prefs.edr,
                                                 prefs.kernel, prefs.kernel_up,
                                                 prefs.antiring_down, prefs.antiring_up,
                                                 prefs.antialiasing, prefs.debanding);
            if (!rewritten) {
                npa_hdr_log("shader was not rewritten; keeping the host shader", transfer);
                compiled_valid = 0;
                if (prefs.edr) {
                    layer_hdr = -1;
                    should_config_layer = 1;
                }
            } else {
                id allocated = ((id (*)(id, SEL, const void *, unsigned long, unsigned long))objc_msgSend)(
                    (id)objc_getClass("NSMutableString"),
                    npa_sel("stringWithBytes:length:encoding:"),
                    rewritten,
                    (unsigned long)strlen(rewritten),
                    NPA_UTF8_ENCODING
                );
                free(rewritten);
                if (!allocated) {
                    npa_hdr_log("rewritten shader string allocation failed", -1);
                    compiled_valid = 0;
                    if (prefs.edr) {
                        layer_hdr = -1;
                        should_config_layer = 1;
                    }
                } else {
                    result = allocated;
                    if (prefs.edr) {
                        layer_hdr = hdr;
                        should_config_layer = 1;
                    }
                }
            }
        }
    }

    id view = *(id *)((char *)renderer + NPA_RENDERER_VIEW);
    if (should_config_layer && view) {
        npa_configure_layer_async(renderer, transfer, layer_hdr);
    }

    pthread_mutex_lock(&npa_prepass_mutex);
    if (view) {
        npa_attach_view_sentinel(view, renderer);
    }
    NPAPipelineState *ps = &npa_pipe_state;
    if (ps->renderer != renderer) {
        npa_pipe_reset(ps);
        ps->renderer = renderer;
    } else {
        npa_pipe_release_override(ps);
    }
    ps->host_shader_seen = 1;
    ps->pending_host_compile = 1;
    ps->host_before_library = before_lib;
    ps->host_compiled_valid = compiled_valid;
    ps->host_compiled_transfer = transfer;
    ps->host_compiled_hdr = layer_hdr;
    ps->host_compiled_mode = effective_mode;
    ps->host_compiled_deint = flag;
    ps->host_compiled_prefs = prefs;
    ps->prefs = prefs;
    ps->prefs_gen = cur_gen;
    ps->prefs_cached = 1;
    if (should_config_layer && view) {
        ps->applied_valid = 1;
        ps->applied_view = view;
        ps->applied_transfer = transfer;
        ps->applied_hdr = layer_hdr;
    }
    pthread_mutex_unlock(&npa_prepass_mutex);

    return result;
}

/* Software frame texture uploader supporting high-bit planar/biplanar YUV,
 * full-range promotion, grayscale, packed 4:2:2, and RGB->BT.709 planar16. */
NPA_EXPORT __attribute__((noinline)) void npa_renderer_pp_hdr_upload_textures(
    void *renderer,
    void *frame
)
{
    if (!renderer || !frame) {
        return;
    }
    void *mutex = *(void **)((char *)renderer + NPA_RENDERER_MUTEX);
    if (!mutex) {
        npa_hdr_log("upload_textures has no host mutex", -1);
        return;
    }
    npa_host_mutex_call(mutex, 0); /* retain */
    npa_host_mutex_call(mutex, 7); /* lock */

    uintptr_t *vtable = *(uintptr_t **)frame;
    NPAFramePlanes *planes = vtable
        ? ((NPAFramePlanes *(*)(void *))vtable[23])(frame)
        : NULL;
    id device = *(id *)((char *)renderer + NPA_RENDERER_DEVICE);
    if (!planes || !device) {
        /* Keep +0x1C8 (needsTextureAlloc) set so the next ready frame allocates. */
        if (planes && vtable) {
            ((void (*)(void *))vtable[24])(frame);
        }
        npa_host_mutex_call(mutex, 10);
        npa_host_mutex_call(mutex, 1);
        return;
    }

    int w = *(int32_t *)((char *)frame + NPA_FRAME_W);
    int h = *(int32_t *)((char *)frame + NPA_FRAME_H);
    int pix_fmt = *(int32_t *)((char *)frame + NPA_FRAME_PIX_FMT);
    int color_range = 0;

    if ((char *)planes == (char *)frame + NPA_FRAME_PLANES_OFFSET) {
        void *avf = *(void **)((char *)frame + NPA_FRAME_AVFRAME);
        if (avf) {
            int av_w = *(int32_t *)((char *)avf + NPA_AVFRAME_W);
            int av_h = *(int32_t *)((char *)avf + NPA_AVFRAME_H);
            color_range = *(int32_t *)((char *)avf + NPA_AVFRAME_COLOR_RANGE);
            if (av_w > 0 && av_h > 0) {
                if (w > av_w) w = av_w;
                if (h > av_h) h = av_h;
                if (w != *(int32_t *)((char *)renderer + NPA_RENDERER_VIDEO_W)
                    || h != *(int32_t *)((char *)renderer + NPA_RENDERER_VIDEO_H)) {
                    *(int32_t *)((char *)renderer + NPA_RENDERER_TARGET_W) = w;
                    *(int32_t *)((char *)renderer + NPA_RENDERER_TARGET_H) = h;
                    *(int32_t *)((char *)renderer + NPA_RENDERER_VIDEO_W) = w;
                    *(int32_t *)((char *)renderer + NPA_RENDERER_VIDEO_H) = h;
                    *(uint8_t *)((char *)renderer + NPA_RENDERER_NEEDS_GEOM_REBUILD) = 1;
                }
            }
        }
    }

    if (w <= 0 || h <= 0 || w > NPA_MAX_TEX_DIM || h > NPA_MAX_TEX_DIM) {
        npa_hdr_log("upload_textures received invalid frame dimensions", w);
        goto unlock;
    }

    NPASwFormatInfo fmt = npa_classify_sw_format(pix_fmt);
    int full_range = fmt.force_full || (color_range == NPA_AVCOL_RANGE_JPEG);
    int force_realloc = *(uint8_t *)((char *)renderer + NPA_RENDERER_NEEDS_TEX_ALLOC) != 0;
    id *slot_y = (id *)((char *)renderer + NPA_RENDERER_TEXTURE_Y);
    id *slot_cbcr = (id *)((char *)renderer + NPA_RENDERER_TEXTURE_CBCR);
    id *slot_cb = (id *)((char *)renderer + NPA_RENDERER_TEXTURE_CB);
    id *slot_cr = (id *)((char *)renderer + NPA_RENDERER_TEXTURE_CR);

    if (fmt.kind == NPA_SW_KIND_UNSUPPORTED) {
        static atomic_int npa_logged_sws_fallback;
        if (!atomic_exchange_explicit(&npa_logged_sws_fallback, 1, memory_order_relaxed)) {
            npa_hdr_log("falling back to npa_sws_scale -> YUV420P for format", pix_fmt);
        }
        int sws_ok = npa_upload_sws_fallback(device, slot_y, slot_cbcr, slot_cb, slot_cr,
                                             planes, w, h, pix_fmt, force_realloc);
        if (sws_ok) {
            *(uint8_t *)((char *)renderer + NPA_RENDERER_NEEDS_TEX_ALLOC) = 0;
        } else {
            npa_hdr_log("unsupported software pixel format; skipping upload", pix_fmt);
        }
        goto unlock;
    }

    int ok = 0;
    int created = 0;
    if (fmt.kind == NPA_SW_KIND_BIPLANAR) {
        int dst_16 = (fmt.depth > 8) || full_range;
        unsigned long fmt_y = dst_16 ? NPA_MTL_R16_UNORM : NPA_MTL_R8_UNORM;
        unsigned long fmt_c = dst_16 ? NPA_MTL_RG16_UNORM : NPA_MTL_RG8_UNORM;
        int cw = (w + ((1 << fmt.hsub) - 1)) >> fmt.hsub;
        int ch = (h + ((1 << fmt.vsub) - 1)) >> fmt.vsub;
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        id ty = npa_ensure_texture(device, slot_y, &created, fmt_y, w, h, force_realloc);
        id tc = npa_ensure_texture(device, slot_cbcr, &created, fmt_c, cw, ch, force_realloc);
        npa_replace_slot(slot_cb, NULL);
        npa_replace_slot(slot_cr, NULL);
        if (ty && tc) {
            ok = npa_upload_single_plane(ty, planes->data[0], planes->linesize[0],
                                         w, h, fmt.depth, fmt.shift_in, fmt.big_endian,
                                         full_range, 0, 0, 0, dst_16, 0)
              && npa_upload_single_plane(tc, planes->data[1], planes->linesize[1],
                                         cw, ch, fmt.depth, fmt.shift_in, fmt.big_endian,
                                         full_range, 1, 1, fmt.swap_uv, dst_16, 0);
        }
    } else if (fmt.kind == NPA_SW_KIND_PLANAR_YUV) {
        int dst_16 = (fmt.depth > 8) || full_range;
        unsigned long mtl_fmt = dst_16 ? NPA_MTL_R16_UNORM : NPA_MTL_R8_UNORM;
        int cw = (w + ((1 << fmt.hsub) - 1)) >> fmt.hsub;
        int ch = (h + ((1 << fmt.vsub) - 1)) >> fmt.vsub;
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        id ty = npa_ensure_texture(device, slot_y, &created, mtl_fmt, w, h, force_realloc);
        id tu = npa_ensure_texture(device, slot_cb, &created, mtl_fmt, cw, ch, force_realloc);
        id tv = npa_ensure_texture(device, slot_cr, &created, mtl_fmt, cw, ch, force_realloc);
        npa_replace_slot(slot_cbcr, NULL);
        if (ty && tu && tv) {
            ok = npa_upload_single_plane(ty, planes->data[0], planes->linesize[0],
                                         w, h, fmt.depth, 0, fmt.big_endian,
                                         full_range, 0, 0, 0, dst_16, 0)
              && npa_upload_single_plane(tu, planes->data[1], planes->linesize[1],
                                         cw, ch, fmt.depth, 0, fmt.big_endian,
                                         full_range, 1, 0, 0, dst_16, 0)
              && npa_upload_single_plane(tv, planes->data[2], planes->linesize[2],
                                         cw, ch, fmt.depth, 0, fmt.big_endian,
                                         full_range, 1, 0, 0, dst_16, 0);
        }
    } else if (fmt.kind == NPA_SW_KIND_GRAY) {
        int dst_16 = (fmt.depth > 8) || full_range;
        unsigned long fmt_y = dst_16 ? NPA_MTL_R16_UNORM : NPA_MTL_R8_UNORM;
        int cu = 0, cv = 0;
        id ty = npa_ensure_texture(device, slot_y, &created, fmt_y, w, h, force_realloc);
        id tu = npa_ensure_texture(device, slot_cb, &cu, NPA_MTL_R16_UNORM, 1, 1, force_realloc);
        id tv = npa_ensure_texture(device, slot_cr, &cv, NPA_MTL_R16_UNORM, 1, 1, force_realloc);
        npa_replace_slot(slot_cbcr, NULL);
        if (ty && tu && tv) {
            uint16_t neutral = 0x8000u;
            if (cu) npa_tex_replace_rows(tu, 0, 1, 1, &neutral, 2UL);
            if (cv) npa_tex_replace_rows(tv, 0, 1, 1, &neutral, 2UL);
            ok = npa_upload_single_plane(ty, planes->data[0], planes->linesize[0],
                                         w, h, fmt.depth, 0, fmt.big_endian,
                                         full_range, 0, 0, 0, dst_16, fmt.sample_step);
        }
    } else {
        if (!atomic_exchange_explicit(&npa_logged_non_yuv, 1, memory_order_relaxed)) {
            npa_hdr_log("converting non-planar YUV/RGB format to 16-bit BT.709 planar YCbCr", pix_fmt);
        }
        int cw = fmt.kind == NPA_SW_KIND_PACKED_422 ? ((w + 1) >> 1) : w;
        id ty = npa_ensure_texture(device, slot_y, &created, NPA_MTL_R16_UNORM, w, h, force_realloc);
        id tu = npa_ensure_texture(device, slot_cb, &created, NPA_MTL_R16_UNORM, cw, h, force_realloc);
        id tv = npa_ensure_texture(device, slot_cr, &created, NPA_MTL_R16_UNORM, cw, h, force_realloc);
        npa_replace_slot(slot_cbcr, NULL);
        if (ty && tu && tv) {
            if (fmt.kind == NPA_SW_KIND_PACKED_422) {
                ok = npa_upload_packed_422(ty, tu, tv, planes, w, h, &fmt, full_range);
            } else if (fmt.kind == NPA_SW_KIND_PAL8) {
                ok = npa_upload_pal8_to_planar16(ty, tu, tv, planes, w, h);
            } else if (fmt.kind == NPA_SW_KIND_AYUV64) {
                ok = npa_upload_ayuv64_to_planar16(ty, tu, tv, planes, w, h, fmt.big_endian, full_range);
            } else {
                ok = npa_upload_rgb_to_planar16(ty, tu, tv, planes, w, h, &fmt);
            }
        }
    }

    if (ok) {
        *(uint8_t *)((char *)renderer + NPA_RENDERER_NEEDS_TEX_ALLOC) = 0;
    } else {
        npa_hdr_log("software texture upload failed", pix_fmt);
    }

unlock:
    ((void (*)(void *))vtable[24])(frame);
    npa_host_mutex_call(mutex, 10);
    npa_host_mutex_call(mutex, 1);
}

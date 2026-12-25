# Internals

How the patch is put together and why the units are cut where they are. The
verification status and accepted artifacts live in
[Verification.md](Verification.md) and [`dev/acceptance.json`](../dev/acceptance.json);
the build, verify, and device-acceptance workflow is in
[`dev/README.md`](../dev/README.md).

## Bridge components and units

`LibASSBridge.dylib` replaces the app's 15 libass entry points with libass
0.17.5, using FreeType, HarfBuzz, FriBidi, fontconfig, and expat. FFmpeg is
replaced per unit; each unit uses one library generation. All bridge dylibs are
built from this repository and link only system libraries and frameworks
dynamically.

Counts below come from `manifests/*.json` (all five supported host manifests
carry identical domain/API/site cardinalities):

| `dylib` ID | Basename | Version / ABI | Domains (`APIs / call sites`) | Extra sites | Role |
| --- | --- | --- | --- | --- | --- |
| `libass` *(default)* | `LibASSBridge.dylib` | libass `0.17.5` | `libass` (`15 / 16`) | `2` | ASS/SSA subtitle engine and font-cache guard NOPs |
| `ffmpeg-full` *(default)* | `LibFFmpegFullBridge.dylib` | FFmpeg `4.4.9` | `ffmpeg-core` (`99 / 449`), `libswscale` (`5 / 13`), `libswresample` (`6 / 7`) = **`110 / 469`** | `0` | Whole FFmpeg 4.4.9 surface in one dylib |
| `ffmpeg-core` | `LibFFmpegCoreBridge.dylib` | FFmpeg `4.4.9` | `ffmpeg-core` (`99 / 449`) | `0` | Core only: demux, decode, encode, mux, bitstream filters |
| `ffmpeg-util` | `LibFFmpegUtilBridge.dylib` | FFmpeg `9.0.3` | `libswscale` (`5 / 13`), `libswresample` (`6 / 7`) = **`11 / 20`** | `0` | Scaler and resampler (typically paired with `ffmpeg-core`) |
| `ffmpeg-modern` *(opt-in)* | `LibFFmpegModernBridge.dylib` | FFmpeg `9.0.3` | `ffmpeg-demux` (`15 / 38`), `libswscale` (`5 / 13`), `libswresample` (`6 / 7`), `ffmpeg-subdecode` (`10 / 16`), `ffmpeg-codec` (`12 / 46`) = **`48 / 120`** | `0` | Input side: demux, subtitle/playback/probe/poster decode, scaler, resampler |
| `ffmpeg-out` *(opt-in)* | `LibFFmpegOutBridge.dylib` | FFmpeg `4.4.9` | `ffmpeg-hls` (`66 / 130`), `ffmpeg-spdif` (`11 / 11`), `ffmpeg-mjpeg` (`13 / 13`) = **`90 / 154`** | `0` | Output side: HLS session/muxer, SPDIF, poster MJPEG encoding (pairs with `ffmpeg-modern`) |
| `renderer-highbit` *(opt-in)* | `LibRendererHighBitBridge.dylib` | `1.0` (app 4.4 frame ABI) | `renderer-highbit` (`1 / 1`) | `0` | Software-decode 10/12/16-bit frame conversion to `x420`/`x422`/`x444`/`sv22`/`sv44` |
| `renderer-pp-hdr` *(opt-in)* | `LibRendererPPHDRBridge.dylib` | `1.0` (Metal renderer) | `renderer-pp-hdr` (`2 / 2`) | `5` | Post Processing Metal `RGBA16Float` HDR output, scaling kernels, and Debanding |
| `archive` *(opt-in)* | `LibArchiveBridge.dylib` | 7-Zip LZMA SDK `26.06` | `archive` (`3 / 4`) | `0` | `.7z` detection and streaming/`7zAES` extraction, `.iso` ghost-menu removal, path-traversal guards |

Selections whose call sites overlap are refused before anything is written
(`npabridge/manifest.py`):

- `ffmpeg-full` excludes `ffmpeg-util`, `ffmpeg-core`, `ffmpeg-modern`, and `ffmpeg-out`.
- `ffmpeg-modern` excludes `ffmpeg-util`, `ffmpeg-core`, and `ffmpeg-full`.
- `ffmpeg-core` excludes `ffmpeg-full`, `ffmpeg-modern`, and `ffmpeg-out`.
- `ffmpeg-out` excludes `ffmpeg-core` and `ffmpeg-full`, which already own its call sites at 4.4.9; it pairs with `ffmpeg-modern` (4.4.9 output beside the 9.0.3 input side).
- `libass`, `renderer-highbit`, `renderer-pp-hdr`, and `archive` are mutually disjoint and combine with any valid FFmpeg selection.

## Input executable identity

`npa-patch` identifies a supported decrypted executable with the normalized
SHA-256 stored as `main_pin_sha256` in its manifest. A whole-file hash is not a
stable identity: extraction tools may write different values to the inactive
`LC_ENCRYPTION_INFO_64.cryptsize` field and replace the embedded code signature
without changing the decrypted program.

This was confirmed with two nPlayer 3.13.0 executables whose whole-file hashes
differed only in `cryptsize` (`23445504` vs `4096`) and the `LC_CODE_SIGNATURE`
blob, while `cryptid` was zero in both and every manifest call site, old branch
target, dynamic stub, and extra-site guard matched.

The identity pin therefore requires a thin Mach-O with valid encryption and
code-signature commands, requires `cryptid == 0`, normalizes `cryptsize`, the
signature `datasize`, and the `__LINKEDIT` segment's `vmsize`/`filesize` (since
the signature blob resides inside `__LINKEDIT`), and excludes the signature
blob from the hash. Every other byte remains pinned. Parsing errors, encrypted
inputs, and any other byte change fail explicitly with no fallback.

Five host manifests are currently supported (listed in `HOST_MANIFESTS` in
`npabridge/renderer_bindings.py`):

| Manifest | App / bundle | `main_pin_sha256` | `main_sites` (UPnP / WebVTT / archive pwd / RAR cancel) |
| --- | --- | --- | --- |
| `manifests/nplayer-3.13.0.json` | nPlayer 3.13.0 (`com.newin.nplayer.basic`) | `c1f79c6a...3a2f5b74` | `0x100AE3C7C` / `0x100AEE024` / `0x100A778C8` / `0x100AD5C34` |
| `manifests/nplayer-plus-3.13.0.json` | nPlayer Plus 3.13.0 (`com.newin.nplayer`) | `9f3f873f...8d66395f` | `0x100283A8C` / `0x10028DE34` / `0x1002183E0` / `0x100275A44` |
| `manifests/nplayer-3.14.0.json` | nPlayer 3.14.0 (`com.newin.nplayer.basic`) | `af1daa30...3f9560f8` | `0x100AF1478` / `0x100AFBD68` / `0x100A860BC` / `0x100AE3594` |
| `manifests/nplayer-3.14.1.json` | nPlayer 3.14.1 (`com.newin.nplayer.basic`) | `367a6964...64a0276f` | `0x100AF24F8` / `0x100AFCF8C` / `0x100A870B4` / `0x100AE4614` |
| `manifests/nplayer-3.14.2.json` | nPlayer 3.14.2 (`com.newin.nplayer.basic`) | `cffa9e48...814008b7` | `0x100AD3510` / `0x100ADD5C4` / `0x100A6F1A0` / `0x100AC6684` |

Because Plus is a separate compilation with reordered functions, its site
table is re-derived from the two executables using `dev/tools/map_plus.py`
rather than copied. The `dlsym`/`dladdr` stubs and their expected thunk bytes
are manifest data (`dlsym_stub`, `dladdr_stub`, `dlsym_stub_thunk`,
`dladdr_stub_thunk`), so `preflight` checks the right stub per host. For
3.14.x binaries built with `LC_DYLD_CHAINED_FIXUPS`, LIEF binding entries may
omit `binding_class`; `npabridge/macho.py:_binding_targets` defaults those
entries to `STANDARD` so binding verification works across both legacy dyld
bind info and chained fixups.

## The payload and the units

`npa-patch` rewrites the app's call sites so they jump into a `__NPATCH_TEXT`
payload carried by the patched main binary. On first use a unit resolves the
dylib it needs: it checks that the file sits at the expected path and exports
the expected symbols, and if either check fails it publishes `OLD` for that
unit and leaves its slots null so the app's own implementation keeps running. A
call site belongs to exactly one unit, and no site is patched twice.

A **unit** is the granularity of that decision. Each unit covers one library
face and arbitrates its own state, so a failure in one never turns off another.
A dylib carries one or more units, and a unit is only installed when its dylib
is selected.

Each unit owns a state word in `__NPATCH_DATA`: `0` (never called), `2` (live /
`NEW`: the unit's code ran), or `3` (fell back / `OLD`). These can be inspected
at runtime from the installed binary's `__NPATCH_DATA` segment RVA plus the
manifest's unit offset (see [`dev/README.md`](../dev/README.md)).

## App-level sites

The hexadecimal addresses below are for **standard nPlayer 3.13.0**; Plus
3.13.0, 3.14.0, 3.14.1, and 3.14.2 carry their corresponding mapped addresses in their
respective manifests.

The UPnP/SSDP retiming is declared in `main_sites`, so every selection carries
it: at `0x100AE3C7C`, the discovery loop's empty `select()` retry wait changes
from 1000 ms to 50 ms (`MOVZ W0, #1000` → `MOVZ W0, #50`).

The embedded WebVTT subtitle fix is the second `main_sites` entry: at
`0x100AEE024` in `FFmpegDemuxer::ParseStreams`, the subtitle codec allowlist
bitmask changes from `MOVZ W9, #0x2101` (`0x52842029`) to `MOVZ W9, #0x2301`
(`0x52846029`), setting only bit 9 (`AV_CODEC_ID_WEBVTT = 96265`) while keeping
`EIA_608` and `SAMI` excluded. Because the host's bundled FFmpeg 4.4.5 already
includes `ff_webvtt_decoder` (outputting `SUBTITLE_ASS`), keeping this patch in
`main_sites` fixes embedded WebVTT for every selection with no bridge-dylib
dependency.

Two host archive-extraction bug fixes occupy the third and fourth `main_sites`
entries:

- **Encrypted archive `_ARCHIVE_PASSWORD_` double percent-encoding** (`0x100A778C8`
  in `sub_100A777FC`): passes the raw `textField.text` (`X25`, or `X24` on 3.14.2)
  instead of the pre-escaped string (`X26`, or `X25` on 3.14.2) to
  `+[NSURLQueryItem queryItemWithName:value:]` (`MOV X3, X26` → `MOV X3, X25`,
  `0xAA1A03E3` → `0xAA1903E3`; `0xAA1903E3` → `0xAA1803E3` on 3.14.2), preventing
  `NSURLComponents.URL` from percent-encoding `%` a second time for passwords
  containing reserved characters.
- **RAR extraction cancel false `"No error"` alert** (`0x100AD5C34` in
  `sub_100AD4FB0`): changes the cancel branch's zeroing of the status register
  (`MOVZ W26, #0` on 3.13.0 / Plus, `MOVZ W21, #0` on 3.14.x) to `B +0x34`
  (`0x1400000D`), jumping directly to `RARCloseArchive` so cancelling does not
  trigger the failure alert path with error code `0`.

The font guards at `0x100A0392C` and `0x100ACBC14` belong to
`libass.extra_sites`. They become NOPs only when `LibASSBridge.dylib` is
installed. The app's subtitle wrapper records "fonts already set" at
`wrapper+0x1C`; removing the guards lets later media re-register attachments.
Both LibASS build modes handle that repeated font loading (see
[Libass-fonts.md](Libass-fonts.md)). Selections without `libass` retain the
original guards.

Every instruction site is rejected unless the existing word matches `expected`.

## Why the units are cut this way

- `ffmpeg-core` is deliberately one unit covering libavutil, libavcodec, and
  libavformat together: the app reads those structures directly, so half a swap
  would let one library interpret the other's memory layout.
- `ffmpeg-full` (4.4.9) carries `ffmpeg-core` plus the scaler and resampler
  units so a scaler failure does not take the demuxer with it while all three
  share one libavutil.
- `ffmpeg-modern` (9.0.3) carries five units: `ffmpeg-demux` is a demux-only
  slice of 9.0.3 libavformat serving the pure-playback demuxer and the loader
  for external subtitle files; `ffmpeg-codec` is the matching slice of 9.0.3
  libavcodec for playback, probe, and poster software decoders; both sit behind
  translated legacy-shaped shadow contexts, and post-4.4 `AVCodecID` values cross
  that 4.4 boundary as reversible positive synthetic IDs (`0x40000000 | modern`)
  so the host keeps those tracks and the 9.0.3 decoders recover the real ID.
  `ffmpeg-subdecode` decodes
  subtitles through 9.0.3. `libswscale` and `libswresample` replace the scaler
  and resampler. All but one demux site overlap `ffmpeg-core`'s demux face,
  with `avformat_seek_file` added (never bound by `ffmpeg-core`).
- `ffmpeg-util` (9.0.3) exists so the 4.4.9 core can be paired with a 9.0.3
  scaler/resampler without touching avcodec; it carries only those two units.
- `ffmpeg-out` (4.4.9) carries `ffmpeg-hls`, `ffmpeg-spdif`, and `ffmpeg-mjpeg`
  in one 4.4.9 closure serving three subsystems (MediaServer HLS session/muxer,
  digital audio passthrough, and poster/cover encoding). Keeping them in one
  dylib shares the closure while letting each unit fall back independently.

### `renderer-highbit`

`renderer-highbit` is a standalone opt-in dylib for the software-decode path.
Its single call site passes the app's `media::FFmpegVideoFrame` wrapper to
`npa_renderer_create_pixel_buffer`; the bridge reads guarded
width/height/format/`AVFrame` fields at `+0x18/+0x1C/+0x2C/+0x40`. It:

- copies P010 frames (161) and packs planar `YUV420P10LE` (64), `YUV422P10LE`
  (66), and `YUV444P10LE` (70) frames into `x420`, `x422`, and `x444` Core
  Video pixel buffers;
- maps planar `YUV420P12LE` (125), `YUV422P12LE` (129), `YUV444P12LE` (133),
  `YUV420P16LE` (47), `YUV422P16LE` (49), and `YUV444P16LE` (51) frames to
  16-bit bi-planar Core Video buffers: 4:2:0 and 4:2:2 use `sv22` (4:2:0
  chroma rows are duplicated vertically), and 4:4:4 uses `sv44`;
- shifts limited-range 12-bit samples left four bits, preserves limited-range
  16-bit samples, and explicitly scales full-range inputs into video range:
  luma maps to `4096..60160` and chroma maps around `32768` into `4096..61440`,
  matching the ranges documented for `sv22` and `sv44` in the iPhoneOS
  CoreVideo header;
- preserves BT.709/BT.2020 primaries, transfer, and matrix attachments;
- logs and calls the app's original converter for all other frame formats.

The pixel-buffer pool cache is keyed by width, height, and target Core Video
format. It links only CoreVideo and CoreFoundation and does not import FFmpeg
bridge symbols; compile-time headers pin the fixed `AVFrame` layout and
pixel-format constants to FFmpeg 4.4 ABI. The original converter is resolved
from the caller's image via `dladdr` using the read-only `__npa_renderer`
binding table (see below).

### `renderer-pp-hdr`

`renderer-pp-hdr` is the high-bit-depth, HDR, scaling, and debanding bridge
for the Metal renderer path that runs only while Post Processing is enabled. It
carries no FFmpeg code and stays separate from `renderer-highbit` so both paths
can be toggled independently.

Its **5 `extra_sites`** change the layer and pipeline pixel format from
`BGRA8Unorm` (`80`) to `RGBA16Float` (`115`), request `x420` instead of `420v`
from VideoToolbox, and force the HDR gate on. It exports **2 APIs**
(`bridge/renderer-pp-hdr.exports`):

- **`npa_renderer_pp_hdr_shader_source`**: rewrites the runtime-generated MSL.
  HDR branches drop the Hable tone map and sRGB OETF so PQ keeps `nits / 100`
  and HLG keeps its nominal 12× range; SDR branches apply a BT.709/sRGB EOTF;
  `half4`/`half3` widen to `float`. For SDR sRGB decoding, it uses Apple's
  piecewise transfer function (`c / 12.92` for `c <= 0.04045`,
  `((c + 0.055) / 1.055)^2.4` above) to preserve zero and low-light values when
  writing linear output (see the
  [Apple Metal Shading Language specification, sRGB texture conversions](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)).
  The `CAMetalLayer` then receives a linear extended colour space,
  `wantsExtendedDynamicRangeContent`, and `CAEDRMetadata` for the active
  transfer. Shader anchors are matched literally; if any anchor is missing (or
  for the 3D variant that mixes two eyes), the host's shader and layer settings
  are preserved.
- **`npa_renderer_pp_hdr_draw`**: wraps the host draw to manage pre-pass
  execution, texture isolation, mutex serialization, and geometry-derived
  scaling parameters.

#### Scaling kernels and debanding

`npa_renderer_pp_hdr_shader_source` also bakes optional separable scaling
kernels into the MSL according to shared preferences (`PPVideoScaleKernel` and
`PPVideoScaleKernelUpscale`, with `0` keeping the host's bilinear sampling):
Catmull-Rom, Mitchell, Keys (`a=-0.75`), Lanczos2, Lanczos3, B-Spline,
Spline36, and Spline64. Catmull-Rom, Mitchell, Keys, and B-Spline share one
Mitchell–Netravali `(B, C)` cubic function.

- A full-screen horizontal pre-pass reconstructs each plane at the effective
  video width derived from the host vertices while retaining source height; the
  final fragment filters vertically and applies host fit/crop geometry once.
  Fractional fitted widths keep horizontal interpolation in the final pass.
- Adjacent same-sign tap pairs fold into one bilinear fetch; B-Spline is the
  only fully non-negative kernel. Optional anti-ringing
  (`PPVideoAntiRinging` / `PPVideoAntiRingingUpscale`) clamps to the two center
  texels, and anti-aliasing (`PPVideoAntiAliasing`) widens downscale support
  according to its footprint ratio (capped at `16.0f`).
- Pre-pass activation follows the compiled library so mid-playback preference
  changes cannot mismatch stages. A mutex protects shared caches and
  `npa_renderer_pp_hdr_draw` snapshots `0x280` bytes of host state under the
  host upload mutex, using private texture slots throughout while preserving
  host ARC ownership. The upload mutex stays held across both passes and the
  synchronous host draw (representing the already-held lock without reentry);
  if a missing drawable bypasses the host wait, the wrapper waits for the
  submitted pre-pass and logs before returning.
- Scaling direction and support use source dimensions divided by the effective
  video extent computed once per draw; the final pass receives fractional video
  height in an extended copy of the color-control buffer without mutating the
  host buffer.
- `PPVideoDebanding` (default off) enables one libplacebo-style source-plane
  debanding iteration before scaling and color conversion (threshold `3/1000`,
  radius `16`, no grain), compatible with both bilinear sampling and custom
  kernels. Source-sized debanding results and horizontal intermediates use
  `R16Unorm`/`RG16Unorm`. Both preprocessing stages share one command buffer,
  and textures/pipelines are reused until library, dimensions, or format change.
  No dithering is applied to the `RGBA16Float` output.

With Post Processing disabled the app renders via `AVSampleBufferRenderer` and
this dylib is never called. Below iOS 16 (no `CAEDRMetadata`), HDR output stays
tone-mapped while an explicitly selected scaling kernel can still rewrite
sampling.

### Renderer read-only binding table (`__npa_renderer`)

Both `renderer-highbit` and `renderer-pp-hdr` carry a generated
`__TEXT,__npa_renderer` section (`npabridge/renderer_bindings.py`) containing
48-byte records (`pin[32], original, caller`) for **all five supported host
manifests** listed in `HOST_MANIFESTS`. Build verification checks every record;
packaging checks the selected host. An unrecognized caller logs an error and
returns `NULL` (compatible with LiveContainer, where dyld image 0 is the
container executable).

### `archive`

`archive` is a standalone opt-in dylib (`LibArchiveBridge.dylib`) that adds
`.7z` detection and extraction, hides the unsupported `.iso` Extract context
menu item, and wraps host extraction with path-traversal guards. It exports
**3 APIs** across **4 call sites** (`bridge/archive.exports`):

- **`npa_archive_is_extension`**: parses Darwin ARM64 libc++ `std::string`
  (both SSO inline and heap layouts) and matches `zip`, `rar`, or `7z`
  case-insensitively (2 call sites).
- **`npa_archive_url_can_extract`**: single-argument ABI reading only `X0`
  (`NSURL *`); the host stub site omits `X1` (`SEL`), so the implementation
  never touches `X1`. Returns `YES` only for `zip`, `rar`, and `7z` (dropping
  `.iso`).
- **`npa_archive_extract_invoke`**: copies `src_url` before stripping
  `_ARCHIVE_NAME_` (second percent-decode) and `_ARCHIVE_PASSWORD_` so the
  original URL stays intact for delegation. Known `zip`/`rar` names delegate
  straight to the host extractor without opening a probe stream; `7z` and
  unknown names sniff magic bytes through a 4 MiB `net::BufferedStream`.
  - `.7z` magic runs the single-pass solid streaming extractor with `7zAES`
    decryption (including `-mhe=on` encrypted headers) and maps missing/wrong
    password errors to native `ZipError` codes `26`/`27` to reuse the host
    password dialogs; `Zip`/`RAR` magic delegates to the host; unknown magic
    fails with `ZipError` `19`.
  - Delegated calls wrap the host `ExtractCallback` with an Itanium
    virtual-base vtable layout (`vptr[-3]` `vbase_offset` plus `AddRef`/
    `Release` stubs) that validates every entry path inside the destination
    root, converts escapes to `ZipError` `18`, and suppresses `OnCompletion`
    after any failure.

### Archive read-only binding table (`__npa_archive`)

`archive` carries a generated `__TEXT,__npa_archive` section
(`npabridge/archive_bindings.py`) of 104-byte records (`pin[32]` plus 9
`uint64_t` RVAs: `caller`, `original_invoke`, `url_copy`, `url_destroy`,
`url_get_query`, `url_remove_query`, `client_open_stream`,
`buffered_stream_init`, `task_is_canceled`) for **all five supported host
manifests**. Build verification checks every record; the caller is resolved
through `dladdr(__builtin_return_address(0), ...)` for LiveContainer
compatibility.

## What each dylib links

Every dylib links only system libraries and frameworks dynamically; third-party
notices are in [`THIRD-PARTY.md`](../THIRD-PARTY.md).

- `LibASSBridge.dylib`: statically links libass 0.17.5, FreeType, HarfBuzz,
  FriBidi, fontconfig, and expat.
- `LibFFmpegFullBridge.dylib` and `LibFFmpegCoreBridge.dylib`: statically link
  FFmpeg 4.4.9 (core omits `libswscale`; internal `libswresample` objects are
  still pulled in by `libavcodec`, though the core dylib exports neither
  `sws_*` nor `swr_*`) plus libdav1d 1.5.4
  and `Security.framework` (SecureTransport TLS). Both pin dav1d 1.5.4 because
  the app's dav1d is 1.x (API 6) and FFmpeg 4.4 selects its decoder config from
  `FF_DAV1D_VERSION_AT_LEAST(6,0)`.
- `LibFFmpegUtilBridge.dylib`: statically links the `--disable-everything`
  FFmpeg 9.0.3 build of libavutil, libswscale, and libswresample.
- `LibFFmpegModernBridge.dylib`: statically links FFmpeg 9.0.3 (libavutil,
  libavcodec, libavformat, libswscale, libswresample) with libdav1d 1.5.4 for AV1
  and `Security.framework`.
- `LibFFmpegOutBridge.dylib`: statically links the same FFmpeg 4.4.9 closure as
  `ffmpeg-core`/`ffmpeg-full`, with direct branches and no shadow translation.
- `LibRendererHighBitBridge.dylib`: links CoreVideo and CoreFoundation only;
  frame layout and pixel-format constants are compile-time pinned to the app's
  FFmpeg 4.4 headers.
- `LibRendererPPHDRBridge.dylib`: links QuartzCore, CoreGraphics, and
  Foundation only; no FFmpeg dependency and no static closure.
- `LibArchiveBridge.dylib`: statically links the 21 Public Domain pure-C
  modules of 7-Zip LZMA SDK 26.06 (`liblzma7z.a`) and dynamically links system
  `libbz2`, `Foundation`, `libobjc`, and `libSystem`.

## Fallback

Falling back is per unit and occurs on that unit's first call: the app runs its
own implementation for every call site of that unit, and the unit's state word
reads `3` (`OLD`). Removing one dylib turns off every unit it carries and
nothing else. [`dev/acceptance.json`](../dev/acceptance.json) records the
whole-dylib A/B for each accepted selection, and
[Verification.md](Verification.md) summarizes what has been verified.

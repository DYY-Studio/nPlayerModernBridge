# Verification status

> [!Warning]
> Every result recorded before 2026-09-26 was produced with a dispatch payload
> that never activated: a successful `dladdr` was read as a failure and the
> basename scan stopped at the first slash, so every unit stayed on the app's
> own library. Those entries are void; see the `invalidated` section of
> [`dev/acceptance.json`](../dev/acceptance.json).

Historical device and PlayCover runtime measurements below were executed on
**nPlayer 3.13.0** and **nPlayer Plus 3.13.0** against the **FFmpeg 4.4.8 /
9.0.2** closures in use at the time. The **nPlayer 3.14.0 / 3.14.1 / 3.14.2** manifests
and the **FFmpeg 4.4.9 / 9.0.3** point-release bumps have completed local
closure compilation, full `preflight`, and end-to-end static/packaging checks
(22–59 checks depending on selection), **not** new device or PlayCover
runtime runs.

## Host and module verification matrix

### Host builds

| Host build | Bundle ID | Static `preflight` & packaging | Device / PlayCover runtime |
| --- | --- | --- | --- |
| nPlayer 3.13.0 | `com.newin.nplayer.basic` | Passed (`4.4.8`/`9.0.2` historically; `4.4.9`/`9.0.3` bump) | Verified on device (iPhone SE 3rd Gen, iOS 17.7.2, LiveContainer 3.7.2) and PlayCover with `4.4.8`/`9.0.2` |
| nPlayer Plus 3.13.0 | `com.newin.nplayer` | Passed (21 checks `libass`-only; 28 checks default) | Default artifact behavioural pass on iPhone SE 3rd Gen, iOS 17.7.2, LiveContainer 3.7.2 (no state-word read) |
| nPlayer 3.14.0 | `com.newin.nplayer.basic` | Passed (local closure build, full `preflight`, 28/59 static & packaging checks) | Not yet runtime-tested |
| nPlayer 3.14.1 | `com.newin.nplayer.basic` | Passed (local closure build, full `preflight`, 28/59 static & packaging checks) | Not yet runtime-tested |
| nPlayer 3.14.2 | `com.newin.nplayer.basic` | Passed (local closure build, full `preflight`, 28/59 static & packaging checks) | Not yet runtime-tested |

### Bridge modules

| Module | Current version | Historical runtime evidence (3.13.0) | Current `4.4.9` / `9.0.3` status |
| --- | --- | --- | --- |
| `libass` | `0.17.5` | Device + PlayCover pass (`NEW`, `\kt`, font guards, A→B→A) | Active default; unchanged upstream version |
| `ffmpeg-full` | `4.4.9` | Device pass on `4.4.8` (P010/HEVC, HTTPS HLS, AV1, seek, AirPlay; `rtmps`/`rtsp` unavailable) | Closure built, `preflight` + packaging passed; runtime not re-run |
| `ffmpeg-core` | `4.4.9` | Device pass on `4.4.8` (split selection with `ffmpeg-util` 9.0.2) | Closure built, `preflight` + packaging passed; runtime not re-run |
| `ffmpeg-util` | `9.0.3` | Device pass on `9.0.2` (with P010 pixel-format translation fix `05423b2`) | Closure built, `preflight` + packaging passed; runtime not re-run |
| `ffmpeg-modern` | `9.0.3` | Device pass on `9.0.2` (demux, subdecode, codec incl. AC3 fix) | Closure built, `preflight` + packaging passed; runtime not re-run |
| `ffmpeg-out` | `4.4.9` | Partial on `4.4.8`: `ffmpeg-mjpeg` `NEW`, `ffmpeg-spdif` `NEW`/fallback under flag drive, `ffmpeg-hls` site/build-only (un-drivable in test env) | Closure built, `preflight` + packaging passed; runtime not re-run |
| `renderer-highbit` | `1.0` | PlayCover pass (Main10 `x420`, planar 10-bit `x422`/`x444`, 12/16-bit `sv22`/`sv44`) | Host tables checked for all 5 manifests; final panel precision / EDR unvalidated |
| `renderer-pp-hdr` | `1.0` | PlayCover `CAMetalLayer` + 16/16 `x420` + device HDR vs PP-off visual pass | Host tables checked for all 5 manifests; scaling/debanding shaders covered by local probes |
| `archive` | `26.06` | Not yet device/PlayCover runtime-tested | `liblzma7z.a` + `LibArchiveBridge.dylib` verified; 5-host `npa-patch` (22/36/59 checks) and macOS/Catalyst probes passed |

## Regression anchors (`packaged_main_sha256`, nPlayer 3.13.0)

IPA zip SHA-256 varies with file timestamps; `packaged_main_sha256` is the
byte-stable regression anchor for a given input and selection. Every selection
carries `main_sites` (UPnP retiming, embedded WebVTT, archive password raw
query value, and RAR extraction cancel branch); `libass.extra_sites`
(the two font guards) apply only when `libass` is selected.

| Selection (`--dylib`) | Current `packaged_main_sha256` | Notes / historical values |
| --- | --- | --- |
| `libass` | `bd0f150ec2116879f861d412fed8fcf128340e2c4bc6bc8244375c4bfb5d5746` | Asserted by `tests/test_patch.py`; pre-archive `main_sites`: `a9be8ae9...`; pre-WebVTT: `09dcc851...` |
| `ffmpeg-util` | `e76652154b8bda8703f9d2bc2811c99731bf26d975595f6b4c7e977a3f3bc8be` | Pre-archive `main_sites`: `a5a2859c...`; pre-WebVTT: `c13540cd...`; retains original font guards |
| `libass` + `ffmpeg-util` | `92bf5569a478555c74c70e29851b17d47aa43d797215f0f2ca1d0e907b138af4` | Pre-archive `main_sites`: `8bf0e03b...`; pre-WebVTT: `a1758f79...` |
| `libass` + `ffmpeg-full` *(default)* | `803107449d70eb02a98aa747b8f6f2d611bf8a602e57bc115a89f7ace7deca4e` | Asserted by `tests/test_patch.py`; pre-archive `main_sites`: `c0042fb3...`; pre-WebVTT: `0ab724dc...` |
| `libass` + `ffmpeg-core` + `ffmpeg-util` | `9bb6e8c31a4e34425f085c132e99979237501aadde3ba763ea2571b325c71daf` | Asserted by `tests/test_patch.py`; pre-archive `main_sites`: `f56d4ce0...`; pre-WebVTT: `458c32b0...` |
| `libass` + `ffmpeg-modern` | `ecaf619f49e8d91303aa8c2cb34ea2a4773fe75bd27ab582b48474c8acdc796f` | Pre-archive `main_sites`: `ee666504...`; pre-WebVTT: `7dc25fb5...` |
| `libass` + `ffmpeg-modern` + `ffmpeg-out` | `b262c7681c2f098613337a8e187b1be3363f47070789e2ff3e576a451b3fc30e` | Pre-archive `main_sites`: `5e84dd01...`; pre-WebVTT: `52aa495e...` |
| `archive` | `8180e9824c12356e43ca79d8be1cfae5808c9e89f33f5ffd8b702132e3265d85` | Standalone opt-in `archive` (22 checks) |
| `libass` + `ffmpeg-full` + `archive` | `19943fe2bb945d78204b01002d1f7fdc38f0194562e7dc4fb382ecb40ab94b2d` | Default + `archive` (36 checks) |
| `libass` + `ffmpeg-modern` + `ffmpeg-out` + `renderer-highbit` + `renderer-pp-hdr` + `archive` | `2ee692c5975456a3fe77b26f11c83bd521da7d327a769b50e95d7127750a9671` | 6-dylib maximum concurrent set (59 checks) |

## Module verification notes

### Dispatch and whole-unit fallback

The 2026-09-26 dispatch fix treats a `dladdr` success as a success and compares
the final path component of `dli_fname`. On device (iPhone SE 3rd generation,
iOS 17.7.2, LiveContainer 3.7.2), every unit state word reads `2` (`NEW`), and
removing a bridge dylib switches every unit it carries to `3` (`OLD`) while
other dylibs keep `NEW`. The standalone smoke app ends with `SMOKE: PASS`.

### `libass` and font lifecycle guards

On device, the `\kt` probe renders libass 0.17 behaviour (`\kt` was added in
0.17.0; bundled 0.13.7 ignores it). Pixel differences from 0.13 are expected.
Initial font caching dropped from about 1.3 s to 12 ms in our PlayCover test
with 95 bundled fonts.

The two font guards belong to `libass.extra_sites`, so only selections with
`libass` convert them to NOPs; FFmpeg-only artifacts retain the original
instructions. See [Libass-fonts.md](Libass-fonts.md) for `libass-patch` vs
`bridge-isolation` validation (same-family A→B→A replacement and track-switch
tests).

### `ffmpeg-core`, `ffmpeg-full`, and `ffmpeg-out` (4.4.x)

- **TLS via SecureTransport**: the app's own FFmpeg links OpenSSL. Without TLS,
  HTTPS M3U8 HLS failed completely on the default selection (no duration, no
  stream data, hardware decode falling over to software), whereas HTTP HLS and
  HTTPS direct URLs (handled by curl) worked. Enabling
  `--enable-securetransport` and linking `Security.framework`
  (`deps/ffmpeg-core.lock.json`) provides `ff_tls_protocol` and
  `ff_https_protocol`; HTTPS HLS passes on device (see also
  [`dev/ffmpeg-core-enable-set.md`](../dev/ffmpeg-core-enable-set.md)).
- **4.4.8 device matrix (`ffmpeg-core` / `ffmpeg-full`)**: P010/HEVC (hardware
  and software), AV1 software decode via libdav1d, audio, `mkv`/`webm`/`mp4`/
  `mpeg`/`ts`/`wmv` containers, `mpeg1`/`vp8`/`wmv3` software decode,
  continuous playback, seek, thumbnails, speed change, and AirPlay playback all
  passed on `4.4.8`. Because `ffmpeg-full` runs `sws_*`/`swr_*` on 4.4.x, P010
  scaling requires no enum translation. SPDIF passthrough, `rtmps`, and `rtsp`
  could not be corroborated (no passthrough output chain or test servers) and
  are recorded as unavailable.
- **UPnP/SSDP retiming (`main_sites`)**: without retiming, empty `select()`
  retries in the discovery loop stalled playback start by ~1 s on VP9 4K60
  (`sleep ms=1000`, `enqueue-gap 1004`, PTS continuous). Retiming `0x100AE3C7C`
  (3.13.0) from `1000` ms to `50` ms removes the stall on both the default and
  `libass`-only selections; leaving the constant at `1000` reproduces the stall
  even with `ffmpeg-full` installed.
- **`ffmpeg-out` (4.4.8 runtime pass, 90 APIs / 154 call sites)**: carries
  `ffmpeg-hls`, `ffmpeg-spdif`, and `ffmpeg-mjpeg` with no shadow translation
  and coexists in-process with the 9.0.2 input side (`ffmpeg-modern` + AC3 +
  subtitle left all six 9.0.2-side units `NEW` without crash). Info-panel poster
  generation read `ffmpeg-mjpeg` `NEW`; an in-process drive raising the SPDIF
  flag read `ffmpeg-spdif` `NEW` (and `OLD` with the dylib removed, without
  byte-asserting muxer output). `ffmpeg-hls` could not be driven in that
  environment (the app trapped before `MediaServer::CreateHLSSession`) and holds
  site/build-level evidence only.

### `ffmpeg-util` and `ffmpeg-modern` (9.0.x)

- **P010 `AVPixelFormat` translation (`ffmpeg-util` / `ffmpeg-modern`)**:
  FFmpeg 4.4 numbers three `AVPixelFormat` entries removed in 9.0.2, shifting
  `AV_PIX_FMT_P010LE` onto `AV_PIX_FMT_GBRAP12LE` and causing P010/HEVC
  thumbnails to crash on iOS or render green/corrupted on macOS. Translating
  legacy format values in the swscale shims (commit `05423b2`) resolved this;
  P010/HEVC thumbnails, playback, H.264/AVC, and audio passed on device with
  expected minor HDR tone-mapping differences (the app never calls
  `sws_setColorspaceDetails`).
- **Decode faces (`ffmpeg-modern`, 2026-09-27 on 9.0.2)**: `ffmpeg-subdecode`
  (10 APIs / 16 call sites) and `ffmpeg-codec` (12 APIs / 46 call sites) joined
  `ffmpeg-demux`, `libswscale`, and `libswresample`. During testing, AC3
  playback aborted because `AudioToolboxDecoder`'s builder (`sub_100B63FA4`)
  passed a 4.4.5 `AVCodecParameters` allocated at `0x100B63FFC` into a claimed
  `avcodec_parameters_from_context` site. Claiming `0x100B63FFC`/`0x100B64020`
  (while keeping the context pair `0x100B63FF4`/`0x100B63E5C` and `to_context`
  on 4.4.5) fixed the abort and passed on device. Details live in
  [`dev/acceptance.json`](../dev/acceptance.json).

### `renderer-highbit`

Tested under PlayCover against the Main10 software-decode fixture and planar
10/12/16-bit samples. Both the embedded v3 build (UUID
`747CE7F4-08B2-31BA-B919-9DCF5912E102`) and the separated modular
`LibRendererHighBitBridge.dylib` (UUID `D43CDF44-C1E5-3C91-8922-6E0C90B3470C`)
produced `x420` (`0x78343230`) for 24/24 observed Main10 enqueues.

| Software frame | Output Core Video format |
| --- | --- |
| P010 / planar 10-bit 4:2:0 | `x420` |
| planar 10-bit 4:2:2 / 4:4:4 | `x422` / `x444` |
| planar 12-bit or 16-bit 4:2:0 / 4:2:2 | `sv22` |
| planar 12-bit or 16-bit 4:4:4 | `sv44` |

Every tested sample reached `readyForDisplay=true`, status `1` (`Rendering`),
and `error=null`, with normal playback reported by the user. Unit tests cover
chroma-row duplication for 12/16-bit 4:2:0 → `sv22` and full-to-video-range
scaling. Final panel precision and EDR output were not validated.

### `renderer-pp-hdr`

Measured on the installed 3.13.0 artifact under PlayCover using the hook-free
reader `nPlayerFridaHook/probe-renderer-pp-hdr.py`:

| State | `CAMetalLayer` reading |
| --- | --- |
| Before playback | `pixelFormat=115`, `ExtendedLinearSRGB`, `wantsEDR=false`, no metadata |
| Sol Levante (PQ / BT.2020) | `pixelFormat=115`, `ExtendedLinearITUR_2020`, `wantsEDR=true`, `CAEDRMetadata` |
| `sample-20s-contained.mkv` (SDR) | `pixelFormat=115`, `ExtendedLinearSRGB`, `wantsEDR=true`, no metadata |

`nPlayerFridaHook/probe-10bit-output.py` recorded 16/16 decoded frames as
`x420` (`0x78343230`) with no null buffers and no `[npa-pp-hdr]` fallback log
lines. On a real device, with Post Processing enabled, the unpatched app
renders HDR dim while this artifact matches the PP-disabled appearance; playing
PQ then SDR in one session leaves no stale EDR metadata. See the
`renderer-pp-hdr` entry in [`dev/acceptance.json`](../dev/acceptance.json).

> [!Note]
> **Frida probe hazard:** do not `Interceptor.attach` `renderer-pp-hdr`
> exports. The bridge locates its original target via
> `__builtin_return_address(0)` (`x30`); a Frida trampoline replaces `x30`,
> causing the `__npa_renderer` lookup to fail, return `nil`, and abort the host
> in `MTLReportFailure`.

### `archive`

`LibArchiveBridge.dylib` (7-Zip LZMA SDK `26.06` pure-C subset) and its
`main_sites` fixes (archive password raw query value and RAR extraction cancel
branch) are verified statically and with local probes, **not** yet on a real
device or PlayCover (so `dev/acceptance.json` has no `archive` entry yet):

- **Dependency & bridge verification**: `build/deps/lzma/lib/liblzma7z.a` and
  `build/LibArchiveBridge.dylib` pass `verify` with zero initializers, clean
  host-path hygiene, 3 exact exports, and valid `__npa_archive` tables across
  all five hosts.
- **Local runtime probes**: `tests/test_archive_7z.py` (27 tests) exercises
  solid LZMA2/BCJ/ARM64/BCJ2/LZMA/PPMd/BZip2 extraction, `7zAES` data and
  `-mhe=on` encrypted headers, strict `NO_PASSWORD`/`WRONG_PASSWORD`/`CORRUPT`
  separation, path-traversal blocking, and mid-stream cancellation against
  `7zz`. `tests/test_archive_bridge.py` exercises `std::string` SSO/heap
  matching, single-argument `canExtract` ABI (`.7z`=YES, `.iso`=NO), the
  Itanium virtual-base `ExtractCallback` wrapper, simulated end-to-end
  `npa_archive_extract_invoke`, double percent-decode of `_ARCHIVE_NAME_`, and
  encoded traversal rejection.
- **5-host end-to-end `npa-patch` matrix** (clean decrypted IPAs): `archive`
  (22 checks), `libass` + `ffmpeg-full` + `archive` (36 checks), and the
  6-dylib maximum concurrent set (`libass` + `ffmpeg-modern` + `ffmpeg-out` +
  `renderer-highbit` + `renderer-pp-hdr` + `archive`, 59 checks) all passed on
  `3.13.0`, `Plus 3.13.0`, `3.14.0`, `3.14.1`, and `3.14.2`.

### nPlayer Plus 3.13.0

`manifests/nplayer-plus-3.13.0.json` (pin `9f3f873f...8d66395f`) is re-derived
from the standard 3.13.0 binary using `dev/tools/map_plus.py` (~23% of
functions byte-identical, reordered layout). `preflight` passes for the default
and every single-dylib selection; end-to-end `npa-patch` passes 21 checks
(`libass`-only) and 28 checks (default `libass` + `ffmpeg-full`).

The default Plus artifact was device-tested (iPhone SE 3rd Gen, iOS 17.7.2,
LiveContainer 3.7.2): `\kt`, faster initial font loading, font-guard
re-registration across sequential playback, SRT, embedded ASS, Matroska
embedded fonts, continuous playback, and seek all passed with no crash. No unit
state words were read for Plus, so this is behavioural evidence
(`dev/acceptance.json`, `nplayer-plus`).

### nPlayer 3.14.0, 3.14.1, and 3.14.2

`manifests/nplayer-3.14.0.json` (pin `af1daa30...3f9560f8`),
`manifests/nplayer-3.14.1.json` (pin `367a6964...64a0276f`), and
`manifests/nplayer-3.14.2.json` (pin `cffa9e48...814008b7`) add host mappings
plus `LC_DYLD_CHAINED_FIXUPS` binding compatibility (`npabridge/macho.py`).
Local closure compilation, full `preflight`, and end-to-end static and
packaging checks passed. None of these 3.14.x builds has been runtime-tested on
a device or PlayCover yet.

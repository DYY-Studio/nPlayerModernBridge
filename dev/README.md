# Developer material

Everything here exists to build or re-verify the bridge, not to patch an IPA.
The public flow (`npa-patch`) never touches this directory.

- `smoke/` + `tools/smoke.py` — the BridgeSmoke app that proves the 15-export
  ABI contract on a device. Requires Xcode and the iOS SDK.
- `smoke_package.py` — pseudo-signs and packages that app bundle.
- `tools/phase_a.py`, `tools/phase_b.py` — run the two layout stages separately
  to isolate a failure. `npa-patch` runs the same functions in one pass.
- `tools/map_plus.py` — re-derive the standard site table for the nPlayer Plus
  build: pair functions between the two executables by branch-normalized
  fingerprints, map the address table, verify every result with the preflight
  rule, and write `manifests/nplayer-plus-<version>.json`.
- `abi_probe.py` + `target_abi_probe.c` — compile a probe against the iOS SDK
  and print the constants that `manifests/*.json` freezes in `target_abi`.
  Run it after an SDK change and compare with the manifest.
- `acceptance.json` — the recorded device acceptance (iPhone SE 3rd gen,
  iOS 17.7.2, LiveContainer 3.7.2).
- `ffmpeg-core-enable-set.md` + `tools/enable_set_diff.py` — the comparison of
  the core unit's FFmpeg component set against the app's own, and the TLS gap
  it found.
- `tests/` — developer tests (dependency closure, Keystone/probe, relinking a
  bridge with an extra export). Run them explicitly: `uv run pytest dev/tests`.
  The default `uv run pytest` only covers the public suite.

## Rebuild everything from source

```sh
uv sync --frozen --all-groups
make bootstrap deps bridge      # host Keystone, iOS dependency closure, bridge dylibs
make verify test
```

`deps/libass.lock.json` (libass closure), `deps/ffmpeg-util.lock.json` (9.0.3
scaler/resampler), `deps/ffmpeg-core.lock.json` (the 4.4.9 closure: core,
scaler, and resampler), `deps/ffmpeg-modern.lock.json` (the 9.0.3 core
closure), and `deps/lzma.lock.json` (7-Zip LZMA SDK 26.06 pure-C subset) pin
every dependency (version, archive URL, SHA-256); the closure is built with
`deps/ios-arm64.cross` and `deps/macos-arm64.native`. `deps/` is optional for
users: releases ship the prebuilt `Lib*Bridge.dylib` assets.

Libass uses `libass-patch` by default. Build the alternative with
`make bridge ASS_FONT_MODE=bridge-isolation`, and verify it with
`make verify ASS_FONT_MODE=bridge-isolation`. `make bridge` returns to the
default. Both publish the same `build/LibASSBridge.dylib`; see
[font lifecycle and build modes](../docs/Libass-fonts.md) for ownership,
maintenance, and measured isolation costs.

Building the iOS dylibs requires macOS, Xcode, `cmake`, `ninja`, and `meson`.
Linux can build the host Keystone library with `make bootstrap`; Windows patch
users use the official prebuilt Keystone DLL.

## Re-run the device acceptance

1. `make bridge smoke`, then install `dist/smoke.ipa` on a device and read the
   on-screen log; the last line must be `SMOKE: PASS`.
2. Patch your own decrypted IPA with the release dylib and run the subtitle
   acceptance checks: SRT, embedded ASS, `\kt` probe (libass 0.17 behaviour),
   Matroska embedded fonts, font-cache behaviour across sequential playback,
   seek/flush, and continuous playback.
3. Prove the whole-unit fallback: the payload resolves a unit's symbols through
   `dlsym` and publishes `OLD` when a lookup or the identity check fails, so an
   artifact that keeps the patch but loses the dylib must behave like the
   baseline. Build one by removing the selected dylib from a patched IPA (the
   main binary is untouched):

   ```sh
   uv run npa-patch --dylibs-dir build -o build/accept/full.ipa "<clean IPA>"
   rm -rf build/accept/fallback-tree
   unzip -q build/accept/full.ipa -d build/accept/fallback-tree
   rm build/accept/fallback-tree/Payload/nPlayer.app/Frameworks/LibFFmpegFullBridge.dylib
   (cd build/accept/fallback-tree && zip -q -r -y ../full-fallback.ipa Payload)
   ```

   `unzip -p build/accept/full-fallback.ipa Payload/nPlayer.app/nPlayer |
   shasum -a 256` must still match the packaged main of the unmodified patch.
   On device, play the same material as the pass above (a 10-bit HEVC /
   Matroska file, thumbnails, and an AirPlay cast): it must work using the
   app's own FFmpeg 4.4.5 for all 110 entry points. Reading the unit state
   words under PlayCover is the stronger form — each must read `3` (`OLD`)
   while playback stays unchanged. A Frida attach reads them from
   `__NPATCH_DATA` at the installed binary's segment RVA plus each unit's
   offset from the manifest (`0x0`, `0x80`, `0x3a0`, `0x3d0` for the default
   selection on nPlayer 3.13.0). The identity arm of the check is pinned by
   `tests/test_payload.py` (it cannot be constructed as an artifact because the
   load path and expected basename come from the same manifest field).
4. Append the device, iOS version, install method, and both results to
   `acceptance.json`.

For the authoritative `packaged_main_sha256` regression anchor table (nPlayer
3.13.0) and historical pre-rename/pre-fix values, see
[Regression anchors in `docs/Verification.md`](../docs/Verification.md#regression-anchors-packaged_main_sha256-nplayer-3130).
`tests/test_patch.py` asserts the anchors for `libass`, `libass + ffmpeg-full`, and
`libass + ffmpeg-core + ffmpeg-util`.

For the `ffmpeg-core` / `ffmpeg-full` unit, cover every container the app
supports, the network paths (`http`, `https`, HLS, `rtmp`; `rtmps` and `rtsp`
have no test source available and are recorded as uncorroborated), the
mux/encode paths (AirPlay/Chromecast reach the HLS transcode/mux session for
non-mp4 local sources, digital-audio passthrough reaches the SPDIF muxer, and
browser/info panels reach the MJPEG cover encoder), the audio formats FFmpeg
decodes, AV1 (decoded through libdav1d), a software video fallback, and 10-bit
P010/HEVC (handled natively on 4.4.9 without enum translation). When a pin
changes, rebuild, re-run the component comparison in
[`ffmpeg-core-enable-set.md`](ffmpeg-core-enable-set.md) against the app's own
FFmpeg, and re-check the offsets asserted in `bridge/ffmpeg-core-abi.h`.

## Release checklist

1. `make bridge` and `make verify`.
2. Publish all nine bridge dylibs: `build/LibASSBridge.dylib`,
   `build/LibFFmpegFullBridge.dylib`, `build/LibFFmpegUtilBridge.dylib`,
   `build/LibFFmpegCoreBridge.dylib`, `build/LibFFmpegModernBridge.dylib`,
   `build/LibFFmpegOutBridge.dylib`, `build/LibRendererHighBitBridge.dylib`,
   `build/LibRendererPPHDRBridge.dylib`, and `build/LibArchiveBridge.dylib`,
   plus `libkeystone.dylib`, as release assets together with their SHA-256. Include `LICENSE`,
   `THIRD-PARTY.md`, `LICENSES/libplacebo-LGPL-2.1.txt`, and Keystone's
   `COPYING`, `EXCEPTIONS-CLIENT`, and `llvm/LICENSE.TXT`. These are
   host-side products; `make bootstrap` reproduces the assembler.
3. When any pinned dependency version changes, update `THIRD-PARTY.md` and the
   matching `dylibs[].library_version` in `manifests/*.json` in the same
   commit.
4. Run `uv run python dev/abi_probe.py` after an iOS SDK change and re-check
   the `target_abi` block across `manifests/*.json`.

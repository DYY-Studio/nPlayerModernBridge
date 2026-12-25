# nPlayer iOS Modern Bridge

**Updated ASS/SSA subtitles, faster font loading, and modern FFmpeg/renderer bridges for nPlayer 3.13.0–3.14.2 and nPlayer Plus 3.13.0.**

Patch your own nPlayer IPA on macOS, Linux, or Windows, then install it on iOS
with your usual sideloading tool or
[LiveContainer](https://github.com/LiveContainer/LiveContainer).

No jailbreak or JIT is required.

> A small tribute to nPlayer, a player that has served us reliably for years.

> [!Warning]
> Vibe Coding Project

## What improves

- Faster initial subtitle font loading: about **1.3 seconds → 12 ms** in our
  PlayCover test with 95 bundled fonts.
- Updated ASS/SSA rendering via libass 0.17.5, including newer features such as `\kt`.
- Attached subtitle fonts reload properly when playing several videos in sequence.
- Eliminates the ~1 second UPnP/SSDP start-of-playback stall when playing high-resolution video.
- Enables container-embedded WebVTT subtitle tracks (e.g., MKV/WebM/MP4) by updating the host demuxer's subtitle allowlist.
- Fixes encrypted archive password double percent-encoding and RAR extraction cancel false `"No error"` alerts.

The default selection installs `libass` (0.17.5) and `ffmpeg-full` (4.4.9).

Optional FFmpeg 9.0.3, high-bit-depth software decoding, and Post Processing
Metal HDR/scaling/debanding modules are available under
[Advanced options](#advanced-options).

<details>
<summary><strong>Demos</strong></summary>
<table width="100%">
  <tr>
    <th width="10%"></th>
    <th width="45%">Origin 3.13.0</th>
    <th width="45%">w/ LibASSBridge</th>
  </tr>
  <tr>
    <td>Init Caching</td>
    <td><img src="https://github.com/user-attachments/assets/185805ba-b566-4197-97aa-c6e876124cf3" width="100%" alt="Slow init caching in origin nPlayer"/></td>
    <td><img width="100%" src="https://github.com/user-attachments/assets/7cbf0043-a477-44e8-8b16-44fe76bae594" alt="Much faster than origin"/></td>
  </tr>
</table>

> <small>Tested on iPhone SE (2nd Gen), iOS 16.1.2</small>
</details>

## Supported app

- **nPlayer 3.13.0 / 3.14.0 / 3.14.1 / 3.14.2** (`com.newin.nplayer.basic`)
- **nPlayer Plus 3.13.0** (`com.newin.nplayer`)

Other versions and nPlayer Lite are unsupported. Device and PlayCover runtime
acceptance was recorded on 3.13.0 and Plus 3.13.0 (against the 4.4.8 / 9.0.2
closures at the time); 3.14.0, 3.14.1, 3.14.2, and the FFmpeg 4.4.9 / 9.0.3 bumps have
been verified through closure builds, `preflight`, and end-to-end static and
packaging checks. See [Verification status](docs/Verification.md) for details.

You need a clean, **decrypted IPA of your own licensed copy**.

`npa-patch` detects the host build automatically by matching the decrypted
executable's normalized identity pin against `manifests/*.json`.

An IPA downloaded directly from the App Store is encrypted and cannot be
patched. This project provides neither the IPA nor a decryption tool.

## Get started

### 1. Prepare the tool

Download this repository or clone it:

```sh
git clone https://github.com/DYY-Studio/nPlayerModernBridge.git
cd nPlayerModernBridge
```

Install Python 3.11–3.14, [uv](https://docs.astral.sh/uv/), and `ldid`.

On macOS, install `ldid` with `brew install ldid`.

On Linux, use a
[Procursus binary](https://github.com/ProcursusTeam/ldid/releases) or build it.

[Windows setup](#windows-setup) is described below.
Xcode and the iOS SDK are not needed to use prebuilt release files.

### 2. Add the release files

From the [matching release](https://github.com/DYY-Studio/nPlayerModernBridge/releases),
place these files in the repository root:

| File | Needed for |
| --- | --- |
| `LibASSBridge.dylib` | Subtitle improvements (default) |
| `LibFFmpegFullBridge.dylib` | Default FFmpeg 4.4.9 media processing |
| `libkeystone.dylib` / `libkeystone.so` / `keystone.dll` | macOS / Linux / Windows patching tool |

On Windows, also place `ldid.exe` in the repository root or on `PATH`.
Use files from the same release. For optional modules, download the matching
`Lib*Bridge.dylib` listed in the [module quick reference](#bridge-modules).

### 3. Patch your IPA

Run from the repository root, replacing the example path with your IPA:

```sh
uv run npa-patch "/path/to/nPlayer_3.13.0.ipa"
```

For Windows paths and optional features, see [Windows setup](#windows-setup)
and [Advanced options](#advanced-options).

### 4. Install the output

The patched IPA is written next to the input. With the default selection, its
name ends in `-libass_0.17.5-ffmpeg-full_4.4.9.ipa`.
Install it with your usual sideloading tool or LiveContainer.

## Documentation

- [Internals](docs/Internals.md): bridge architecture, unit boundaries, manifest identity pins, and renderer details.
- [Verification status](docs/Verification.md): host/module matrix, regression anchors, and runtime vs static verification records.
- [Directory font lifecycle](docs/Libass-fonts.md): `libass-patch` vs `bridge-isolation` build modes.
- [Developer guide](dev/README.md): building closures and bridge dylibs from source, running acceptance, and release checklist.

This is an experimental, AI-assisted project. See
[Verification status](docs/Verification.md) for what has been verified.

## Windows setup

Download and extract the official
[Keystone 0.9.2 Windows release](https://github.com/keystone-engine/keystone/releases/tag/0.9.2),
then copy `keystone.dll` directly to the repository root.

```powershell
# In your repository checkout:
uv sync --frozen
# You can also copy these files with Windows Explorer.
Copy-Item D:\Downloads\keystone-0.9.2-win64\keystone.dll .\keystone.dll
# After downloading the Procursus Windows x86_64 release:
Copy-Item D:\Downloads\ldid_w64_x86_64.exe .\ldid.exe
# Put the selected Lib*Bridge.dylib release assets in this checkout, then run:
uv run npa-patch --dylibs-dir . D:\IPAs\nPlayer_3.13.0.ipa
```

The repository-root `ldid.exe` takes precedence on Windows. Alternatively,
place it elsewhere and add that directory to `PATH`.

## Advanced options

The default combines `libass` and `ffmpeg-full`. Passing `--dylib` replaces
that default, so list every module you want.

### Bridge modules

| `--dylib` ID | File | Version | Selection | Role | Mutually exclusive with |
| --- | --- | --- | --- | --- | --- |
| `libass` | `LibASSBridge.dylib` | `0.17.5` | Default | ASS/SSA subtitles and font-guard NOPs | — |
| `ffmpeg-full` | `LibFFmpegFullBridge.dylib` | `4.4.9` | Default | Complete FFmpeg 4.4.9 (`core`, `swscale`, `swresample`) | `ffmpeg-util`, `ffmpeg-core`, `ffmpeg-modern`, `ffmpeg-out` |
| `ffmpeg-core` | `LibFFmpegCoreBridge.dylib` | `4.4.9` | Optional | FFmpeg 4.4.9 core only (pair with `ffmpeg-util`) | `ffmpeg-full`, `ffmpeg-modern`, `ffmpeg-out` |
| `ffmpeg-util` | `LibFFmpegUtilBridge.dylib` | `9.0.3` | Optional | FFmpeg 9.0.3 scaler & resampler (pair with `ffmpeg-core`) | `ffmpeg-full`, `ffmpeg-modern` |
| `ffmpeg-modern` | `LibFFmpegModernBridge.dylib` | `9.0.3` | Optional | FFmpeg 9.0.3 input side (demux, subtitle/playback/probe decode, scaler, resampler; post-4.4 codec ID passthrough via synthetic IDs) | `ffmpeg-util`, `ffmpeg-core`, `ffmpeg-full` |
| `ffmpeg-out` | `LibFFmpegOutBridge.dylib` | `4.4.9` | Optional | FFmpeg 4.4.9 output side (HLS, SPDIF, MJPEG; pair with `ffmpeg-modern`) | `ffmpeg-core`, `ffmpeg-full` |
| `renderer-highbit` | `LibRendererHighBitBridge.dylib` | `1.0` | Opt-in | Software-decode 10/12/16-bit frame conversion (`x420`/`x422`/`x444`/`sv22`/`sv44`) | — |
| `renderer-pp-hdr` | `LibRendererPPHDRBridge.dylib` | `1.0` | Opt-in | Post Processing Metal `RGBA16Float` HDR output, selectable scaling kernels, and Debanding | — |
| `archive` | `LibArchiveBridge.dylib` | `26.06` | Opt-in | `.7z` icon/menu and streaming/`7zAES` extraction; hides unsupported `.iso` Extract action; path-traversal guards | — |

Experimental `renderer-highbit` applies only to software decoding and is
disabled by default. Experimental `renderer-pp-hdr` targets the Post Processing
Metal path: it only runs while Post Processing is enabled in nPlayer and
requires iOS 16 or later for extended-range (`CAEDRMetadata`) HDR output. With
the companion preference UI it supports selectable scaling kernels
(`Catmull-Rom`, `Mitchell`, `Keys`, `Lanczos2/3`, `B-Spline`, `Spline36/64`),
anti-aliasing/anti-ringing controls, and optional **Debanding** (off by default).
Opt-in `archive` adds `.7z` extraction (local and remote streaming, including
`7zAES` encrypted data and headers) and suppresses the unsupported `.iso`
Extract menu item.

For higher ASS/SSA animation frame rates,
**[nPlayerEnhance](https://github.com/DYY-Studio/nPlayerEnhance)** can be used
alongside this project.

### CLI flags

- `-o/--output <path>`: output IPA path.
- `--dylib <id>`: repeatable module ID (default: `libass` and `ffmpeg-full`).
- `--dylibs-dir <dir>`: directory containing `<basename>` files (default: working directory).
- `--manifests <dir>`: manifest directory (default: `manifests/`).
- `--quiet`: suppress numbered progress lines on stderr (JSON summary on stdout is unaffected).

The command prints a JSON summary containing the input hash, output hashes,
one hash per shipped dylib, and the number of verification checks that passed.

### Examples

```sh
# Subtitles only (minimal footprint):
uv run npa-patch --dylib libass "/path/to/nPlayer_3.13.0.ipa"
# Subtitles plus the whole FFmpeg 4.4.9 (the default):
uv run npa-patch --dylib libass --dylib ffmpeg-full "/path/to/nPlayer_3.13.0.ipa"
# Subtitles plus the 4.4.9 core with the 9.0.3 scaler/resampler:
uv run npa-patch --dylib libass --dylib ffmpeg-util --dylib ffmpeg-core "/path/to/nPlayer_3.13.0.ipa"
# Subtitles plus the 9.0.3 input side and the 4.4.9 output side:
uv run npa-patch --dylib libass --dylib ffmpeg-modern --dylib ffmpeg-out "/path/to/nPlayer_3.13.0.ipa"
# Add the standalone high-bit-depth software renderer:
uv run npa-patch --dylib libass --dylib ffmpeg-full --dylib renderer-highbit "/path/to/nPlayer_3.13.0.ipa"
# Add the Post Processing Metal HDR/scaling/debanding bridge (needs PP enabled):
uv run npa-patch --dylib libass --dylib ffmpeg-full --dylib renderer-pp-hdr "/path/to/nPlayer_3.13.0.ipa"
# Add 7z archive extraction and hide the unsupported .iso Extract action:
uv run npa-patch --dylib libass --dylib ffmpeg-full --dylib archive "/path/to/nPlayer_3.13.0.ipa"
```

Overlapping FFmpeg selections are rejected before writing an IPA (see the
mutual-exclusion column above and [Internals](docs/Internals.md)). Missing or
mismatched release files stop the patching process.

## Troubleshooting

| Message | Cause | Fix |
| --- | --- | --- |
| `still FairPlay-encrypted` | the IPA comes straight from the App Store | provide a decrypted dump of your own purchase |
| `no manifest matches this main executable` | unsupported, already-patched, or modified input IPA | use a supported, clean decrypted dump |
| `bridge.exports` / `bridge.install_name` failed | wrong or stale dylib | use the dylib from the matching release |
| `bridge dylib for <id> is missing` | the selected dylib is not in `--dylibs-dir` | copy it there or point `--dylibs-dir` at it |
| `unknown dylib ids: <id>` | typo in `--dylib` | use an ID from the [module table](#bridge-modules) |
| `conflicting dylib selection: ...` | incompatible FFmpeg modules combined | pick one core selection; pair `ffmpeg-util` with `ffmpeg-core` and `ffmpeg-out` with `ffmpeg-modern` |
| `ldid is required to assemble the IPA` | `ldid` is unavailable | use Homebrew on macOS, a prebuilt Linux binary, or copy `ldid.exe` to the repository root (or `PATH`) on Windows |
| `host assembler library is missing: ...keystone.dll` | the Windows assembler is not at the repository root | copy `keystone.dll` from the official Keystone 0.9.2 Windows release to the checkout root |
| `WinError 193` or a DLL load failure mentioning `keystone.dll` | wrong DLL architecture or missing runtime dependency | use the official 64-bit Windows Keystone 0.9.2 DLL and install its required Microsoft runtime |
| `host assembler library is missing` | the macOS/Linux assembler is not in the checkout | run `make bootstrap`, or use the matching release asset |

## License

The toolchain is [MIT licensed](LICENSE).

Bundled library licenses are listed in [THIRD-PARTY.md](THIRD-PARTY.md).

This project is independent of the nPlayer authors; patch only your own
licensed copy.

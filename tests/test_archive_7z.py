"""Behavioral tests for the pure-C streaming + 7zAES `.7z` extractor."""

from __future__ import annotations

import hashlib
import os
import platform
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

from npabridge import build_bridge, macho, verify

ROOT = Path(__file__).resolve().parents[1]

NPA_7Z_OK = 0
NPA_7Z_CANCELED = 1
NPA_7Z_ERR_NO_PASSWORD = 2
NPA_7Z_ERR_WRONG_PASSWORD = 3
NPA_7Z_ERR_UNSUPPORTED = 4
NPA_7Z_ERR_PATH_TRAVERSAL = 5
NPA_7Z_ERR_CORRUPT = 6
NPA_7Z_ERR_IO = 7

COMPLEX_PASSWORD = "my pass 100% 中文 🔑"


def _load_lzma_closure() -> tuple[list[Path], list[str]]:
    closure = ROOT / "build/deps/lzma-closure.txt"
    if not closure.is_file():
        pytest.skip("requires built 7-Zip LZMA SDK closure (deps/build_lzma.py)")
    values: dict[str, list[str]] = {}
    for line in closure.read_text(encoding="utf-8").splitlines():
        key, _, raw = line.partition("=")
        values[key.strip()] = raw.split()
    lib_root = ROOT / "build/deps/lzma/lib"
    archives = [lib_root / name for name in values.get("project_archives", [])]
    return archives, values.get("system_link_args", [])


def _require_7z() -> str:
    tool = shutil.which("7zz") or shutil.which("7z")
    if not tool:
        pytest.skip("requires 7zz or 7z on PATH to synthesize real .7z fixtures")
    return tool


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _snapshot_tree(root: Path) -> dict[str, str | None]:
    snap: dict[str, str | None] = {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if path.is_dir():
            snap[rel + "/"] = None
        else:
            snap[rel] = _sha256_bytes(path.read_bytes())
    return snap


def _make_7z(tool: str, archive: Path, src_dir: Path, extra_args: list[str]) -> None:
    if archive.exists():
        archive.unlink()
    cmd = [tool, "a", "-t7z", *extra_args, str(archive), "."]
    subprocess.run(cmd, cwd=src_dir, check=True, stdout=subprocess.DEVNULL)


def _rewrite_7z_header_crcs(data: bytearray) -> bytes:
    nh_off = struct.unpack_from("<Q", data, 12)[0]
    nh_size = struct.unpack_from("<Q", data, 20)[0]
    nh_crc = zlib.crc32(data[32 + nh_off : 32 + nh_off + nh_size]) & 0xFFFFFFFF
    struct.pack_into("<I", data, 28, nh_crc)
    start_crc = zlib.crc32(data[12:32]) & 0xFFFFFFFF
    struct.pack_into("<I", data, 8, start_crc)
    return bytes(data)


def _run_probe(
    probe_bundle: tuple[Path, Path],
    archive: Path,
    dest_dir: Path,
    password: str | None = None,
    cancel_mode: int = 0,
) -> tuple[int, int, float, str]:
    executable, dylib = probe_bundle
    pw_arg = "" if password is None else password
    has_pw = "0" if password is None else "1"
    result = subprocess.run(
        [str(executable), str(dylib), str(archive), str(dest_dir), has_pw, pw_arg, str(cancel_mode)],
        text=True,
        capture_output=True,
        check=False,
    )
    assert result.returncode == 0, f"loader failed ({result.returncode}): {result.stderr}\n{result.stdout}"
    parts = result.stdout.strip().split("\t", 3)
    assert len(parts) == 4, f"unexpected probe output: {result.stdout!r}"
    return int(parts[0]), int(parts[1]), float(parts[2]), parts[3]


@pytest.fixture(scope="module")
def probe_bundle(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, Path]:
    if sys.platform != "darwin" or platform.machine() != "arm64" or not shutil.which("xcrun"):
        pytest.skip("requires Apple arm64 Catalyst host")
    archives, system_args = _load_lzma_closure()
    directory = tmp_path_factory.mktemp("archive-7z-probe")
    compiler = macho.xcrun_find("clang")
    ios_sdk = str(macho.sdk_path())
    common_flags = [
        "-target", build_bridge.TARGET,
        "-isysroot", ios_sdk,
        "-arch", "arm64",
        "-miphoneos-version-min=13.0",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror=implicit-function-declaration",
        "-Werror=incompatible-pointer-types",
        "-Werror=return-type",
        "-fvisibility=hidden",
        "-fno-common",
        f"-ffile-prefix-map={ROOT}=.",
        f"-fdebug-prefix-map={ROOT}=.",
        f"-I{ROOT / 'bridge'}",
        f"-I{ROOT / 'build/deps/lzma/include'}",
    ]
    kernel_obj = directory / "npa_7z_extract.o"
    probe_obj = directory / "archive_7z_probe.o"
    subprocess.run(
        [str(compiler), *common_flags, "-c", str(ROOT / "bridge/npa_7z_extract.c"), "-o", str(kernel_obj)],
        check=True,
    )
    subprocess.run(
        [str(compiler), *common_flags, "-c", str(ROOT / "dev/archive_7z_probe.c"), "-o", str(probe_obj)],
        check=True,
    )

    exports = directory / "exports"
    exports.write_text("_npa_probe_extract_7z\n", encoding="utf-8")
    ios_dylib = directory / "libprobe_ios.dylib"
    subprocess.run(
        [
            str(compiler),
            "-target", build_bridge.TARGET,
            "-isysroot", ios_sdk,
            "-arch", "arm64",
            "-miphoneos-version-min=13.0",
            "-dynamiclib",
            "-Wl,-install_name,@rpath/libprobe_ios.dylib",
            f"-Wl,-exported_symbols_list,{exports}",
            f"-Wl,-oso_prefix,{ROOT}/",
            str(probe_obj),
            str(kernel_obj),
            *(str(a) for a in archives),
            *system_args,
            "-o", str(ios_dylib),
        ],
        check=True,
    )

    # Verify the actual iOS arm64 artifact obeys bridge hygiene rules.
    binary = macho.parse(ios_dylib)
    verify._bridge_initializers(binary)
    verify._host_paths(ios_dylib)

    # Patch only the temporary test dylib copy to run in a Catalyst host process.
    cat_dylib = directory / "libprobe_cat.dylib"
    data = bytearray(ios_dylib.read_bytes())
    offset = 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, size = struct.unpack_from("<II", data, offset)
        if command == 0x32:
            struct.pack_into("<III", data, offset + 8, 6, 0x000B0000, 0x000E0000)
            break
        offset += size
    else:
        raise AssertionError("test dylib has no LC_BUILD_VERSION")
    cat_dylib.write_bytes(data)
    subprocess.run(["codesign", "-f", "-s", "-", str(cat_dylib)], check=True)

    loader_c = directory / "loader.c"
    loader_c.write_text(
        """#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    if (argc != 7) return 2;
    void *lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) { fprintf(stderr, "%s\\n", dlerror()); return 2; }
    int (*fn)(const char *, const char *, const char *, int, int *, int *, double *, char *, size_t) =
        dlsym(lib, "npa_probe_extract_7z");
    if (!fn) { fprintf(stderr, "missing symbol\\n"); return 2; }
    const char *pw = (atoi(argv[4]) != 0) ? argv[5] : NULL;
    int status = -1, entries = 0;
    double progress = 0.0;
    char err[512];
    int rc = fn(argv[2], argv[3], pw, atoi(argv[6]), &status, &entries, &progress, err, sizeof(err));
    if (rc != 0) { fprintf(stderr, "probe rc=%d err=%s\\n", rc, err); return rc; }
    printf("%d\\t%d\\t%.6f\\t%s\\n", status, entries, progress, err);
    return 0;
}
""",
        encoding="utf-8",
    )
    host_sdk = subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
    ).strip()
    loader = directory / "loader"
    subprocess.run(
        [
            str(compiler),
            "-target", "arm64-apple-ios14.0-macabi",
            "-isysroot", host_sdk,
            str(loader_c),
            "-o", str(loader),
        ],
        check=True,
    )
    return loader, cat_dylib


def _populate_rich_tree(src: Path) -> None:
    (src / "empty_dir").mkdir(parents=True)
    (src / "nested" / "sub").mkdir(parents=True)
    (src / "中文目录").mkdir(parents=True)
    (src / "empty.txt").write_bytes(b"")
    (src / "nested" / "sub" / "alpha.txt").write_bytes(
        (b"Solid LZMA2 multi-file test payload 0123456789.\n" * 4000)
    )
    (src / "中文目录" / "说明📄.txt").write_text(
        "你好，世界！\n" * 2000, encoding="utf-8"
    )
    # Pseudo-ARM64/x86 instruction bytes (> 256 KiB) to exercise streaming branch filters.
    blob = bytearray(300 * 1024)
    for i in range(0, len(blob) - 8, 4):
        if i % 64 == 0:
            blob[i : i + 4] = b"\x05\x00\x00\x94"  # ARM64 BL
        elif i % 64 == 16:
            blob[i : i + 5] = b"\xe8\x12\x34\x00\x00"  # x86 CALL
        else:
            blob[i] = (i * 31) & 0xFF
    (src / "nested" / "code.bin").write_bytes(blob)


@pytest.mark.parametrize(
    "filter_args",
    [
        ["-m0=LZMA2", "-ms=on"],
        ["-m0=ARM64", "-m1=LZMA2", "-ms=on"],
        ["-m0=BCJ", "-m1=LZMA2", "-ms=on"],
        ["-m0=LZMA2", "-m1=LZMA2", "-m2=LZMA2", "-m3=BCJ2", "-mb3s0:0", "-mb3s1:1", "-mb3s2:2", "-ms=on"],
        ["-m0=BCJ2", "-m1=LZMA2", "-ms=on"],
    ],
    ids=["lzma2-solid", "arm64-lzma2-solid", "bcj-lzma2-solid", "bcj2-4stream-lzma2-solid", "bcj2-main-lzma2-solid"],
)
def test_solid_lzma2_and_branch_filters(probe_bundle, tmp_path, filter_args):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    _populate_rich_tree(src)
    archive = tmp_path / "archive.7z"
    _make_7z(tool, archive, src, filter_args)

    out = tmp_path / "out"
    status, entries, progress, err = _run_probe(probe_bundle, archive, out)
    assert status == NPA_7Z_OK, err
    assert entries == 8
    assert progress == pytest.approx(1.0)
    assert _snapshot_tree(out) == _snapshot_tree(src)


@pytest.mark.parametrize(
    "codec_args",
    [
        ["-m0=LZMA"],
        ["-m0=PPMd"],
        ["-m0=BZip2"],
        ["-m0=Delta:4", "-m1=LZMA2"],
        ["-m0=Copy"],
    ],
    ids=["lzma", "ppmd", "bzip2", "delta-lzma2", "copy"],
)
def test_additional_compression_methods(probe_bundle, tmp_path, codec_args):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    (src / "data.txt").write_bytes(b"The quick brown fox jumps over the lazy dog.\n" * 8000)
    (src / "second.bin").write_bytes(os.urandom(150 * 1024))
    archive = tmp_path / "codec.7z"
    _make_7z(tool, archive, src, [*codec_args, "-ms=on"])

    out = tmp_path / "out"
    status, _, progress, err = _run_probe(probe_bundle, archive, out)
    assert status == NPA_7Z_OK, err
    assert progress == pytest.approx(1.0)
    assert _snapshot_tree(out) == _snapshot_tree(src)


@pytest.mark.parametrize(
    "extra_args",
    [
        ["-m0=LZMA2", "-mhe=off"],
        ["-m0=LZMA2", "-mhe=on"],
        ["-m0=Copy", "-mhc=off", "-mhe=on"],
        ["-m0=LZMA2", "-m1=LZMA2", "-m2=LZMA2", "-m3=BCJ2", "-mb3s0:0", "-mb3s1:1", "-mb3s2:2", "-mhe=on"],
    ],
    ids=["aes-data-only", "aes-header-lzma2", "aes-header-uncompressed", "aes-bcj2-header"],
)
def test_7zaes_password_outcomes(probe_bundle, tmp_path, extra_args):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    _populate_rich_tree(src)
    archive = tmp_path / "enc.7z"
    _make_7z(tool, archive, src, [*extra_args, f"-p{COMPLEX_PASSWORD}"])

    out_none = tmp_path / "out_none"
    st, _, _, err = _run_probe(probe_bundle, archive, out_none, password=None)
    assert st == NPA_7Z_ERR_NO_PASSWORD, err
    assert not out_none.exists() or list(out_none.rglob("*")) == []

    out_empty = tmp_path / "out_empty"
    st, _, _, err = _run_probe(probe_bundle, archive, out_empty, password="")
    assert st == NPA_7Z_ERR_NO_PASSWORD, err
    assert not out_empty.exists() or list(out_empty.rglob("*")) == []

    out_wrong = tmp_path / "out_wrong"
    st, _, _, err = _run_probe(probe_bundle, archive, out_wrong, password="wrong 密码")
    assert st == NPA_7Z_ERR_WRONG_PASSWORD, err
    assert not out_wrong.exists() or list(out_wrong.rglob("*")) == []

    out_ok = tmp_path / "out_ok"
    st, _, progress, err = _run_probe(probe_bundle, archive, out_ok, password=COMPLEX_PASSWORD)
    assert st == NPA_7Z_OK, err
    assert progress == pytest.approx(1.0)
    assert _snapshot_tree(out_ok) == _snapshot_tree(src)


def test_corrupt_unencrypted_archive_never_reports_wrong_password(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    (src / "payload.bin").write_bytes(b"A" * 64 + b"B" * 64 + bytes(range(256)) * 600)
    archive = tmp_path / "plain.7z"
    _make_7z(tool, archive, src, ["-m0=Copy"])

    data = bytearray(archive.read_bytes())
    # Flip a byte in the packed payload while keeping both header CRCs valid.
    data[32 + 128] ^= 0xFF
    corrupt = tmp_path / "corrupt.7z"
    corrupt.write_bytes(data)

    out = tmp_path / "out"
    st, _, _, err = _run_probe(probe_bundle, corrupt, out, password="ignored-password")
    assert st == NPA_7Z_ERR_CORRUPT, err
    assert st != NPA_7Z_ERR_WRONG_PASSWORD
    assert not (out / "payload.bin").exists()


@pytest.mark.parametrize(
    ("orig_name", "evil_name"),
    [
        ("XX/escape.txt", "../escape.txt"),
        ("AA\\escape.txt", "..\\escape.txt"),
    ],
    ids=["posix-parent", "backslash-parent"],
)
def test_path_traversal_is_rejected(probe_bundle, tmp_path, orig_name, evil_name):
    tool = _require_7z()
    src = tmp_path / "src"
    if "\\" in orig_name:
        src.mkdir(parents=True, exist_ok=True)
    else:
        (src / orig_name).parent.mkdir(parents=True, exist_ok=True)
    (src / orig_name).write_bytes(b"owned")
    archive = tmp_path / "trav.7z"
    _make_7z(tool, archive, src, ["-m0=Copy", "-mhc=off"])

    data = bytearray(archive.read_bytes())
    orig_u16 = orig_name.encode("utf-16le")
    evil_u16 = evil_name.encode("utf-16le")
    assert len(orig_u16) == len(evil_u16)
    pos = data.find(orig_u16)
    assert pos != -1, f"could not locate {orig_name!r} in uncompressed header"
    data[pos : pos + len(evil_u16)] = evil_u16
    evil_archive = tmp_path / "evil.7z"
    evil_archive.write_bytes(_rewrite_7z_header_crcs(data))

    out = tmp_path / "out"
    st, _, _, err = _run_probe(probe_bundle, evil_archive, out)
    assert st == NPA_7Z_ERR_PATH_TRAVERSAL, err
    assert not (tmp_path / "escape.txt").exists()


@pytest.mark.parametrize("cancel_mode", [1, 2, 3], ids=["on-entry-first", "is-canceled-after-first", "on-entry-second"])
def test_cancellation_stops_extraction(probe_bundle, tmp_path, cancel_mode):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    for i in range(4):
        (src / f"file_{i}.bin").write_bytes(bytes([i + 1]) * (200 * 1024))
    archive = tmp_path / "multi.7z"
    _make_7z(tool, archive, src, ["-m0=LZMA2", "-ms=on"])

    out = tmp_path / "out"
    st, entries, _, err = _run_probe(probe_bundle, archive, out, cancel_mode=cancel_mode)
    assert st == NPA_7Z_CANCELED, err
    assert entries < 4


@pytest.mark.parametrize("mhe", ["off", "on"], ids=["mhe-off", "mhe-on"])
def test_truncated_encrypted_archive_reports_corrupt_not_wrong_password(probe_bundle, tmp_path, mhe):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    (src / "big.bin").write_bytes(os.urandom(32 * 1024))
    archive = tmp_path / "enc.7z"
    _make_7z(tool, archive, src, ["-m0=LZMA2", f"-mhe={mhe}", f"-p{COMPLEX_PASSWORD}"])
    # Truncating the packed archive stream must report CORRUPT, not WRONG_PASSWORD.
    raw = archive.read_bytes()
    truncated = tmp_path / "trunc.7z"
    truncated.write_bytes(raw[: len(raw) - 10])

    out = tmp_path / "out"
    st, _, _, err = _run_probe(probe_bundle, truncated, out, password=COMPLEX_PASSWORD)
    assert st == NPA_7Z_ERR_CORRUPT, err


def test_io_read_error_on_encrypted_header_reports_io(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    (src / "secret.txt").write_bytes(b"hello world" * 100)
    archive = tmp_path / "enc_hdr.7z"
    _make_7z(tool, archive, src, ["-m0=LZMA2", "-mhe=on", f"-p{COMPLEX_PASSWORD}"])

    out = tmp_path / "out"
    # cancel_mode=101 fails on the 2nd read call (after StartHeader).
    st, _, _, err = _run_probe(probe_bundle, archive, out, password=COMPLEX_PASSWORD, cancel_mode=101)
    assert st == NPA_7Z_ERR_IO, err


def test_excessive_aes_cycles_power_is_rejected_as_unsupported(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    (src / "hello.txt").write_bytes(b"Hello 7zAES KDF guard!\n" * 10)
    archive = tmp_path / "enc.7z"
    _make_7z(tool, archive, src, ["-m0=Copy", "-mhc=off", "-mhe=off", "-psecret"])

    data = bytearray(archive.read_bytes())
    # Locate the 7zAES coder ID (06 F1 07 01) inside the uncompressed header and bump NumCyclesPower from 19 to 25.
    marker = b"\x06\xf1\x07\x01"
    idx = data.find(marker)
    assert idx != -1
    props_len_pos = idx + len(marker)
    b0_pos = props_len_pos + 1
    data[b0_pos] = (data[b0_pos] & 0xC0) | 25
    patched = tmp_path / "dos_kdf.7z"
    patched.write_bytes(_rewrite_7z_header_crcs(data))

    out = tmp_path / "out"
    st, _, _, err = _run_probe(probe_bundle, patched, out, password="secret")
    assert st == NPA_7Z_ERR_UNSUPPORTED, err


def test_symlink_inside_destination_is_rejected(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    (src / "sub").mkdir(parents=True)
    (src / "sub" / "item.txt").write_bytes(b"do not escape")
    archive = tmp_path / "sub.7z"
    _make_7z(tool, archive, src, ["-m0=Copy"])

    outside = tmp_path / "outside"
    outside.mkdir()
    out = tmp_path / "out"
    out.mkdir()
    (out / "sub").symlink_to(outside)

    st, _, _, err = _run_probe(probe_bundle, archive, out)
    assert st == NPA_7Z_ERR_PATH_TRAVERSAL, err
    assert not (outside / "item.txt").exists()


def test_absolute_path_entry_is_rejected(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    (src / "X").mkdir(parents=True)
    (src / "X" / "abs.txt").write_bytes(b"nope")
    archive = tmp_path / "abs.7z"
    _make_7z(tool, archive, src, ["-m0=Copy", "-mhc=off"])

    data = bytearray(archive.read_bytes())
    orig = "X/abs.txt".encode("utf-16le")
    evil = "/abs1.txt".encode("utf-16le")
    assert len(orig) == len(evil)
    pos = data.find(orig)
    assert pos != -1
    data[pos : pos + len(evil)] = evil
    patched = tmp_path / "evil_abs.7z"
    patched.write_bytes(_rewrite_7z_header_crcs(data))

    out = tmp_path / "out"
    st, _, _, err = _run_probe(probe_bundle, patched, out)
    assert st == NPA_7Z_ERR_PATH_TRAVERSAL, err


def test_oversized_raw_header_is_rejected_without_wrong_password(probe_bundle, tmp_path):
    # Craft a minimal valid StartHeader claiming a 65 MiB NextHeader (above 64 MiB cap).
    data = bytearray(32)
    data[0:6] = b"7z\xbc\xaf\x27\x1c"
    data[6:8] = b"\x00\x04"
    struct.pack_into("<QQI", data, 12, 0, 65 * 1024 * 1024, 0)
    struct.pack_into("<I", data, 8, zlib.crc32(data[12:32]) & 0xFFFFFFFF)
    bad = tmp_path / "huge_hdr.7z"
    bad.write_bytes(data)

    out = tmp_path / "out"
    st, _, _, err = _run_probe(probe_bundle, bad, out, password=COMPLEX_PASSWORD)
    assert st == NPA_7Z_ERR_UNSUPPORTED, err


def test_symlink_root_destination_is_rejected(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    (src / "payload.txt").write_bytes(b"must not escape root symlink")
    archive = tmp_path / "pkg.7z"
    _make_7z(tool, archive, src, ["-m0=Copy"])

    outside = tmp_path / "outside"
    outside.mkdir()
    parent = tmp_path / "parent"
    parent.mkdir()
    root_link = parent / "pkg"
    root_link.symlink_to(outside)

    st, _, _, err = _run_probe(probe_bundle, archive, root_link)
    assert st == NPA_7Z_ERR_PATH_TRAVERSAL, err
    assert list(outside.iterdir()) == []


def test_wrong_password_mhe_off_preserves_existing_file(probe_bundle, tmp_path):
    tool = _require_7z()
    src = tmp_path / "src"
    src.mkdir()
    real_payload = b"real-payload-content\n" * 100
    (src / "secret.txt").write_bytes(real_payload)
    archive = tmp_path / "enc_copy.7z"
    _make_7z(tool, archive, src, ["-m0=Copy", "-mhe=off", f"-p{COMPLEX_PASSWORD}"])

    out = tmp_path / "out"
    out.mkdir()
    target = out / "secret.txt"
    target.write_bytes(b"original-keep")

    st_bad, _, _, err_bad = _run_probe(probe_bundle, archive, out, password="wrong-password")
    assert st_bad == NPA_7Z_ERR_WRONG_PASSWORD, err_bad
    assert target.read_bytes() == b"original-keep"
    assert [p.name for p in out.iterdir()] == ["secret.txt"]

    st_ok, _, progress, err_ok = _run_probe(probe_bundle, archive, out, password=COMPLEX_PASSWORD)
    assert st_ok == NPA_7Z_OK, err_ok
    assert progress == pytest.approx(1.0)
    assert target.read_bytes() == real_payload
    assert [p.name for p in out.iterdir()] == ["secret.txt"]

"""End-to-end tests for LibArchiveBridge.dylib bindings, ABI, and invocation."""
from __future__ import annotations

import platform
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from npabridge import archive_bindings, macho, verify
from npabridge.manifest import load_manifest
from npabridge.renderer_bindings import HOST_MANIFESTS

ROOT = Path(__file__).resolve().parents[1]
MANIFESTS = [load_manifest(ROOT / "manifests" / name) for name in HOST_MANIFESTS]


@pytest.fixture(scope="module")
def probe_bin(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if sys.platform != "darwin" or platform.machine() != "arm64" or not shutil.which("xcrun"):
        pytest.skip("requires Apple arm64 macOS host")
    if not (ROOT / "build/deps/lzma/include/7z.h").is_file():
        pytest.skip("requires built 7-Zip LZMA SDK closure")
    td = tmp_path_factory.mktemp("archive-bridge-probe")
    (td / "archive-bindings.h").write_text(
        "#include <stdint.h>\n"
        "struct npa_archive_binding {\n"
        "    unsigned char pin[32];\n"
        "    uint64_t caller;\n"
        "    uint64_t original_invoke;\n"
        "    uint64_t url_copy;\n"
        "    uint64_t url_destroy;\n"
        "    uint64_t url_get_query;\n"
        "    uint64_t url_remove_query;\n"
        "    uint64_t client_open_stream;\n"
        "    uint64_t buffered_stream_init;\n"
        "    uint64_t task_is_canceled;\n"
        "};\n"
        "extern struct npa_archive_binding npa_archive_bindings[1];\n",
        encoding="utf-8",
    )
    # Build host-native 7z objects for the macOS arm64 mock host probe.
    lzma_src = ROOT / "build/deps/build/lzma-src/C"
    if not lzma_src.is_dir():
        pytest.skip("requires staged lzma-src directory")
    import json
    lock = json.loads((ROOT / "deps/lzma.lock.json").read_text(encoding="utf-8"))
    objs = []
    for rel_c in lock["sources_c"]:
        obj = td / (Path(rel_c).stem + ".o")
        subprocess.run(
            ["xcrun", "clang", "-O2", "-DZ7_PPMD_SUPPORT", f"-I{lzma_src}", "-c", str(lzma_src / rel_c), "-o", str(obj)],
            check=True,
        )
        objs.append(str(obj))
    bridge_obj = td / "npa_archive_dylib.o"
    subprocess.run(
        [
            "xcrun", "clang", "-O2",
            "-Werror=implicit-function-declaration",
            "-Werror=incompatible-pointer-types",
            "-Werror=return-type",
            f"-I{ROOT / 'bridge'}",
            f"-I{ROOT / 'build/deps/lzma/include'}",
            f"-I{td}",
            "-c", str(ROOT / "bridge/npa_archive_dylib.c"),
            "-o", str(bridge_obj),
        ],
        check=True,
    )
    out = td / "probe"
    subprocess.run(
        [
            "xcrun", "clang", "-O2",
            f"-I{td}",
            str(ROOT / "tests/archive_bridge_probe.m"),
            str(bridge_obj),
            *objs,
            "-lbz2", "-framework", "Foundation",
            "-o", str(out),
        ],
        check=True,
    )
    return out


def _parse_kv(stdout: str) -> dict[str, str]:
    return dict(item.split("=", 1) for item in stdout.strip().split())


def test_archive_binding_verification(tmp_path: Path) -> None:
    path = ROOT / "build/LibArchiveBridge.dylib"
    if not path.is_file():
        pytest.skip("requires built LibArchiveBridge.dylib")
    for manifest in MANIFESTS:
        verify.verify_bridge(path, manifest.dylib("archive"), manifest).require()
    binary = macho.parse(path)
    section = binary.get_section(archive_bindings.SECTION)
    assert section is not None
    raw = bytearray(path.read_bytes())
    raw[section.offset + 32] ^= 1
    tampered = tmp_path / path.name
    tampered.write_bytes(raw)
    report = verify.verify_bridge(tampered, MANIFESTS[0].dylib("archive"), MANIFESTS[0])
    assert "bridge.archive_bindings" in [c.code for c in report.failed]


def test_is_extension_and_can_extract_abi(probe_bin: Path) -> None:
    subprocess.run([str(probe_bin), "ext"], check=True)
    subprocess.run([str(probe_bin), "can_extract"], check=True)


def test_zip_fast_path_preserves_src_and_blocks_traversal(probe_bin: Path, tmp_path: Path) -> None:
    dst = tmp_path / "out"
    dst.mkdir()
    r = subprocess.run(
        [str(probe_bin), "invoke", "/fake/a.zip", str(dst), "a.zip", "pw", ""],
        check=True, text=True, capture_output=True,
    )
    kv = _parse_kv(r.stdout)
    assert kv["open"] == "0"
    assert kv["orig"] == "1"
    assert kv["saw_name"] == "1"
    assert kv["saw_pass"] == "1"
    assert kv["ref_add"] == "1" and kv["ref_rel"] == "1"
    assert kv["comp"] == "1" and kv["fail"] == "0"

    evil_url = f"file://{dst}/sub/../../escape.txt"
    r2 = subprocess.run(
        [str(probe_bin), "invoke", "/fake/a.zip", str(dst), "a.zip", "pw", evil_url],
        check=True, text=True, capture_output=True,
    )
    kv2 = _parse_kv(r2.stdout)
    assert kv2["fail"] == "1" and kv2["code"] == "18" and kv2["dom"] == "ZipError"
    assert kv2["comp"] == "0"  # wrapper must suppress bogus trailing OnCompletion


def test_7z_extract_and_password_and_iso_codes(probe_bin: Path, tmp_path: Path) -> None:
    tool = shutil.which("7zz") or shutil.which("7z")
    if not tool:
        pytest.skip("requires 7zz or 7z")
    src = tmp_path / "src"
    src.mkdir()
    (src / "hello.txt").write_text("hello archive bridge!\n", encoding="utf-8")
    enc_7z = tmp_path / "secret.7z"
    subprocess.run(
        [tool, "a", "-t7z", "-mhe=on", "-pmy pass 中文", str(enc_7z), "hello.txt"],
        cwd=src, check=True, stdout=subprocess.DEVNULL,
    )
    dst = tmp_path / "out"
    dst.mkdir()

    r_no = subprocess.run(
        [str(probe_bin), "invoke", str(enc_7z), str(dst), "secret.7z", "", ""],
        check=True, text=True, capture_output=True,
    )
    kv_no = _parse_kv(r_no.stdout)
    assert kv_no["orig"] == "0" and kv_no["fail"] == "1" and kv_no["code"] == "26" and kv_no["comp"] == "0", f"{kv_no} stderr={r_no.stderr}"

    r_bad = subprocess.run(
        [str(probe_bin), "invoke", str(enc_7z), str(dst), "secret.7z", "wrong", ""],
        check=True, text=True, capture_output=True,
    )
    kv_bad = _parse_kv(r_bad.stdout)
    assert kv_bad["orig"] == "0" and kv_bad["fail"] == "1" and kv_bad["code"] == "27" and kv_bad["comp"] == "0"

    r_ok = subprocess.run(
        [str(probe_bin), "invoke", str(enc_7z), str(dst), "secret.7z", "my pass 中文", ""],
        check=True, text=True, capture_output=True,
    )
    kv_ok = _parse_kv(r_ok.stdout)
    assert kv_ok["orig"] == "0" and kv_ok["fail"] == "0" and kv_ok["comp"] == "1"
    assert (dst / "secret" / "hello.txt").read_text(encoding="utf-8") == "hello archive bridge!\n"

    fake_iso = tmp_path / "disc.iso"
    fake_iso.write_bytes(b"\x00" * 64)
    r_iso = subprocess.run(
        [str(probe_bin), "invoke", str(fake_iso), str(dst), "disc.iso", "", ""],
        check=True, text=True, capture_output=True,
    )
    kv_iso = _parse_kv(r_iso.stdout)
    assert kv_iso["orig"] == "0" and kv_iso["fail"] == "1" and kv_iso["code"] == "19" and kv_iso["comp"] == "0"


def test_archive_name_second_percent_decode_and_traversal_block(probe_bin: Path, tmp_path: Path) -> None:
    tool = shutil.which("7zz") or shutil.which("7z")
    if not tool:
        pytest.skip("requires 7zz or 7z")
    src = tmp_path / "src"
    src.mkdir()
    (src / "note.txt").write_text("decoded ok\n", encoding="utf-8")
    arc = tmp_path / "pack.7z"
    subprocess.run(
        [tool, "a", "-t7z", str(arc), "note.txt"],
        cwd=src, check=True, stdout=subprocess.DEVNULL,
    )
    dst = tmp_path / "out"
    dst.mkdir()

    # url_get_query decodes once, leaving single-encoded UTF-8/spaces in _ARCHIVE_NAME_.
    r_ok = subprocess.run(
        [str(probe_bin), "invoke", str(arc), str(dst), "my%20pack%20%E4%B8%AD%E6%96%87.7z", "", ""],
        check=True, text=True, capture_output=True,
    )
    kv_ok = _parse_kv(r_ok.stdout)
    assert kv_ok["fail"] == "0" and kv_ok["comp"] == "1", kv_ok
    assert (dst / "my pack 中文" / "note.txt").read_text(encoding="utf-8") == "decoded ok\n"
    assert "%2520" not in kv_ok["entry"] and "my%20pack%20%E4%B8%AD%E6%96%87" in kv_ok["entry"]

    # Encoded slash traversal (source URL ..%252Fescape.7z -> ..%2Fescape.7z) must be blocked.
    r_evil = subprocess.run(
        [str(probe_bin), "invoke", str(arc), str(dst), "..%2Fescape.7z", "", ""],
        check=True, text=True, capture_output=True,
    )
    kv_evil = _parse_kv(r_evil.stdout)
    assert kv_evil["fail"] == "1" and kv_evil["code"] == "18" and kv_evil["dom"] == "ZipError", kv_evil
    assert kv_evil["comp"] == "0"
    assert not (tmp_path / "escape" / "note.txt").exists()

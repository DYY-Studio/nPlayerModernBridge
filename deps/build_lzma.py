"""Cross-compile the static iOS 13 7-Zip LZMA SDK pure-C closure.

Builds only the Public Domain C decoder/crypto modules from the pinned official
`ip7z/7zip` source tarball (no C++ runtime, no unRAR code, no constructors).
Applies `deps/patches/lzma-open-ex.patch` so callers can supply a folder
decoder callback (used for 7zAES encrypted headers) and cap header unpack size.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from typing import Any

import build_deps


ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = Path(__file__).resolve().parent / "lzma.lock.json"
SOURCE_NAME = "lzma"
TARGET = build_deps.TARGET
FORBIDDEN_INIT_SECTIONS = ("__mod_init_func", "__mod_term_func")


def load_lock(path: Path = LOCK_PATH) -> dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema") != 1:
        raise ValueError("lzma lock schema is invalid")
    if data.get("target") != TARGET:
        raise ValueError("lzma lock target is not iOS 13 arm64")
    sources = data.get("sources")
    if not isinstance(sources, dict) or set(sources) != {SOURCE_NAME}:
        raise ValueError("lzma lock must declare exactly the lzma source")
    entry = sources[SOURCE_NAME]
    for field in ("version", "url", "archive_sha256", "archive_name"):
        if field not in entry:
            raise ValueError(f"lzma lock entry is incomplete: {field}")
    if not entry["url"].startswith("https://"):
        raise ValueError("lzma source URL is not HTTPS")
    build_deps._sha256(entry["archive_sha256"], SOURCE_NAME)
    if Path(entry["archive_name"]).name != entry["archive_name"]:
        raise ValueError("lzma archive name is unsafe")
    prefix = Path(data["prefix"])
    for item in data["output_archives"]:
        out = Path(item)
        if out.parent != prefix / "lib" or out.suffix != ".a":
            raise ValueError(f"lzma output path is unsafe: {item}")
    if len(data["output_archives"]) != 1:
        raise ValueError("lzma lock must declare exactly one output archive")
    if not data.get("sources_c") or not data.get("headers"):
        raise ValueError("lzma lock must list sources_c and headers")
    return data


def _extract_flat_source(lock: dict[str, Any]) -> Path:
    entry = lock["sources"][SOURCE_NAME]
    destination = build_deps.SOURCE_ROOT / SOURCE_NAME
    tree = destination / "tree"
    stamp = destination / ".archive_sha256"
    expected_sha256 = entry["archive_sha256"]
    if (
        tree.is_dir()
        and stamp.is_file()
        and stamp.read_text(encoding="utf-8").strip() == expected_sha256
    ):
        return tree
    archive = build_deps.fetch_source(SOURCE_NAME, lock)
    if destination.exists():
        shutil.rmtree(destination)
    tree.mkdir(parents=True)
    with tarfile.open(archive, "r:*") as stream:
        stream.extractall(tree, filter="data")
    if not (tree / "C" / "7z.h").is_file():
        raise ValueError(f"unexpected 7-Zip source layout in {archive.name}")
    stamp.write_text(expected_sha256 + "\n", encoding="utf-8")
    return tree


def _stage_and_patch(source: Path, lock: dict[str, Any]) -> Path:
    staged = build_deps.BUILD_DIR / "lzma-src"
    if staged.exists():
        shutil.rmtree(staged)
    staged.mkdir(parents=True)
    shutil.copytree(source / "C", staged / "C", symlinks=False)
    for rel in ("C/7z.h", "C/7zArcIn.c"):
        path = staged / rel
        raw = path.read_bytes()
        path.write_bytes(raw.replace(b"\r\n", b"\n"))
    env = build_deps.isolated_environment({"LC_ALL": "C"})
    for patch_rel in lock.get("patches", []):
        patch_path = ROOT / patch_rel
        if not patch_path.is_file():
            raise FileNotFoundError(f"patch file is missing: {patch_path}")
        build_deps.run(
            ["/usr/bin/patch", "--batch", "--fuzz=0", "-p1", "-i", patch_path],
            env,
            staged,
        )
    return staged


def _check_no_initializers(archive: Path, env: dict[str, str]) -> None:
    import lief

    with tempfile.TemporaryDirectory(prefix="npa-lzma-init-") as temporary:
        directory = Path(temporary)
        listing = subprocess.run(
            [build_deps._xcrun("ar", "iphoneos"), "-t", str(archive)],
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            check=True,
        ).stdout
        objects = [line.strip() for line in listing.splitlines() if line.strip().endswith(".o")]
        for member in objects:
            build_deps.run([build_deps._xcrun("ar", "iphoneos"), "-x", archive, member], env, directory)
            parsed = lief.MachO.parse(str(directory / member))
            binary = list(parsed)[0]
            for section in binary.sections:
                if section.name in FORBIDDEN_INIT_SECTIONS and section.size > 0:
                    raise ValueError(f"initializer section {section.name} in {member}")
            for symbol in binary.symbols:
                name = str(symbol.name).lstrip("_")
                if name.startswith("GLOBAL__sub_I_") or "__cxa_atexit" in str(symbol.name):
                    raise ValueError(f"forbidden initializer symbol {symbol.name} in {member}")


def write_closure(lock: dict[str, Any]) -> None:
    path = ROOT / lock["closure"]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "project_archives="
        + " ".join(Path(item).name for item in lock["output_archives"])
        + "\nsystem_link_args="
        + " ".join(lock["system_link_args"])
        + "\n",
        encoding="utf-8",
    )


def verify_closure(lock: dict[str, Any] | None = None) -> dict[str, Any]:
    lock = load_lock() if lock is None else lock
    env = build_deps.isolated_environment()
    archive = ROOT / lock["output_archives"][0]
    lib_root = ROOT / lock["prefix"] / "lib"
    include_root = ROOT / lock["include_root"]
    if not lib_root.is_dir():
        raise FileNotFoundError(f"lzma library directory is missing: {lib_root}")
    present = sorted(path.name for path in lib_root.iterdir() if path.is_file())
    if present != [archive.name]:
        raise ValueError(f"lzma closure archive set mismatch: {present}")
    archive_info = build_deps._validate_archive(archive, env)
    _check_no_initializers(archive, env)

    forbidden = (*build_deps.FORBIDDEN_PATH_PREFIXES, str(ROOT) + os.sep)
    paths = [archive] + [path for path in include_root.rglob("*") if path.is_file()]
    violations = [
        f"{path}: {prefix}"
        for path in paths
        for prefix in forbidden
        if prefix.encode() in path.read_bytes()
    ]
    if violations:
        raise ValueError("forbidden host path in lzma output: " + "; ".join(violations))

    write_closure(lock)
    report = {
        "target": TARGET,
        "source": lock["sources"][SOURCE_NAME]["version"],
        "archives": {archive.name: archive_info},
        "include_root": str(include_root),
        "lib_root": str(lib_root),
        "system_link_args": list(lock["system_link_args"]),
        "initializers": "none",
        "path_hygiene": "passed",
    }
    verification = ROOT / lock["verification"]
    verification.parent.mkdir(parents=True, exist_ok=True)
    verification.write_text(
        json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return report


def build() -> dict[str, Any]:
    lock = load_lock()
    sdk = build_deps.sdk_path()
    source = _extract_flat_source(lock)
    staged = _stage_and_patch(source, lock)

    prefix = ROOT / lock["prefix"]
    if prefix.exists():
        shutil.rmtree(prefix)
    lib_root = prefix / "lib"
    include_root = ROOT / lock["include_root"]
    obj_root = build_deps.BUILD_DIR / "lzma-obj"
    if obj_root.exists():
        shutil.rmtree(obj_root)
    lib_root.mkdir(parents=True)
    include_root.mkdir(parents=True)
    obj_root.mkdir(parents=True)

    env = build_deps.isolated_environment({"LC_ALL": "C"})
    cc = build_deps._xcrun("clang", "iphoneos")
    ar = build_deps._xcrun("ar", "iphoneos")
    ranlib = build_deps._xcrun("ranlib", "iphoneos")
    cflags = [
        "-target",
        TARGET,
        "-isysroot",
        sdk,
        "-arch",
        "arm64",
        "-miphoneos-version-min=13.0",
        "-fvisibility=hidden",
        "-fno-common",
        "-O2",
        "-g0",
        f"-ffile-prefix-map={ROOT}=.",
        f"-fdebug-prefix-map={ROOT}=.",
        f"-I{staged / 'C'}",
    ]
    for define in lock.get("defines", []):
        cflags.append(f"-D{define}")

    objects: list[Path] = []
    for rel_c in lock["sources_c"]:
        src = staged / "C" / rel_c
        if not src.is_file():
            raise FileNotFoundError(f"missing 7-Zip source file: {src}")
        obj = obj_root / (Path(rel_c).stem + ".o")
        build_deps.run([cc, *cflags, "-c", src, "-o", obj], env)
        objects.append(obj)

    archive = ROOT / lock["output_archives"][0]
    build_deps.run([ar, "-rcs", archive, *objects], env)
    build_deps.run([ranlib, archive], env)

    for rel_h in lock["headers"]:
        hdr = staged / "C" / rel_h
        if not hdr.is_file():
            raise FileNotFoundError(f"missing 7-Zip header file: {hdr}")
        shutil.copy2(hdr, include_root / rel_h)

    return verify_closure(lock)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify-only", action="store_true")
    arguments = parser.parse_args(argv)
    try:
        report = verify_closure() if arguments.verify_only else build()
        print(json.dumps(report, indent=2, sort_keys=True))
    except Exception as error:  # noqa: BLE001
        print(f"lzma build failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

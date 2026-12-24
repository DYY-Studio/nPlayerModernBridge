import hashlib
import io
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from deps import build_deps


def _write_archive(downloads: Path, archive_name: str, top_dir: str, marker: bytes) -> str:
    payload = io.BytesIO()
    with tarfile.open(fileobj=payload, mode="w:gz") as stream:
        info = tarfile.TarInfo(f"{top_dir}/RELEASE")
        info.size = len(marker)
        stream.addfile(info, io.BytesIO(marker))
    raw = payload.getvalue()
    (downloads / archive_name).write_bytes(raw)
    return hashlib.sha256(raw).hexdigest()


class FFmpegConfigurationTests(unittest.TestCase):
    def test_removes_checkout_path_from_embedded_configuration(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "checkout"
            config = Path(directory) / "config.h"
            config.write_text(
                '#define FFMPEG_CONFIGURATION "--prefix='
                f'{root}/build -ffile-prefix-map={root}=."\n'
                f'#define FFMPEG_DATADIR "{root}/share/ffmpeg"\n',
                encoding="utf-8",
            )

            build_deps.sanitize_ffmpeg_configuration(config, root)

            self.assertEqual(
                config.read_text(encoding="utf-8"),
                '#define FFMPEG_CONFIGURATION '
                '"--prefix=./build -ffile-prefix-map=.=."\n'
                f'#define FFMPEG_DATADIR "{root}/share/ffmpeg"\n',
            )


class ExtractSourceTests(unittest.TestCase):
    def test_invalidates_tree_when_stamp_missing_or_hash_changes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sources = root / "sources"
            downloads = root / "downloads"
            downloads.mkdir()
            sha_v1 = _write_archive(downloads, "pkg-1.tar.gz", "pkg-1", b"1.0\n")
            sha_v2 = _write_archive(downloads, "pkg-2.tar.gz", "pkg-2", b"2.0\n")
            lock_v1 = {
                "sources": {
                    "pkg": {
                        "archive_name": "pkg-1.tar.gz",
                        "archive_sha256": sha_v1,
                        "url": "https://example.invalid/pkg-1.tar.gz",
                    }
                }
            }
            lock_v2 = {
                "sources": {
                    "pkg": {
                        "archive_name": "pkg-2.tar.gz",
                        "archive_sha256": sha_v2,
                        "url": "https://example.invalid/pkg-2.tar.gz",
                    }
                }
            }
            stamp = sources / "pkg" / ".archive_sha256"
            stale_tree = sources / "pkg" / "tree"
            stale_tree.mkdir(parents=True)
            (stale_tree / "RELEASE").write_bytes(b"stale\n")

            with (
                mock.patch.object(build_deps, "SOURCE_ROOT", sources),
                mock.patch.object(build_deps, "DOWNLOAD_ROOT", downloads),
            ):
                tree = build_deps.extract_source("pkg", lock_v1)
                self.assertEqual((tree / "RELEASE").read_bytes(), b"1.0\n")
                self.assertEqual(stamp.read_text(encoding="utf-8").strip(), sha_v1)

                cached = tree / "cached.txt"
                cached.write_text("keep", encoding="utf-8")
                with mock.patch.object(
                    build_deps, "fetch_source", side_effect=AssertionError("fetched")
                ):
                    reused = build_deps.extract_source("pkg", lock_v1)
                self.assertEqual(reused, tree)
                self.assertTrue(cached.is_file())

                updated = build_deps.extract_source("pkg", lock_v2)
                self.assertEqual((updated / "RELEASE").read_bytes(), b"2.0\n")
                self.assertFalse(cached.exists())
                self.assertEqual(stamp.read_text(encoding="utf-8").strip(), sha_v2)


if __name__ == "__main__":
    unittest.main()

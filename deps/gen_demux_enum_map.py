#!/usr/bin/env python3
"""Generate bridge/ffmpeg-demux-enum-map.h from the two FFmpeg header trees.

libavcodec/libavutil renumber some public enums across major versions
(AVCodecID and AVPixelFormat both moved between 4.4.x and 9.0.2). The demux
shim copies those enum-valued AVCodecParameters fields into the app's 4.4.x
shaped shadow, so each value must be translated back or the app looks up the
wrong decoder or pixel format.

The table is produced by compiling a name probe against both header trees and
diffing; nothing is hard-coded from memory.
"""

import re
import subprocess
import sys
import tempfile
from collections.abc import Callable
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LEGACY_INCLUDE = ROOT / "build/deps/ffmpeg-core/include"
MODERN_INCLUDE = ROOT / "build/deps/ffmpeg-modern/include"
OUTPUT = ROOT / "bridge/ffmpeg-demux-enum-map.h"
SYNTHETIC_CODEC_ID_TAG = 0x40000000


def enum_body(text: str, enum: str) -> str:
    """Return the body of `enum <enum>`, comment- and brace-aware."""

    start = text.index("enum " + enum)
    i = text.index("{", start) + 1
    depth = 1
    j = i
    while j < len(text) and depth:
        if text.startswith("//", j):
            j = text.index("\n", j)
        elif text.startswith("/*", j):
            j = text.index("*/", j) + 2
        elif text[j] == "{":
            depth += 1
            j += 1
        elif text[j] == "}":
            depth -= 1
            j += 1
        else:
            j += 1
    return text[i : j - 1]


def enum_names(header: Path, enum: str, prefix: str) -> list[str]:
    text = header.read_text(encoding="utf-8", errors="ignore")
    return sorted({match for match in re.findall(rf"\b({prefix}[A-Za-z0-9_]*)\b", enum_body(text, enum))})


def probe(names: list[str], include: Path) -> dict[str, int]:
    lines = [
        "#include <stdio.h>",
        "#include <libavcodec/avcodec.h>",
        "#include <libavutil/pixfmt.h>",
        "int main(void){",
    ]
    lines += [f'printf("{name} %d\\n", (int){name});' for name in names]
    lines.append("return 0;}")
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        source = work / "probe.c"
        binary = work / "probe"
        source.write_text("\n".join(lines), encoding="utf-8")
        subprocess.run(["clang", "-I", str(include), str(source), "-o", str(binary)], check=True)
        out = subprocess.run([str(binary)], check=True, capture_output=True, text=True).stdout
    return {name: int(value) for name, value in (line.split() for line in out.splitlines())}


def build_table(
    legacy: dict[str, int],
    modern: dict[str, int],
    missing_value: Callable[[int], int],
) -> list[tuple[int, int]]:
    """Map every modern value to its 4.4.x value (or fallback), by enum name.

    When several modern names share a value (aliases), every name present in
    4.4.x is collected first so a real mapping is never shadowed by an alias
    that only exists in modern FFmpeg.
    """

    table: dict[int, int] = {}
    matched_modern: set[int] = set()
    for name, modern_value in modern.items():
        legacy_value = legacy.get(name)
        if legacy_value is None:
            continue
        matched_modern.add(modern_value)
        if legacy_value != modern_value:
            if modern_value in table and table[modern_value] != legacy_value:
                raise ValueError(
                    f"Conflicting legacy values for modern {modern_value}: "
                    f"{table[modern_value]} vs {legacy_value} ({name})"
                )
            table[modern_value] = legacy_value
    for modern_value in sorted(set(modern.values())):
        if modern_value != 0 and modern_value not in matched_modern:
            table[modern_value] = missing_value(modern_value)
    return sorted(table.items())


def validate_codec_id_map(
    modern_values: set[int],
    entries: list[tuple[int, int]],
) -> None:
    """Assert AVCodecID modern -> legacy mapping is injective and positive."""

    mapping = dict(entries)
    seen_legacy: dict[int, int] = {}
    for modern_value in sorted(modern_values):
        assert modern_value == 0 or (modern_value & SYNTHETIC_CODEC_ID_TAG) == 0, (
            f"Modern AVCodecID {modern_value} collides with SYNTHETIC_CODEC_ID_TAG"
        )
        legacy_value = mapping.get(modern_value, modern_value)
        if modern_value == 0:
            assert legacy_value == 0, f"AV_CODEC_ID_NONE must map to 0, got {legacy_value}"
        else:
            assert 0 < legacy_value <= 0x7FFFFFFF, (
                f"Non-zero modern AVCodecID {modern_value} mapped to invalid legacy {legacy_value}"
            )
        if legacy_value in seen_legacy:
            raise AssertionError(
                f"AVCodecID collision: modern {seen_legacy[legacy_value]} and "
                f"{modern_value} both map to legacy {legacy_value}"
            )
        seen_legacy[legacy_value] = modern_value


def table(name: str, entries: list[tuple[int, int]], *, synthetic_tag: bool = False) -> str:
    def fmt(legacy: int) -> str:
        if synthetic_tag and legacy >= 0 and (legacy & SYNTHETIC_CODEC_ID_TAG):
            return f"NPA_SYNTHETIC_CODEC_ID_TAG | {legacy & ~SYNTHETIC_CODEC_ID_TAG}"
        return str(legacy)

    rows = "\n".join(f"    {{ {modern}, {fmt(legacy)} }}," for modern, legacy in entries)
    return f"static const npa_enum_map_entry {name}[] = {{\n{rows}\n}};\n"


def main() -> int:
    codec_header = "libavcodec/codec_id.h"
    pix_header = "libavutil/pixfmt.h"
    legacy_codec_names = enum_names(LEGACY_INCLUDE / codec_header, "AVCodecID", "AV_CODEC_ID_")
    modern_codec_names = enum_names(MODERN_INCLUDE / codec_header, "AVCodecID", "AV_CODEC_ID_")
    legacy_pix_names = enum_names(LEGACY_INCLUDE / pix_header, "AVPixelFormat", "AV_PIX_FMT_")
    modern_pix_names = enum_names(MODERN_INCLUDE / pix_header, "AVPixelFormat", "AV_PIX_FMT_")
    # AV_PIX_FMT_NE is a macro used to build names, not an enum constant.
    legacy_pix_names = [name for name in legacy_pix_names if name != "AV_PIX_FMT_NE"]
    modern_pix_names = [name for name in modern_pix_names if name != "AV_PIX_FMT_NE"]

    modern_codecs = probe(modern_codec_names, MODERN_INCLUDE)
    codec_entries = build_table(
        probe(legacy_codec_names, LEGACY_INCLUDE),
        modern_codecs,
        lambda modern_value: SYNTHETIC_CODEC_ID_TAG | modern_value,
    )
    validate_codec_id_map(set(modern_codecs.values()), codec_entries)

    codec = table("npa_codec_id_map", codec_entries, synthetic_tag=True)
    pix = table(
        "npa_pix_fmt_map",
        build_table(
            probe(legacy_pix_names, LEGACY_INCLUDE),
            probe(modern_pix_names, MODERN_INCLUDE),
            lambda _modern_value: -1,
        ),
    )

    OUTPUT.write_text(
        "\n".join(
            [
                "/*",
                " * Generated by deps/gen_demux_enum_map.py - do not edit by hand.",
                " *",
                " * libavcodec/libavutil renumber AVCodecID and AVPixelFormat across major",
                " * versions. The demux shim copies those fields into the app's 4.4.x shaped",
                " * shadow, so each value is translated back here.",
                " *",
                " * AVPixelFormat values with no 4.4.x equivalent map to -1 (AV_PIX_FMT_NONE).",
                " * Non-zero AVCodecID values with no 4.4.x equivalent map to a reversible",
                " * positive synthetic value (NPA_SYNTHETIC_CODEC_ID_TAG | modern) so the",
                " * host retains the track and the modern codec bridge recovers the real id.",
                " */",
                "",
                "#ifndef NPA_FFMPEG_DEMUX_ENUM_MAP_H",
                "#define NPA_FFMPEG_DEMUX_ENUM_MAP_H",
                "",
                f"#define NPA_SYNTHETIC_CODEC_ID_TAG 0x{SYNTHETIC_CODEC_ID_TAG:08x}",
                "",
                "typedef struct npa_enum_map_entry {",
                "    int modern;",
                "    int legacy;",
                "} npa_enum_map_entry;",
                "",
                codec,
                pix,
                "static inline int npa_enum_lookup(const npa_enum_map_entry *table, unsigned count, int value)",
                "{",
                "    unsigned i;",
                "",
                "    for (i = 0; i < count; i++)",
                "        if (table[i].modern == value)",
                "            return table[i].legacy;",
                "    return value;",
                "}",
                "",
                "static inline int npa_codec_id_to_legacy(int codec_id)",
                "{",
                "    int mapped;",
                "",
                "    if (codec_id <= 0)",
                "        return codec_id;",
                "    mapped = npa_enum_lookup(npa_codec_id_map,",
                "                             sizeof(npa_codec_id_map) / sizeof(npa_codec_id_map[0]),",
                "                             codec_id);",
                "    if (mapped == codec_id && ((unsigned)codec_id & NPA_SYNTHETIC_CODEC_ID_TAG))",
                "        return 0;",
                "    return mapped;",
                "}",
                "",
                "static inline int npa_codec_id_to_modern(int legacy_codec_id)",
                "{",
                "    unsigned i;",
                "    int occupied = 0;",
                "",
                "    if (legacy_codec_id <= 0)",
                "        return legacy_codec_id;",
                "    for (i = 0; i < sizeof(npa_codec_id_map) / sizeof(npa_codec_id_map[0]); i++) {",
                "        if (npa_codec_id_map[i].legacy == legacy_codec_id)",
                "            return npa_codec_id_map[i].modern;",
                "        if (npa_codec_id_map[i].modern == legacy_codec_id)",
                "            occupied = 1;",
                "    }",
                "    if (occupied || ((unsigned)legacy_codec_id & NPA_SYNTHETIC_CODEC_ID_TAG))",
                "        return 0;",
                "    return legacy_codec_id;",
                "}",
                "",
                "static inline int npa_pix_fmt_to_legacy(int pix_fmt)",
                "{",
                "    return npa_enum_lookup(npa_pix_fmt_map,",
                "                           sizeof(npa_pix_fmt_map) / sizeof(npa_pix_fmt_map[0]),",
                "                           pix_fmt);",
                "}",
                "",
                "#endif /* NPA_FFMPEG_DEMUX_ENUM_MAP_H */",
                "",
            ]
        ),
        encoding="utf-8",
    )
    print(f"wrote {OUTPUT.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

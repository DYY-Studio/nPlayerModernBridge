"""Archive bridge host offsets generated and verified against supported manifests."""
from __future__ import annotations

import struct
from pathlib import Path

from .manifest import Manifest, load_manifest
from .renderer_bindings import HOST_MANIFESTS

SECTION = "__npa_archive"
RECORD_SIZE = 32 + 9 * 8  # pin[32] + 9 uint64 RVAs = 104 bytes
ARCHIVE_DYLIB_IDS = ("archive",)

# Verified host-internal helper RVAs (relative to imagebase 0x100000000) keyed
# by each host's normalized main_pin_sha256.
ARCHIVE_HELPERS: dict[str, dict[str, int]] = {
    # nPlayer 3.13.0
    "c1f79c6a903a5bd5727a40f40b219b83d76c221c35ea548e6c21858a3a2f5b74": {
        "url_copy": 0x009AF7C8,
        "url_destroy": 0x009B0268,
        "url_get_query": 0x00AD287C,
        "url_remove_query": 0x00AD2A48,
        "client_open_stream": 0x00A2BA20,
        "buffered_stream_init": 0x00B1E43C,
        "task_is_canceled": 0x009C8334,
    },
    # nPlayer Plus 3.13.0
    "9f3f873ffc95e43b5b79fa54d1adf00ec2ffbd032a35ec88f5d21fa38d66395f": {
        "url_copy": 0x0014A66C,
        "url_destroy": 0x0014B10C,
        "url_get_query": 0x0027268C,
        "url_remove_query": 0x00272858,
        "client_open_stream": 0x001CB448,
        "buffered_stream_init": 0x002BCC84,
        "task_is_canceled": 0x00163170,
    },
    # nPlayer 3.14.0
    "af1daa30167a7d708306bff3973a8ec111e101cab635b4949823304f3f9560f8": {
        "url_copy": 0x009BD2B8,
        "url_destroy": 0x009BD8AC,
        "url_get_query": 0x00AE0160,
        "url_remove_query": 0x00AE0344,
        "client_open_stream": 0x00A393A8,
        "buffered_stream_init": 0x00B28FAC,
        "task_is_canceled": 0x009D5EDC,
    },
    # nPlayer 3.14.1
    "367a696473e911cec2596242e1107fb2a29d924ce093c39e8354b67564a0276f": {
        "url_copy": 0x009BDD84,
        "url_destroy": 0x009BE378,
        "url_get_query": 0x00AE11E0,
        "url_remove_query": 0x00AE13C4,
        "client_open_stream": 0x00A3A1A4,
        "buffered_stream_init": 0x00B29788,
        "task_is_canceled": 0x009D6A2C,
    },
    # nPlayer 3.14.2
    "cffa9e4809b51e00e509e3aa8d91f2d1bef7bf8c7ee958c555515b7b814008b7": {
        "url_copy": 0x009B081C,
        "url_destroy": 0x009B0E10,
        "url_get_query": 0x00AC3250,
        "url_remove_query": 0x00AC3434,
        "client_open_stream": 0x00A24CF8,
        "buffered_stream_init": 0x00B06FB0,
        "task_is_canceled": 0x009C6230,
    },
}

_HELPER_ORDER = (
    "url_copy",
    "url_destroy",
    "url_get_query",
    "url_remove_query",
    "client_open_stream",
    "buffered_stream_init",
    "task_is_canceled",
)


def records(manifest: Manifest, dylib_id: str) -> list[bytes]:
    """One frozen binding record for npa_archive_extract_invoke in this host."""
    if dylib_id not in ARCHIVE_DYLIB_IDS:
        raise ValueError(f"unsupported archive dylib id: {dylib_id}")
    helpers = ARCHIVE_HELPERS.get(manifest.main_pin_sha256)
    if helpers is None:
        raise ValueError(f"missing archive helper RVAs for host pin {manifest.main_pin_sha256}")
    apis = [
        api
        for domain in manifest.dylib(dylib_id).domains
        for api in domain.apis
        if api.symbol == "npa_archive_extract_invoke"
    ]
    if len(apis) != 1 or len(apis[0].call_sites) != 1:
        raise ValueError(f"{dylib_id}/npa_archive_extract_invoke requires one frozen caller")
    api = apis[0]
    values = (
        api.call_sites[0] + 4 - manifest.imagebase,
        api.old_target - manifest.imagebase,
        *(helpers[name] for name in _HELPER_ORDER),
    )
    return [bytes.fromhex(manifest.main_pin_sha256) + struct.pack("<9Q", *values)]


def generate_header(directory: Path, output: Path, dylib_id: str) -> None:
    rows = []
    for name in HOST_MANIFESTS:
        for data in records(load_manifest(directory / name), dylib_id):
            pin = ",".join(str(x) for x in data[:32])
            fields = struct.unpack("<9Q", data[32:])
            rows.append("{{" + pin + "}," + ",".join(hex(v) for v in fields) + "}")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(
        "/* Generated from supported host manifests; pins are checked at packaging. */\n"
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
        '__attribute__((used,section("__TEXT,__npa_archive")))\n'
        "static const struct npa_archive_binding npa_archive_bindings[] = {\n"
        + ",\n".join(rows)
        + "\n};\n"
        '_Static_assert(sizeof(struct npa_archive_binding) == 104, "archive binding layout");\n',
        encoding="utf-8",
    )


def verify_table(binary: object, manifest: Manifest | None, dylib_id: str) -> str:
    if manifest is None:
        raise ValueError("archive verification requires a host manifest")
    section = binary.get_section(SECTION)
    if section is None or section.segment_name != "__TEXT":
        raise ValueError("archive read-only binding section is missing")
    content = bytes(section.content)
    expected_rows = records(manifest, dylib_id)
    total = len(HOST_MANIFESTS) * len(expected_rows)
    if len(content) != total * RECORD_SIZE:
        raise ValueError("archive binding table has an unexpected size")
    found = [content[i : i + RECORD_SIZE] for i in range(0, len(content), RECORD_SIZE)]
    for row in expected_rows:
        if found.count(row) != 1:
            raise ValueError("archive binding offsets do not match the host manifest")
    return "host pin, archive caller, original invoke and helpers match"

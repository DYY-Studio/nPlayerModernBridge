import json
import tempfile
import unittest
from pathlib import Path
from zipfile import ZipFile

from npabridge import macho
from npabridge.manifest import (
    branch_opcode,
    encode_branch,
    load_manifest,
    select_manifest,
)
from npabridge.main_pin import main_pin_sha256

from support import SOURCE_IPA


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
MANIFEST_PATH = REPOSITORY_ROOT / "manifests" / "nplayer-3.13.0.json"
MAIN_MEMBER = "Payload/nPlayer.app/nPlayer"
EXPECTED_API_SYMBOLS = frozenset(
    {
        "npa_ass_library_init",
        "npa_ass_set_extract_fonts",
        "npa_ass_set_message_cb",
        "npa_ass_renderer_init",
        "npa_ass_set_frame_size",
        "npa_ass_set_fonts_dir",
        "npa_ass_new_track",
        "npa_ass_process_codec_private",
        "npa_ass_process_data",
        "npa_ass_free_track",
        "npa_ass_flush_events",
        "npa_ass_render_frame",
        "npa_ass_renderer_done",
        "npa_ass_library_done",
        "npa_ass_set_fonts",
    }
)
EXPECTED_CALL_SITES = frozenset(
    {
        0x100A03F50,
        0x100A03FA0,
        0x100A03FB4,
        0x100A03FBC,
        0x100A03FC8,
        0x100A04680,
        0x100A047E8,
        0x100A04800,
        0x100A0482C,
        0x100A0529C,
        0x100A03B40,
        0x100A062F8,
        0x100A06408,
        0x100A035EC,
        0x100A035F4,
        0x100A0394C,
    }
)


def _apis(unit):
    return {api.symbol: api for api in unit.apis}


class ManifestTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not SOURCE_IPA.is_file():
            raise unittest.SkipTest("source IPA is not present")
        cls.manifest = load_manifest(MANIFEST_PATH)
        cls.units = cls.manifest.units()
        cls.libass = cls.manifest.dylib("libass")
        cls.unit = cls.manifest.units(("libass",))[0]
        with ZipFile(SOURCE_IPA) as archive:
            cls.main_bytes = archive.read(MAIN_MEMBER)

    def test_every_unit_is_reachable_from_the_dylib(self):
        self.assertEqual(
            [unit.id for unit in self.units],
            [
                "libass/libass",
                "ffmpeg-full/ffmpeg-core",
                "ffmpeg-full/libswscale",
                "ffmpeg-full/libswresample",
            ],
        )
        self.assertEqual(self.unit.dylib_id, "libass")
        self.assertEqual(self.unit.domain_id, "libass")
        for dylib_id in dict.fromkeys(unit.dylib_id for unit in self.units):
            dylib = self.manifest.dylib(dylib_id)
            selected = [unit for unit in self.units if unit.dylib_id == dylib_id]
            with self.subTest(dylib=dylib_id):
                self.assertEqual(
                    [domain.id for domain in dylib.domains],
                    [unit.domain_id for unit in selected],
                )
                for unit in selected:
                    self.assertEqual(unit.basename, dylib.basename)

    def test_ffmpeg_units_split_the_legacy_scaler_and_resampler(self):
        swscale, swresample = (
            self.manifest.units(("ffmpeg-util",))[0],
            self.manifest.units(("ffmpeg-util",))[1],
        )
        self.assertEqual((swscale.symbol_count, swscale.call_site_count), (5, 13))
        self.assertEqual((swresample.symbol_count, swresample.call_site_count), (6, 7))
        self.assertEqual(
            {api.symbol for api in swscale.apis},
            {
                "npa_sws_alloc_context",
                "npa_sws_getContext",
                "npa_sws_getCachedContext",
                "npa_sws_scale",
                "npa_sws_freeContext",
            },
        )
        self.assertEqual(
            {api.symbol for api in swresample.apis},
            {
                "npa_swr_alloc",
                "npa_swr_alloc_set_opts",
                "npa_swr_set_matrix",
                "npa_swr_init",
                "npa_swr_convert",
                "npa_swr_free",
            },
        )

    def test_ffmpeg_alternatives_conflict(self):
        for combination in (
            ("ffmpeg-full", "ffmpeg-core"),
            ("libass", "ffmpeg-full", "ffmpeg-util"),
        ):
            with self.subTest(combination=combination):
                with self.assertRaises(ValueError) as caught:
                    self.manifest.units(combination)
                self.assertIn("conflicting dylib selection", str(caught.exception))

    def test_the_split_alternative_is_still_selectable(self):
        self.assertEqual(
            [
                unit.id
                for unit in self.manifest.units(("libass", "ffmpeg-core", "ffmpeg-util"))
            ],
            [
                "libass/libass",
                "ffmpeg-util/libswscale",
                "ffmpeg-util/libswresample",
                "ffmpeg-core/ffmpeg-core",
            ],
        )

    def test_shared_domains_are_declared_once(self):
        """A registry lookup must hand every dylib the same domain object."""

        full = self.manifest.dylib("ffmpeg-full")
        self.assertEqual(
            [domain.id for domain in full.domains],
            ["ffmpeg-core", "libswscale", "libswresample"],
        )
        self.assertIs(
            full.domains[0], self.manifest.dylib("ffmpeg-core").domains[0]
        )
        for shared, util in zip(full.domains[1:], self.manifest.dylib("ffmpeg-util").domains):
            self.assertIs(shared, util)

    def test_ffmpeg_full_covers_the_whole_4_4_8_surface(self):
        """The one dylib carries the core, the scaler and the resampler.

        The domain identity is pinned separately; what matters here is that the
        full dylib's three units are the core, the scaler and the resampler at
        their frozen sizes. The renderer is published separately.
        """

        self.assertEqual(
            [
                (unit.domain_id, unit.symbol_count, unit.call_site_count)
                for unit in self.manifest.units(("ffmpeg-full",))
            ],
            [
                ("ffmpeg-core", 99, 449),
                ("libswscale", 5, 13),
                ("libswresample", 6, 7),
            ],
        )

    def test_unit_ids_are_globally_unique(self):
        ids = [unit.id for unit in self.units]
        self.assertEqual(len(ids), len(set(ids)))

    def test_no_call_site_is_shared_between_units(self):
        owners = {}
        for unit in self.units:
            for api in unit.apis:
                for site in api.call_sites:
                    with self.subTest(site=site):
                        self.assertNotIn(site, owners)
                        owners[site] = unit.id

    def test_domain_has_fifteen_unique_apis(self):
        apis = _apis(self.unit)
        self.assertEqual(len(apis), 15)
        self.assertEqual(len({api.symbol for api in self.unit.apis}), 15)

    def test_domain_contains_exact_api_symbol_set(self):
        symbols = {api.symbol for api in self.unit.apis}
        self.assertEqual(symbols, EXPECTED_API_SYMBOLS)

    def test_domain_has_sixteen_callsites(self):
        sites = [site for api in self.unit.apis for site in api.call_sites]
        self.assertEqual(len(sites), 16)

    def test_domain_contains_exact_unique_callsite_set(self):
        sites = [site for api in self.unit.apis for site in api.call_sites]
        self.assertEqual(len(sites), len(set(sites)))
        self.assertEqual(set(sites), EXPECTED_CALL_SITES)

    def test_process_data_has_two_callsites(self):
        api = _apis(self.unit)["npa_ass_process_data"]
        self.assertEqual(api.call_sites, (0x100A0482C, 0x100A0529C))

    def test_free_track_has_expected_callsite(self):
        api = _apis(self.unit)["npa_ass_free_track"]
        self.assertEqual(api.call_sites, (0x100A03B40,))
        self.assertEqual(api.old_target, 0x100C0A2F4)

    def test_symbol_spellings_are_distinct(self):
        api = _apis(self.unit)["npa_ass_library_init"]
        self.assertEqual(api.dlsym_name, "npa_ass_library_init")
        self.assertEqual(api.macho_name, "_npa_ass_library_init")

    def test_unit_reports_its_counts(self):
        self.assertEqual(self.unit.symbol_count, 15)
        self.assertEqual(self.unit.call_site_count, 16)

    def test_binary_baseline_metadata(self):
        self.assertEqual(self.manifest.imagebase, 0x100000000)
        self.assertEqual(
            self.manifest.main_pin_sha256,
            "c1f79c6a903a5bd5727a40f40b219b83d76c221c35ea548e6c21858a3a2f5b74",
        )
        self.assertEqual(self.manifest.dlsym_stub, 0x1011362CC)
        self.assertEqual(self.manifest.dladdr_stub, 0x10113629C)
        self.assertEqual(
            self.manifest.dlsym_stub_thunk,
            bytes.fromhex("302f00f0107640f900021fd6"),
        )
        self.assertEqual(
            self.manifest.dladdr_stub_thunk,
            bytes.fromhex("302f00f0106640f900021fd6"),
        )

    def test_libass_dylib_metadata(self):
        self.assertEqual(self.libass.library_version, "0.17.5")
        self.assertEqual(self.libass.basename, "LibASSBridge.dylib")
        self.assertEqual(
            self.libass.path,
            "@executable_path/Frameworks/LibASSBridge.dylib",
        )
        self.assertEqual(self.libass.install_name, "@rpath/LibASSBridge.dylib")

    def test_a_dylib_can_declare_extra_sites(self):
        """The per-dylib site mechanism is still read from the manifest."""

        data = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
        data["dylibs"][0]["extra_sites"] = [
            {
                "site": "0x100A0392C",
                "expected": "0x35000148",
                "replacement": "0xD503201F",
            }
        ]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / MANIFEST_PATH.name
            path.write_text(json.dumps(data), encoding="utf-8")
            manifest = load_manifest(path)
        sites = manifest.dylib("libass").extra_sites
        self.assertEqual(
            [(site.site, site.expected, site.replacement) for site in sites],
            [(0x100A0392C, 0x35000148, 0xD503201F)],
        )

    def test_font_guards_require_libass(self):
        guards = {0x100A0392C, 0x100ACBC14}
        self.assertEqual({site.site for site in self.libass.extra_sites}, guards)
        for selection in (("libass",), ("ffmpeg-util",), ("ffmpeg-full",), ("renderer-highbit",)):
            with self.subTest(selection=selection):
                selected = {
                    site.site for site in macho.selected_extra_sites(
                        self.manifest, self.manifest.units(selection)
                    )
                }
                self.assertEqual(selected & guards, guards if "libass" in selection else set())
                self.assertIn(0x100AE3C7C, selected)
                self.assertIn(0x100AEE024, selected)
                self.assertIn(0x100A778C8, selected)
                self.assertIn(0x100AD5C34, selected)

    def test_all_manifests_declare_all_four_main_sites(self):
        manifests = sorted((REPOSITORY_ROOT / "manifests").glob("*.json"))
        self.assertEqual(len(manifests), 5)
        for path in manifests:
            with self.subTest(manifest=path.name):
                manifest = load_manifest(path)
                self.assertEqual(len(manifest.main_sites), 4)
                self.assertEqual(manifest.main_sites[0].expected, 0x52807D00)
                self.assertEqual(manifest.main_sites[0].replacement, 0x52800640)
                self.assertEqual(manifest.main_sites[1].expected, 0x52842029)
                self.assertEqual(manifest.main_sites[1].replacement, 0x52846029)
                expected_pwd_pair = (
                    (0xAA1903E3, 0xAA1803E3)
                    if "3.14.2" in path.name
                    else (0xAA1A03E3, 0xAA1903E3)
                )
                self.assertEqual(
                    (manifest.main_sites[2].expected, manifest.main_sites[2].replacement),
                    expected_pwd_pair,
                )
                expected_rar_cancel = (
                    0x5280001A if "3.13.0" in path.name else 0x52800015
                )
                self.assertEqual(manifest.main_sites[3].expected, expected_rar_cancel)
                self.assertEqual(manifest.main_sites[3].replacement, 0x1400000D)

    def test_callback_metadata(self):
        callback = self.libass.callback
        self.assertEqual(callback.app_callback, 0x100A033C4)
        self.assertEqual(callback.prototype, "void(int, const char *, va_list, void *)")
        self.assertEqual(callback.va_list_size, 8)
        self.assertEqual(callback.ignored_argument_register, "x3")

    def test_build_spec_points_at_the_libass_closure(self):
        build = self.libass.build
        self.assertEqual(build.source, "bridge/npa_ass_bridge.c")
        self.assertEqual(build.exports, "bridge/libass.exports")
        self.assertEqual(build.closure, "build/deps/libass-closure.txt")
        self.assertEqual(build.include_root, "build/deps/include")
        self.assertEqual(build.lib_root, "build/deps/lib")

    def test_build_spec_points_at_the_ffmpeg_closure(self):
        build = self.manifest.dylib("ffmpeg-util").build
        self.assertEqual(build.source, "bridge/npa_ffmpeg_util_bridge.c")
        self.assertEqual(build.exports, "bridge/ffmpeg-util.exports")
        self.assertEqual(build.closure, "build/deps/ffmpeg-util-closure.txt")
        self.assertEqual(build.include_root, "build/deps/ffmpeg-util/include")
        self.assertEqual(build.lib_root, "build/deps/ffmpeg-util/lib")
        self.assertEqual(self.manifest.dylib("ffmpeg-util").library_version, "9.0.3")
        self.assertEqual(
            self.manifest.dylib("ffmpeg-util").install_name, "@rpath/LibFFmpegUtilBridge.dylib"
        )
        self.assertIsNone(self.manifest.dylib("ffmpeg-util").callback)
        self.assertEqual(self.manifest.dylib("ffmpeg-util").extra_sites, ())

    def test_manifest_declares_the_frozen_abi(self):
        self.assertEqual(self.manifest.app_version, "3.13.0")
        self.assertEqual(self.manifest.target_abi.platform.upper(), "IOS")
        self.assertEqual(self.manifest.target_abi.dl_info_size, 32)
        self.assertEqual(
            (
                self.manifest.target_abi.dl_info_fname_offset,
                self.manifest.target_abi.dl_info_fbase_offset,
                self.manifest.target_abi.dl_info_sname_offset,
                self.manifest.target_abi.dl_info_saddr_offset,
            ),
            (0, 8, 16, 24),
        )
        self.assertEqual(self.manifest.target_abi.rtld_default_masked, (1 << 64) - 2)

    def test_ipa_member_matches_manifest_pin(self):
        with tempfile.TemporaryDirectory() as directory:
            main = Path(directory) / "main"
            main.write_bytes(self.main_bytes)
            digest = main_pin_sha256(main)
        self.assertEqual(digest, self.manifest.main_pin_sha256)

    def test_manifest_selection_ignores_decryption_and_signature_metadata(self):
        with tempfile.TemporaryDirectory() as directory:
            variant = Path(directory) / "variant-main"
            variant.write_bytes(self.main_bytes)
            binary = macho.parse(variant)
            encryption = binary.encryption_info
            signature = binary.code_signature
            raw = bytearray(self.main_bytes)
            raw[
                int(encryption.command_offset) + 12 : int(encryption.command_offset) + 16
            ] = (4096).to_bytes(4, "little")
            signature_size = 64
            raw[
                int(signature.command_offset) + 12 : int(signature.command_offset) + 16
            ] = signature_size.to_bytes(4, "little")
            # The signature blob is part of __LINKEDIT: a different blob size
            # moves the segment's vmsize/filesize.
            linkedit = binary.get_segment(macho.LINKEDIT)
            raw[
                int(linkedit.command_offset) + 0x20 : int(linkedit.command_offset) + 0x28
            ] = (0x1122334455667788).to_bytes(8, "little")
            raw[
                int(linkedit.command_offset) + 0x30 : int(linkedit.command_offset) + 0x38
            ] = (0x99AABBCCDDEEFF00).to_bytes(8, "little")
            raw[int(signature.data_offset) :] = b"\xA5" * signature_size
            variant.write_bytes(raw)

            selected = select_manifest(REPOSITORY_ROOT / "manifests", variant)

        self.assertEqual(selected.app_version, "3.13.0")

    def test_manifest_selection_rejects_a_non_signature_change(self):
        raw = bytearray(self.main_bytes)
        call_site = self.unit.apis[0].call_sites[0]
        file_offset = call_site - self.manifest.imagebase
        raw[file_offset] ^= 1
        with tempfile.TemporaryDirectory() as directory:
            variant = Path(directory) / "changed-main"
            variant.write_bytes(raw)
            with self.assertRaises(ValueError):
                select_manifest(REPOSITORY_ROOT / "manifests", variant)

    def test_every_original_bl_word_matches_ipa(self):
        for unit in self.units:
            for api in unit.apis:
                for call_site in api.call_sites:
                    with self.subTest(unit=unit.id, symbol=api.symbol, call_site=call_site):
                        file_offset = call_site - self.manifest.imagebase
                        actual = int.from_bytes(
                            self.main_bytes[file_offset : file_offset + 4], "little"
                        )
                        self.assertEqual(
                            actual,
                            encode_branch(branch_opcode(actual), call_site, api.old_target),
                        )


if __name__ == "__main__":
    unittest.main()

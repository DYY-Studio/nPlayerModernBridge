import subprocess
from pathlib import Path

import pytest
from npabridge import macho, verify
from npabridge.manifest import load_manifest
from npabridge.renderer_bindings import HOST_MANIFESTS, RENDERER_DYLIB_IDS

ROOT = Path(__file__).resolve().parents[1]
MANIFESTS = [load_manifest(ROOT / 'manifests' / name) for name in HOST_MANIFESTS]

# The six patches are the frozen sites for the standard build; Plus, 3.14.0,
# 3.14.1, and 3.14.2 carry the mapped equivalents.
STANDARD_SITES = {
    0x1009A7098: (0x52800A02, 0x52800E62),
    0x1009A77AC: (0x52800A02, 0x52800E62),
    0x100B17730: (0x52860EC2, 0x52864602),
    0x100B17734: (0x72A68642, 0x72AF0682),
    0x100B81A88: (0x39452000, 0x52800020),
    0x1009A6D48: (0x1A890100, 0x52800020),
}
PLUS_SITES = {
    0x10018E6C4: (0x52800A02, 0x52800E62),
    0x10018EDD8: (0x52800A02, 0x52800E62),
    0x1002B5F78: (0x52860EC2, 0x52864602),
    0x1002B5F7C: (0x72A68642, 0x72AF0682),
    0x100320278: (0x39452000, 0x52800020),
    0x10018E374: (0x1A890100, 0x52800020),
}
V314_SITES = {
    0x1009B4AF8: (0x52800A02, 0x52800E62),
    0x1009B5200: (0x52800A02, 0x52800E62),
    0x100B226F8: (0x52860EC2, 0x52864602),
    0x100B226FC: (0x72A68642, 0x72AF0682),
    0x100B8E5E8: (0x39452000, 0x52800020),
    0x1009B47A8: (0x1A890100, 0x52800020),
}
V3141_SITES = {
    0x1009B55C4: (0x52800A02, 0x52800E62),
    0x1009B5CCC: (0x52800A02, 0x52800E62),
    0x100B22ED4: (0x52860EC2, 0x52864602),
    0x100B22ED8: (0x72A68642, 0x72AF0682),
    0x100B8F070: (0x39452000, 0x52800020),
    0x1009B5274: (0x1A890100, 0x52800020),
}
V3142_SITES = {
    0x1009A84EC: (0x52800A02, 0x52800E62),
    0x1009A8BCC: (0x52800A02, 0x52800E62),
    0x100B00BE4: (0x52860EC2, 0x52864602),
    0x100B00BE8: (0x72A68642, 0x72AF0682),
    0x100B66E84: (0x39452000, 0x52800020),
    0x1009A81F8: (0x1A890100, 0x52800020),
}


def test_hdr_is_a_renderer_dylib():
    assert 'renderer-pp-hdr' in RENDERER_DYLIB_IDS
    for manifest in MANIFESTS:
        dylib = manifest.dylib('renderer-pp-hdr')
        assert dylib.basename == 'LibRendererPPHDRBridge.dylib'
        assert [api.symbol for domain in dylib.domains for api in domain.apis] == [
            'npa_renderer_pp_hdr_shader_source',
            'npa_renderer_pp_hdr_draw',
            'npa_renderer_pp_hdr_upload_textures',
        ]
        assert dylib.conflicts == ()


@pytest.mark.parametrize(
    'manifest,expected',
    list(zip(MANIFESTS, (STANDARD_SITES, PLUS_SITES, V314_SITES, V3141_SITES, V3142_SITES), strict=True)),
)
def test_hdr_patches(manifest, expected):
    sites = {site.site: (site.expected, site.replacement)
             for site in manifest.dylib('renderer-pp-hdr').extra_sites}
    assert sites == expected
    api = manifest.dylib('renderer-pp-hdr').domains[0].apis[0]
    assert len(api.call_sites) == 1


def test_hdr_closure_links_only_system_frameworks():
    closure = (ROOT / 'deps/renderer-pp-hdr-closure.txt').read_text()
    values = dict(line.split('=', 1) for line in closure.splitlines())
    assert not values['project_archives'].strip()
    assert values['system_link_args'].split() == [
        '-framework', 'QuartzCore',
        '-framework', 'CoreGraphics',
        '-framework', 'Foundation',
    ]


def test_hdr_can_be_selected_with_highbit():
    for manifest in MANIFESTS:
        units = manifest.units(['libass', 'renderer-highbit', 'renderer-pp-hdr'])
        assert [unit.dylib_id for unit in units] == [
            'libass', 'renderer-highbit', 'renderer-pp-hdr']


def test_hdr_shader_rewrite(tmp_path):
    from npabridge.renderer_bindings import generate_header

    generate_header(
        ROOT / 'manifests', tmp_path / 'renderer-pp-hdr-bindings.h', 'renderer-pp-hdr')
    output = tmp_path / 'probe'
    subprocess.run([
        'xcrun', 'clang', '-O2', '-Werror=implicit-function-declaration',
        '-I' + str(tmp_path), str(ROOT / 'tests/renderer_pp_hdr_probe.c'),
        '-framework', 'QuartzCore', '-framework', 'CoreGraphics',
        '-framework', 'CoreFoundation', '-framework', 'Foundation',
        '-o', str(output),
    ], check=True)
    subprocess.run([str(output)], check=True)


def test_hdr_bridge_verification():
    path = ROOT / 'build/LibRendererPPHDRBridge.dylib'
    if not path.is_file():
        pytest.skip('renderer-pp-hdr bridge has not been built')
    for manifest in MANIFESTS:
        verify.verify_bridge(path, manifest.dylib('renderer-pp-hdr'), manifest).require()
    assert macho.exported_symbols(macho.parse(path)) == [
        '_npa_renderer_pp_hdr_draw',
        '_npa_renderer_pp_hdr_shader_source',
        '_npa_renderer_pp_hdr_upload_textures',
    ]

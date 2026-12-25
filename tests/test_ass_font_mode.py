"""Reject stale or mismatched artifacts when choosing a font implementation."""
import hashlib
import json
import platform
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from npabridge import build_bridge

ROOT = Path(__file__).resolve().parents[1]


def test_verify_requires_selected_mode_and_matching_artifact(tmp_path, monkeypatch):
    output = tmp_path / 'LibASSBridge.dylib'
    output.write_bytes(b'current-build')
    monkeypatch.setattr(build_bridge, 'OBJECT_ROOT', tmp_path)
    monkeypatch.setattr(build_bridge, 'output_path', lambda _: output)
    (tmp_path / 'libass-font-mode.json').write_text(json.dumps({
        'font_mode': 'bridge-isolation',
        'output_sha256': hashlib.sha256(output.read_bytes()).hexdigest(),
    }))
    build_bridge.verify_font_mode('bridge-isolation')
    with pytest.raises(ValueError, match='requested libass-patch'):
        build_bridge.verify_font_mode('libass-patch')
    output.write_bytes(b'replaced-build')
    with pytest.raises(ValueError, match='does not match'):
        build_bridge.verify_font_mode('bridge-isolation')


def test_failed_dependency_build_removes_published_libass(tmp_path, monkeypatch):
    output = tmp_path / 'LibASSBridge.dylib'
    stamp = tmp_path / 'libass-font-mode.json'
    verification = tmp_path / 'libass-verification.json'
    for path in (output, stamp, verification):
        path.write_text('previous-success')
    monkeypatch.setattr(build_bridge, 'OBJECT_ROOT', tmp_path)
    monkeypatch.setattr(build_bridge, 'output_path', lambda _: output)
    monkeypatch.setattr(build_bridge, 'load_closure', lambda _: ((), ()))

    def fail(_):
        raise RuntimeError('source patch failed')

    monkeypatch.setattr(build_bridge, '_run', fail)
    with pytest.raises(RuntimeError, match='source patch failed'):
        build_bridge.build_dylib('libass')
    assert not any(path.exists() for path in (output, stamp, verification))


def test_isolated_bridge_null_guards_and_dedup_set_fonts(tmp_path):
    if sys.platform != 'darwin' or platform.machine() != 'arm64' or not shutil.which('xcrun'):
        pytest.skip('requires Apple arm64 macOS host')
    include_dir = ROOT / 'build/deps/include'
    if not (include_dir / 'ass/ass.h').is_file():
        pytest.skip('requires built libass headers')

    probe_c = tmp_path / 'probe.c'
    probe_c.write_text(
        """#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#include "ass/ass.h"

static int g_set_fonts_calls = 0;

ASS_Library *ass_library_init(void) { return calloc(1, 8); }
void ass_library_done(ASS_Library *priv) { free(priv); }
void ass_set_fonts_dir(ASS_Library *priv, const char *fonts_dir) { (void)priv; (void)fonts_dir; }
void ass_set_extract_fonts(ASS_Library *priv, int extract) { (void)priv; (void)extract; }
void ass_set_message_cb(ASS_Library *priv, void (*cb)(int, const char *, va_list, void *), void *data) {
    (void)priv; (void)cb; (void)data;
}
ASS_Renderer *ass_renderer_init(ASS_Library *lib) { (void)lib; return calloc(1, 8); }
void ass_renderer_done(ASS_Renderer *priv) { free(priv); }
void ass_set_frame_size(ASS_Renderer *priv, int w, int h) { (void)priv; (void)w; (void)h; }
void ass_set_fonts(ASS_Renderer *priv, const char *f, const char *fam, int dfp, const char *cfg, int upd) {
    (void)priv; (void)f; (void)fam; (void)dfp; (void)cfg; (void)upd;
    g_set_fonts_calls++;
}
ASS_Image *ass_render_frame(ASS_Renderer *priv, ASS_Track *track, long long now, int *change) {
    (void)priv; (void)track; (void)now;
    if (change) *change = 0;
    return NULL;
}
ASS_Track *ass_new_track(ASS_Library *lib) { (void)lib; return calloc(1, 8); }
void ass_free_track(ASS_Track *track) { free(track); }
void ass_process_data(ASS_Track *track, const char *data, int size) { (void)track; (void)data; (void)size; }
void ass_process_codec_private(ASS_Track *track, const char *data, int size) { (void)track; (void)data; (void)size; }
void ass_flush_events(ASS_Track *track) { (void)track; }

extern ASS_Library *npa_ass_library_init(void);
extern void npa_ass_library_done(ASS_Library *);
extern void npa_ass_set_fonts_dir(ASS_Library *, const char *);
extern void npa_ass_set_extract_fonts(ASS_Library *, int);
extern void npa_ass_set_message_cb(ASS_Library *, void (*)(int, const char *, va_list, void *), void *);
extern ASS_Renderer *npa_ass_renderer_init(ASS_Library *);
extern void npa_ass_renderer_done(ASS_Renderer *);
extern void npa_ass_set_frame_size(ASS_Renderer *, int, int);
extern void npa_ass_set_fonts(ASS_Renderer *, const char *, const char *, int, const char *, int);
extern ASS_Track *npa_ass_new_track(ASS_Library *);
extern ASS_Image *npa_ass_render_frame(ASS_Renderer *, ASS_Track *, long long, int *);
extern void npa_ass_process_codec_private(ASS_Track *, const char *, int);
extern void npa_ass_process_data(ASS_Track *, const char *, int);
extern void npa_ass_flush_events(ASS_Track *);
extern void npa_ass_free_track(ASS_Track *);

int main(void) {
    npa_ass_library_done(NULL);
    npa_ass_set_fonts_dir(NULL, "/fonts");
    npa_ass_set_extract_fonts(NULL, 1);
    npa_ass_set_message_cb(NULL, NULL, NULL);
    assert(npa_ass_renderer_init(NULL) == NULL);
    npa_ass_renderer_done(NULL);
    npa_ass_set_frame_size(NULL, 1280, 720);
    npa_ass_set_fonts(NULL, "f", "fam", 0, "cfg", 1);
    assert(npa_ass_new_track(NULL) == NULL);
    assert(npa_ass_render_frame(NULL, NULL, 0, NULL) == NULL);
    npa_ass_process_codec_private(NULL, "x", 1);
    npa_ass_process_data(NULL, "x", 1);
    npa_ass_flush_events(NULL);
    npa_ass_free_track(NULL);

    ASS_Library *lib = npa_ass_library_init();
    ASS_Renderer *ren = npa_ass_renderer_init(lib);
    assert(lib && ren);
    assert(npa_ass_render_frame(ren, NULL, 0, NULL) == NULL);

    npa_ass_set_frame_size(ren, 1920, 1080);
    ASS_Track *tracks[4];
    for (int i = 0; i < 4; i++) {
        tracks[i] = npa_ass_new_track(lib);
        assert(tracks[i] != NULL);
        npa_ass_set_fonts(ren, "sans.ttf", "Sans", 0, NULL, 1);
    }
    assert(g_set_fonts_calls == 4);

    /* Identical call with all tracks already loaded must skip all tracks. */
    npa_ass_set_fonts(ren, "sans.ttf", "Sans", 0, NULL, 1);
    assert(g_set_fonts_calls == 4);

    /* Each config field change must reconfigure all 4 tracks. */
    npa_ass_set_fonts(ren, "serif.ttf", "Sans", 0, NULL, 1);
    assert(g_set_fonts_calls == 8);
    npa_ass_set_fonts(ren, "serif.ttf", "Serif", 0, NULL, 1);
    assert(g_set_fonts_calls == 12);
    npa_ass_set_fonts(ren, "serif.ttf", "Serif", 0, "/tmp/fonts.conf", 1);
    assert(g_set_fonts_calls == 16);
    npa_ass_set_fonts(ren, "serif.ttf", "Serif", 0, "/tmp/fonts.conf", 0);
    assert(g_set_fonts_calls == 20);

    for (int i = 0; i < 4; i++) npa_ass_free_track(tracks[i]);
    npa_ass_renderer_done(ren);
    npa_ass_library_done(lib);
    return 0;
}
""",
        encoding='utf-8',
    )
    bridge_obj = tmp_path / 'isolated.o'
    probe_bin = tmp_path / 'probe'
    subprocess.run(
        [
            'xcrun', 'clang', '-O2', '-Wall', '-Wextra', '-Werror',
            f'-I{include_dir}',
            '-c', str(ROOT / 'bridge/npa_ass_isolated_bridge.c'),
            '-o', str(bridge_obj),
        ],
        check=True,
    )
    subprocess.run(
        [
            'xcrun', 'clang', '-O2', '-Wall', '-Wextra', '-Werror',
            f'-I{include_dir}',
            str(probe_c), str(bridge_obj),
            '-o', str(probe_bin),
        ],
        check=True,
    )
    subprocess.run([str(probe_bin)], check=True)

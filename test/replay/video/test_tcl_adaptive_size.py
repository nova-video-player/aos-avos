# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay sfdec_init's BeyondTV4 AVC size hints and retry against a mocked MediaCodec."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from native_replay import ROOT, extract

MOCKS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#define DBG if (0)
#define LOG(...) ((void)0)
#define PROP_VALUE_MAX 92
typedef int media_status_t, sfdec_codec_t, sfdec_flags_t;
enum { AMEDIA_OK = 0 };
enum { SFDEC_VIDEO_AVC, SFDEC_VIDEO_HEVC, SFDEC_VIDEO_DOLBY_VISION };
enum { SFDEC_FLAG_DOVI_RESHAPE = 1, SFDEC_FLAG_DOVI_SDR = 2 };
struct ANativeWindow {};
struct sfdec_dovi_gl_t {};
struct AMediaFormat { std::map<std::string, int64_t> keys; };
struct AMediaCodec { std::string name; bool failed = false; };

static const char *device;
static int configure_failures, start_failures;     // Fail the first N calls.
static int codecs, formats, created, configures;   // Live objects, then totals.
static std::map<std::string, int64_t> first, last; // Keys of the first and last configure.
static std::string last_name;
static int err_count;

static int __system_property_get(const char *key, char *value) {
    assert(!strcmp(key, "ro.product.device"));
    strcpy(value, device);
    return (int)strlen(value);
}
static int sfdec_android_api_level() { return 30; }
static int64_t get_monotonic_ns() { return 1; }
static const char *get_mimetype(int) { return "video/test"; }
static AMediaCodec *AMediaCodec_createCodecByName(const char *name) {
    codecs++; created++;
    AMediaCodec *codec = new AMediaCodec;
    codec->name = name;
    return codec;
}
static AMediaCodec *AMediaCodec_createDecoderByType(const char *) {
    return AMediaCodec_createCodecByName("(type)");
}
static int AMediaCodec_delete(AMediaCodec *codec) { assert(codec); codecs--; delete codec; return 0; }
static AMediaFormat *AMediaFormat_new() { formats++; return new AMediaFormat; }
static int AMediaFormat_delete(AMediaFormat *format) { assert(format); formats--; delete format; return 0; }
static void AMediaFormat_setInt32(AMediaFormat *f, const char *key, int32_t v) { f->keys[key] = v; }
static void AMediaFormat_setInt64(AMediaFormat *f, const char *key, int64_t v) { f->keys[key] = v; }
static void AMediaFormat_setString(AMediaFormat *f, const char *key, const char *) { f->keys[key] = 1; }
static void AMediaFormat_setBuffer(AMediaFormat *f, const char *key, const void *, size_t n) { f->keys[key] = n; }
static int AMediaCodec_configure(AMediaCodec *codec, AMediaFormat *format, ANativeWindow *, void *, int) {
    assert(!codec->failed); // A failed codec must not be reused.
    last = format->keys;
    last_name = codec->name;
    if (!configures++) first = last;
    if (configure_failures > 0) { configure_failures--; codec->failed = true; return -1; }
    return AMEDIA_OK;
}
static int AMediaCodec_start(AMediaCodec *codec) {
    if (start_failures > 0) { start_failures--; codec->failed = true; return -1; }
    return AMEDIA_OK;
}
static sfdec_dovi_gl_t *sfdec_dovi_gl_create(ANativeWindow *, int, int, bool, int64_t) { return nullptr; }
static ANativeWindow *sfdec_dovi_gl_codec_window(sfdec_dovi_gl_t *) { return nullptr; }
static void sfdec_dovi_gl_destroy(sfdec_dovi_gl_t *) {}
'''

CASES = r'''
static ANativeWindow window;
struct Request {
    const char *device = "BeyondTV4";
    int codec = SFDEC_VIDEO_AVC, flags = 0, width = 1280, height = 720;
    ANativeWindow *surface = &window;
    int configure_failures = 0, start_failures = 0;
    const char *name = nullptr;
};
static bool open_decoder(const Request &r) {
    device = r.device;
    configure_failures = r.configure_failures;
    start_failures = r.start_failures;
    created = configures = 0;
    first.clear();
    last.clear();
    int width = r.width, height = r.height, reorder = 0;
    sfdec_priv_t *sfdec = sfdec_init(r.codec, r.flags, &width, &height, 0, 1000, 4096, r.surface,
        nullptr, 0, &reorder, 1, 1, 1, 1, nullptr, 0, r.name, 1, 24, 0);
    bool opened = sfdec != nullptr;
    if (sfdec) {
        assert(sfdec->started && codecs == 1 && formats == 1);
        sfdec_destroy(sfdec);
    }
    assert(codecs == 0 && formats == 0); // Nothing leaks on success, retry or failure.
    return opened;
}
static bool hinted(const std::map<std::string, int64_t> &keys) {
    assert(keys.count("max-width") == keys.count("max-height"));
    return keys.count("max-width") != 0;
}
static void check_untouched(Request r) {
    assert(open_decoder(r) && created == 1 && !hinted(last));
    r.configure_failures = 1; // No extra attempt outside the workaround.
    assert(!open_decoder(r) && created == 1);
}
int main() {
    Request tcl;
    assert(open_decoder(tcl) && created == 1);
    assert(last["max-width"] == 1280 && last["max-height"] == 720);

    Request r = tcl; r.device = "BeyondTV"; check_untouched(r);
    r = tcl; r.device = "BeyondTV40"; check_untouched(r);
    r = tcl; r.device = ""; check_untouched(r);
    r = tcl; r.codec = SFDEC_VIDEO_HEVC; check_untouched(r);
    r = tcl; r.codec = SFDEC_VIDEO_DOLBY_VISION; check_untouched(r);
    r = tcl; r.flags = SFDEC_FLAG_DOVI_RESHAPE; check_untouched(r);
    r = tcl; r.surface = nullptr; check_untouched(r);
    r = tcl; r.width = 0; check_untouched(r);
    r = tcl; r.height = 0; check_untouched(r);

    // Configure or start failure: one retry on a fresh codec, dropping only the hints.
    // Ordinary AVC playback selects the decoder by MIME type rather than by name.
    for (const char *name : {(const char *)nullptr, "OMX.realtek.video.decoder"}) {
        for (int start = 0; start < 2; start++) {
            r = tcl;
            r.name = name;
            (start ? r.start_failures : r.configure_failures) = 1;
            assert(open_decoder(r) && created == 2 && configures == 2);
            assert(hinted(first) && !hinted(last) && last_name == (name ? name : "(type)"));
            first.erase("max-width");
            first.erase("max-height");
            assert(first == last);
            (start ? r.start_failures : r.configure_failures) = 2;
            assert(!open_decoder(r) && created == 2);
        }
    }
    return 0;
}
'''


class TclAdaptiveSizeTest(unittest.TestCase):
    def test_size_hints_scope_and_retry(self):
        backend = (ROOT / 'external/android/libsfdec/sfdec_ndkmediacodec.cpp').read_text()
        checks = backend[backend.index('#define CHECK(x)'):backend.index('static int init_renderer(')]
        code = '\n'.join((
            MOCKS, 'typedef struct sfdec_mediacodec sfdec_priv_t;',
            extract(backend, 'struct sfdec_mediacodec\n{') + ';',
            extract(backend, 'static void sfdec_destroy(sfdec_priv_t *sfdec)\n{'), checks,
            *(extract(backend, 'static int map_color_' + name + '(')
              for name in ('transfer', 'standard', 'range')),
            extract(backend, 'static sfdec_priv_t *sfdec_init('), CASES))
        with tempfile.TemporaryDirectory(prefix='avos-replay-') as directory:
            path = Path(directory) / 'replay.cpp'
            binary = path.with_suffix('')
            path.write_text(code)
            subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-parameter', '-Wno-unused-variable', '-fsanitize=undefined',
                            str(path), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()

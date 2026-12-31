# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay adaptive playback, source frame rates and retries against a mocked MediaCodec."""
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
enum { SFDEC_VIDEO_AVC, SFDEC_VIDEO_HEVC, SFDEC_VIDEO_DOLBY_VISION, SFDEC_VIDEO_MPEG4 };
struct ANativeWindow {};
struct sfdec_dovi_gl_t {};
struct AMediaFormat {
    std::map<std::string, int64_t> keys;
    std::map<std::string, float> floats;
};
struct AMediaCodec { std::string name; bool failed = false; };

static const char *device;
static int configure_failures, start_failures;     // Fail the first N calls.
static int codecs, formats, created, configures;   // Live objects, then totals.
static std::map<std::string, int64_t> first, last; // Keys of the first and last configure.
static std::map<std::string, float> first_floats, last_floats;
static std::string last_name;
static int err_count;
static int api_level = 30, lookups, updates, update_error;
static bool missing_symbol;
static float updated_rate;

static int __system_property_get(const char *key, char *value) {
    assert(!strcmp(key, "ro.product.device"));
    strcpy(value, device);
    return (int)strlen(value);
}
static int sfdec_android_api_level() { return api_level; }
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
static void AMediaFormat_setFloat(AMediaFormat *f, const char *key, float v) { f->floats[key] = v; }
static void AMediaFormat_setInt64(AMediaFormat *f, const char *key, int64_t v) { f->keys[key] = v; }
static void AMediaFormat_setString(AMediaFormat *f, const char *key, const char *) { f->keys[key] = 1; }
static void AMediaFormat_setBuffer(AMediaFormat *f, const char *key, const void *, size_t n) { f->keys[key] = n; }
static int AMediaCodec_configure(AMediaCodec *codec, AMediaFormat *format, ANativeWindow *, void *, int) {
    assert(!codec->failed); // A failed codec must not be reused.
    last = format->keys;
    last_floats = format->floats;
    last_name = codec->name;
    if (!configures++) { first = last; first_floats = last_floats; }
    if (configure_failures > 0) { configure_failures--; codec->failed = true; return -1; }
    return AMEDIA_OK;
}
static int AMediaCodec_start(AMediaCodec *codec) {
    if (start_failures > 0) { start_failures--; codec->failed = true; return -1; }
    return AMEDIA_OK;
}
static media_status_t set_parameters(AMediaCodec *codec, const AMediaFormat *params) {
    assert(codec && !codec->failed && formats == 2);
    assert(params->keys.empty() && params->floats.size() == 1);
    updated_rate = params->floats.at("operating-rate");
    updates++;
    return update_error;
}
#define RTLD_DEFAULT nullptr
static void *mock_lookup(void *, const char *name) {
    assert(api_level >= 26 && !strcmp(name, "AMediaCodec_setParameters"));
    lookups++;
    return missing_symbol ? nullptr : reinterpret_cast<void *>(set_parameters);
}
#define dlsym mock_lookup
static ssize_t sfdec_send_input2(void *, void *, size_t size, int64_t, int, int, int) {
    return size;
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
    int fps_num = 24, fps_den = 1;
    ANativeWindow *surface = &window;
    int configure_failures = 0, start_failures = 0;
    const char *name = nullptr;
};
static sfdec_priv_t *create_decoder(const Request &r) {
    device = r.device;
    configure_failures = r.configure_failures;
    start_failures = r.start_failures;
    created = configures = lookups = updates = 0;
    first.clear();
    last.clear();
    int width = r.width, height = r.height, reorder = 0;
    return sfdec_init(r.codec, r.flags, &width, &height, 0, 1000, 4096, r.surface,
        nullptr, 0, &reorder, 1, 1, 1, 1, nullptr, 0, r.name, r.fps_den, r.fps_num, 0);
}
static bool open_decoder(const Request &r) {
    sfdec_priv_t *sfdec = create_decoder(r);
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
    assert(!last.count("frame-rate") && last_floats.empty());
    r.configure_failures = 1; // No extra attempt outside the workaround.
    assert(!open_decoder(r) && created == 1);
}
static void feed(sfdec_priv_t *decoder) {
    char data = 1;
    assert(sfdec_send_input(decoder, &data, 1, 0, 0, 0) == 1);
    assert(formats == 1);
}
static void check_live(Request r, bool supported) {
    sfdec_priv_t *d = create_decoder(r);
    assert(d && d->started);
    const int initial_configures = configures;
    const float fps = (float)r.fps_num / r.fps_den;
    assert(sfdec_set_playback_speed(d, 100, 100) == 0);
    feed(d);
    assert(!updates);
    assert(sfdec_set_playback_speed(d, 4, 5) == 0);
    assert(sfdec_set_playback_speed(d, 2, 3) == 0);
    assert(!updates); // Never call MediaCodec on the speed-control thread.
    feed(d);
    assert(updates == (supported ? 1 : 0));
    if (supported) assert(updated_rate == fps * 1.5f);
    assert(sfdec_set_playback_speed(d, 100, 150) == 0);
    feed(d);
    assert(updates == (supported ? 1 : 0));
    for (int num : {1, 4, 2}) {
        int before = updates;
        assert(sfdec_set_playback_speed(d, 2, num) == 0);
        feed(d);
        assert(updates == before + (supported ? 1 : 0));
        if (supported) assert(updated_rate == fps * (num / 2.0f));
    }
    assert(sfdec_set_playback_speed(d, 0, 1) != 0);
    assert(sfdec_set_playback_speed(d, 1, -1) != 0);
    feed(d);
    assert(updates == (supported ? 4 : 0));
    assert(d->mFormat->keys == last && d->mFormat->floats == last_floats);
    assert(configures == initial_configures);
    sfdec_destroy(d);
    assert(!codecs && !formats);
}
int main() {
    Request tcl;
    assert(open_decoder(tcl) && created == 1);
    assert(last["max-width"] == 1280 && last["max-height"] == 720);
    assert(!last.count("frame-rate"));

    Request xvid = tcl;
    xvid.codec = SFDEC_VIDEO_MPEG4;
    const int rates[][3] = {{24000,1001,24}, {24,1,24}, {25,1,25}, {30000,1001,30},
                            {30,1,30}, {50,1,50}, {60000,1001,60}, {60,1,60}};
    for (const auto &rate : rates) {
        Request clip = xvid;
        clip.fps_num = rate[0];
        clip.fps_den = rate[1];
        for (int flags : {0, (int)SFDEC_FLAG_ADAPTIVE_ON}) {
            clip.flags = flags;
            assert(open_decoder(clip) && created == 1 && hinted(last));
            if (flags) {
                float fps = (float)rate[0] / rate[1];
                assert(!last.count("frame-rate") && !last.count("operating-rate"));
                assert(last_floats.at("frame-rate") == fps && last_floats.at("operating-rate") == fps);
            } else {
                assert(last_floats.empty());
                assert(last.at("frame-rate") == rate[2] && last.at("operating-rate") == rate[2]);
            }
        }
    }
    for (int invalid : {0, -1}) {
        Request clip = xvid;
        clip.fps_num = invalid;
        assert(open_decoder(clip) && hinted(last) && !last.count("frame-rate"));
        assert(!last.count("operating-rate") && last_floats.empty() && !lookups);
        clip = xvid;
        clip.fps_den = invalid;
        assert(open_decoder(clip) && hinted(last) && !last.count("frame-rate"));
        assert(!last.count("operating-rate") && last_floats.empty() && !lookups);
    }

    Request r = tcl; r.device = "BeyondTV"; check_untouched(r);
    r = tcl; r.device = "BeyondTV40"; check_untouched(r);
    r = tcl; r.device = ""; check_untouched(r);
    r = tcl; r.codec = SFDEC_VIDEO_HEVC; check_untouched(r);
    r = xvid; r.device = "BeyondTV40"; check_untouched(r);
    r = xvid; r.flags = SFDEC_FLAG_ADAPTIVE_OFF; check_untouched(r);
    r = xvid; r.flags = SFDEC_FLAG_SWDEC; check_untouched(r);
    r = xvid; r.surface = nullptr; check_untouched(r);
    r = tcl; r.codec = SFDEC_VIDEO_DOLBY_VISION; check_untouched(r);
    r = tcl; r.flags = SFDEC_FLAG_DOVI_RESHAPE; check_untouched(r);
    r = tcl; r.surface = nullptr; check_untouched(r);
    r = tcl; r.width = 0; check_untouched(r);
    r = tcl; r.height = 0; check_untouched(r);
    r = tcl; r.flags = SFDEC_FLAG_ADAPTIVE_OFF; check_untouched(r);

    Request enabled;
    enabled.device = "OtherTV";
    enabled.flags = SFDEC_FLAG_ADAPTIVE_ON;
    enabled.codec = SFDEC_VIDEO_MPEG4;
    assert(open_decoder(enabled) && created == 1 && hinted(last));
    for (int codec : {SFDEC_VIDEO_AVC, SFDEC_VIDEO_MPEG4, SFDEC_VIDEO_HEVC, SFDEC_VIDEO_DOLBY_VISION}) {
        r = enabled; r.codec = codec;
        assert(open_decoder(r) && created == 1 && hinted(last));
        assert(last_floats.at("frame-rate") == 24 && last_floats.at("operating-rate") == 24);
        assert(last.at("priority") == 0 && last.at("max-input-size") == 4096);
    }
    r = enabled; r.fps_den = 0;
    assert(open_decoder(r) && hinted(last) && !last.count("operating-rate") && last_floats.empty());
    r = enabled; r.flags |= SFDEC_FLAG_SWDEC; check_untouched(r);
    r = enabled; r.flags |= SFDEC_FLAG_DOVI_RESHAPE; check_untouched(r);
    r = enabled; r.surface = nullptr; check_untouched(r);
    r = enabled; r.width = -1; check_untouched(r);
    r = enabled; r.height = 0; check_untouched(r);

    // Configure or start failure: one retry on a fresh codec, dropping only the hints.
    for (Request mode : {tcl, xvid, enabled}) {
        for (const char *name : {(const char *)nullptr, "OMX.realtek.video.decoder"}) {
            for (int start = 0; start < 2; start++) {
                r = mode;
                r.name = name;
                (start ? r.start_failures : r.configure_failures) = 1;
                assert(open_decoder(r) && created == 2 && configures == 2);
                assert(hinted(first) && !hinted(last) && last_name == (r.name ? r.name : "(type)"));
                first.erase("max-width");
                first.erase("max-height");
                assert(last_floats.empty() && !lookups);
                if (mode.flags) {
                    assert(first_floats.size() == 2 && !first.count("operating-rate"));
                    assert(last.at("operating-rate") == 24);
                    last.erase("operating-rate");
                } else if (mode.codec == SFDEC_VIDEO_MPEG4)
                    assert(first.erase("frame-rate") == 1);
                assert(first == last);
                (start ? r.start_failures : r.configure_failures) = 2;
                assert(!open_decoder(r) && created == 2);
            }
        }
    }
    enabled.fps_num = 24000;
    enabled.fps_den = 1001;
    check_live(enabled, true);
    check_live(xvid, true);
    r = enabled; r.flags = 0; r.codec = SFDEC_VIDEO_HEVC;
    check_live(r, true);
    r.flags = SFDEC_FLAG_ADAPTIVE_OFF;
    check_live(r, false);
    assert(!lookups && last.at("operating-rate") == 24);
    r = enabled; r.fps_num = 0; check_live(r, false);
    r = enabled; r.start_failures = 1; check_live(r, false);
    api_level = 25; check_live(enabled, false);
    assert(!lookups);
    api_level = 26; missing_symbol = true; check_live(enabled, false);
    assert(lookups == 1);
    missing_symbol = false; check_live(enabled, true);
    sfdec_priv_t *d = create_decoder(enabled);
    assert(d);
    update_error = -1;
    assert(sfdec_set_playback_speed(d, 1, 2) == 0);
    feed(d);
    assert(sfdec_set_playback_speed(d, 1, 1) == 0);
    feed(d);
    assert(updates == 1 && configures == 1 && d->started);
    sfdec_destroy(d);
    assert(!codecs && !formats);
    return 0;
}
'''


class TclAdaptiveSizeTest(unittest.TestCase):
    def test_adaptive_hints_live_speed_and_retry(self):
        libsfdec = ROOT / 'external/android/libsfdec'
        backend = (libsfdec / 'sfdec_ndkmediacodec.cpp').read_text()
        flags = extract((libsfdec / 'sfdec.h').read_text(), 'enum sfdec_flags {')
        checks = backend[backend.index('#define CHECK(x)'):backend.index('static int init_renderer(')]
        code = '\n'.join((
            MOCKS, flags + ';', 'typedef struct sfdec_mediacodec sfdec_priv_t;',
            extract(backend, 'struct sfdec_mediacodec\n{') + ';',
            extract(backend, 'static void sfdec_destroy(sfdec_priv_t *sfdec)\n{'), checks,
            *(extract(backend, 'static int map_color_' + name + '(')
              for name in ('transfer', 'standard', 'range')),
            extract(backend, 'static sfdec_priv_t *sfdec_init('),
            extract(backend, 'static int sfdec_set_playback_speed('),
            extract(backend, 'static void sfdec_update_operating_rate('),
            extract(backend, 'static ssize_t sfdec_send_input('), CASES))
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

# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay MediaCodec output ownership with injected release and flush errors."""
import unittest

from native_replay import ROOT, extract, run_c, source


class MediaCodecOutputReleaseTest(unittest.TestCase):
    def test_failed_flush_cleanup(self):
        backend = (ROOT / 'external/android/libsfdec/sfdec_ndkmediacodec.cpp').read_text()
        run_c(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#define DBG if (0)
#define DBGCV3 if (0)
#define LOG(...) ((void)printf(__VA_ARGS__))
#define CLOG LOG
#define CHECK(condition) do { if (!(condition)) return -1; } while (0)
#define CHECK_STATUS(err) CHECK((err) == AMEDIA_OK)
typedef int media_status_t, sfdec_codec_t;
typedef void AMediaCodec, AMediaFormat, ANativeWindow, sfdec_dovi_gl_t;
enum { AMEDIA_OK = 0 };
static int releases, flushes, frees, release_status;
static int AMediaCodec_releaseOutputBuffer(void *codec, size_t index, bool render) {
    (void)render;
    assert(codec && index == 7);
    ++releases;
    return release_status;
}
static int AMediaCodec_releaseOutputBufferAtTime(void *codec, size_t index, int64_t deadline) {
    assert(deadline > 0);
    return AMediaCodec_releaseOutputBuffer(codec, index, true);
}
static int AMediaCodec_flush(void *codec) { assert(codec); ++flushes; return -1; }
#define sfdec_dovi_gl_queue(...) ((void)0)
#define sfdec_dovi_gl_flush(...) ((void)0)
static int err_count;
static int64_t get_monotonic_ns(void) { return 1000000000; }
static void free_wrapper(void *wrapper) { ++frees; free(wrapper); }
#define free free_wrapper
''' + extract(backend, 'struct sfdec_mediacodec\n{') + ';\n'
        + extract(backend, 'struct sfbuf\n{') + r''';
typedef struct sfdec_mediacodec sfdec_priv_t, sfdec_t;
typedef struct sfbuf sfbuf_t;
typedef struct { int index; void *android_handle; } VIDEO_FRAME;
''' + extract(backend, 'static int sfdec_flush(')
        + extract(backend, 'static int sfdec_buf_render(')
        + extract(backend, 'static int sfdec_buf_release(')
        + extract(source('codec_sfdec2.c'), 'static int frame_release(') + r'''
static void check_cleanup(int submit, int render, int asap, int64_t deadline, int status) {
    sfdec_t decoder = {0};
    decoder.mCodec = &decoder;
    sfbuf_t *buffer = calloc(1, sizeof(*buffer));
    assert(buffer);
    buffer->index = 7;
    VIDEO_FRAME frame = {.android_handle = buffer};
    releases = flushes = frees = 0;
    release_status = status;
    if (submit) {
        assert(sfdec_buf_render(&decoder, buffer, render, asap, deadline) == status);
        if (status == AMEDIA_OK)
            assert(sfdec_buf_render(&decoder, buffer, render, asap, deadline) == -1);
        assert(releases == 1);
    }
    assert(sfdec_flush(&decoder) == -1 && flushes == 1);
    assert(frame_release(&decoder, &frame) == (submit ? 0 : status));
    assert(releases == 1 && frees == 1 && !frame.android_handle);
    assert(frame_release(&decoder, &frame) == 0 && releases == 1 && frees == 1);
}
int main(void) {
    check_cleanup(1, 1, 0, 1000000, -1); // Timed render.
    check_cleanup(1, 1, 1, 0, -1);       // Immediate render.
    check_cleanup(1, 0, 0, 0, -1);       // Drop.
    check_cleanup(1, 1, 0, 1000000, 0);  // Successful submission.
    check_cleanup(0, 0, 0, 0, 0);        // Cleanup owns the first attempt.
    check_cleanup(0, 0, 0, 0, -1);       // Cleanup propagates its own error.
    return 0;
}
''')

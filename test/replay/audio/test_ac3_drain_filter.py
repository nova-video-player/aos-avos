# Copyright 2026 Courville Software
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Replay the actual filter block: drained AC3 must never be encoded again."""
import unittest

from native_replay import extract, run_c, source


def replay():
    audio = source('stream_audio.c')
    start = audio.index('if( run_filter )')
    end = audio.index('DBG3 serprintf("stream_audio: post-filter frame', start)
    # Include the following JNI/output validation, not just the run_filter block:
    # the regression was an early closing brace leaving the encoder outside it.
    filters = audio[start:end]
    policy = audio[audio.index('int run_filter ='):].split(';', 1)[0] + ';'
    return r'''
#include <assert.h>
#include <string.h>
#define DBG
#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_AC3 0x2000
typedef struct { int channels, samplesPerSec, bitsPerSample; } AUDIO_PROPERTIES;
typedef struct { unsigned char *data; int size, fakeSize, format, channels, bits, samplesPerSec, error; } AUDIO_FRAME;
typedef struct FILTER FILTER;
struct FILTER {
    void *priv;
    int (*open)(FILTER *, AUDIO_PROPERTIES *);
    int (*filter)(FILTER *, AUDIO_FRAME *);
    void (*delete)(FILTER *);
    int (*drain)(FILTER *, AUDIO_FRAME *, int);
};
typedef struct STREAM STREAM;
typedef struct { int (*end)(STREAM *); } SINK;
struct STREAM {
    FILTER *audio_filter_compress, *audio_filter_jni, *audio_filter_ac3, *audio_filter;
    AUDIO_PROPERTIES *audio;
    SINK *audio_sink;
    int audio_filter_level, audio_filter_night_on;
    int audio_decoder_draining, audio_ac3_draining, audio_end, failure;
};
static void serprintf(const char *format, ...) { (void)format; }
static void stream_audio_sink_failed(STREAM *s, const char *reason)
{ (void)reason; s->failure++; }
static int compress_calls, jni_calls, encode_calls, agc_calls, end_calls;
static int queued, fail_jni, fail_encoder, fail_drain;
static unsigned char ac3[] = {0x0b, 0x77, 0x12, 0x34};
static unsigned char pcm[16];
static int compress_filter(FILTER *f, AUDIO_FRAME *a)
{ (void)f; assert(a->format == WAVE_FORMAT_PCM); compress_calls++; return 0; }
static int jni_filter(FILTER *f, AUDIO_FRAME *a)
{ (void)f; jni_calls++; return fail_jni || a->format != WAVE_FORMAT_PCM ? -1 : 0; }
static int encode_filter(FILTER *f, AUDIO_FRAME *a) {
    (void)f; encode_calls++;
    if (fail_encoder || a->format != WAVE_FORMAT_PCM) return -1;
    assert(compress_calls && jni_calls); // PCM transforms precede encoding.
    a->format = WAVE_FORMAT_AC3; a->data = ac3;
    a->size = sizeof(ac3); a->fakeSize = 1536 * 6 * 2;
    return 0;
}
static int agc_filter(FILTER *f, AUDIO_FRAME *a)
{ (void)f; assert(a->format == WAVE_FORMAT_PCM); agc_calls++; return 0; }
static int drain_filter(FILTER *f, AUDIO_FRAME *a, int end) {
    (void)f; (void)end; memset(a, 0, sizeof(*a));
    if (fail_drain) return -1;
    if (queued) {
        queued--;
        *a = (AUDIO_FRAME){.data=ac3, .size=sizeof(ac3), .fakeSize=1536*6*2,
            .format=WAVE_FORMAT_AC3, .channels=6, .bits=16, .samplesPerSec=48000};
    }
    return 0;
}
static int sink_end(STREAM *s) { (void)s; end_calls++; return 0; }
''' + extract(audio, 'static int _stream_audio_drain_ac3(') + r'''
static void apply_filters(STREAM *s, AUDIO_FRAME *frame, int ac3_output_ready,
    int passthrough_active, int ac3_recoding) {
    AUDIO_FRAME audio_frame = *frame;
    int frame_channels = audio_frame.channels;
''' + policy + r'''
    if (!audio_frame.error) {
''' + filters + r'''
    *frame = audio_frame;
}
static FILTER compress = {.priv=&compress, .filter=compress_filter};
static FILTER jni = {.filter=jni_filter};
static FILTER encoder = {.filter=encode_filter, .drain=drain_filter};
static FILTER agc = {.filter=agc_filter};
static SINK sink = {.end=sink_end};
static AUDIO_PROPERTIES props = {6, 48000, 16};
static STREAM stream(void) {
    memset(pcm, 0, sizeof(pcm));
    compress_calls = jni_calls = encode_calls = agc_calls = end_calls = 0;
    queued = fail_jni = fail_encoder = fail_drain = 0;
    return (STREAM){.audio_filter_compress=&compress, .audio_filter_jni=&jni,
        .audio_filter_ac3=&encoder, .audio_filter=&agc, .audio=&props,
        .audio_sink=&sink, .audio_filter_level=1};
}
'''


class Ac3DrainFilterTest(unittest.TestCase):
    def test_pending_and_eof_ac3_bypass_pcm_filters(self):
        run_c(replay() + r'''
int main(void) {
    // Same filter policy before IEC encapsulation and raw compressed output.
    for (int mode = 1; mode <= 2; mode++) {
        for (int eof = 0; eof <= 1; eof++) {
            STREAM s = stream();
            s.audio_decoder_draining = s.audio_ac3_draining = eof;
            queued = 3;
            int writes = 0;
            while (queued) {
                AUDIO_FRAME a;
                int ready = _stream_audio_drain_ac3(&s, &a);
                assert(ready == 1 && !s.audio_end);
                apply_filters(&s, &a, ready, mode != 0, 1);
                assert(!s.failure);
                assert(a.format == WAVE_FORMAT_AC3 && a.data == ac3);
                assert(a.size == sizeof(ac3) && a.fakeSize == 1536*6*2);
                assert(a.data[0] == 0x0b && a.data[1] == 0x77);
                writes++;
            }
            assert(writes == 3 && !end_calls);
            assert(!compress_calls && !jni_calls && !encode_calls && !agc_calls);
            AUDIO_FRAME a;
            assert(_stream_audio_drain_ac3(&s, &a) == 0);
            assert(s.audio_end == eof && end_calls == eof);
            assert(!s.audio_decoder_draining && !s.audio_ac3_draining);
        }
    }
    return 0;
}
''')

    def test_pcm_and_direct_passthrough_keep_their_filter_policy(self):
        run_c(replay() + r'''
int main(void) {
    STREAM s = stream();
    AUDIO_FRAME a = {.data=pcm, .size=sizeof(pcm), .format=WAVE_FORMAT_PCM,
        .channels=6, .bits=16, .samplesPerSec=48000};
    apply_filters(&s, &a, 0, 1, 1);
    assert(!s.failure && compress_calls == 1 && jni_calls == 1 && encode_calls == 1);
    assert(!agc_calls && a.format == WAVE_FORMAT_AC3);

    s = stream(); s.audio_filter_ac3 = NULL;
    a.format = WAVE_FORMAT_PCM;
    apply_filters(&s, &a, 0, 0, 0);
    assert(!s.failure && compress_calls == 1 && agc_calls == 1 && jni_calls == 1);
    assert(!encode_calls && a.format == WAVE_FORMAT_PCM);

    for (int mode = 1; mode <= 2; mode++) {
        s = stream(); s.audio_filter_ac3 = s.audio_filter_jni = NULL;
        a.format = WAVE_FORMAT_AC3;
        apply_filters(&s, &a, 0, mode != 0, 0);
        assert(!s.failure && !compress_calls && !agc_calls && !encode_calls && !jni_calls);
        assert(a.format == WAVE_FORMAT_AC3);
    }
    // Reference drain helper in this replay too, without pending data.
    assert(_stream_audio_drain_ac3(&s, &a) < 0 && s.failure == 1);
    return 0;
}
''')

    def test_real_pcm_transform_and_encoder_failures_are_not_hidden(self):
        run_c(replay() + r'''
int main(void) {
    for (int failure = 0; failure < 3; failure++) {
        STREAM s = stream();
        AUDIO_FRAME a = {.data=pcm, .size=sizeof(pcm), .format=WAVE_FORMAT_PCM,
            .channels=6, .bits=16, .samplesPerSec=48000};
        fail_jni = failure == 0;
        fail_encoder = failure == 1;
        fail_drain = failure == 2;
        if (fail_drain) assert(_stream_audio_drain_ac3(&s, &a) == -1);
        else apply_filters(&s, &a, 0, 1, 1);
        assert(s.failure == 1 && !s.audio_end && !end_calls);
        assert(encode_calls == (failure == 1));
    }
    return 0;
}
''')


if __name__ == '__main__':
    unittest.main()

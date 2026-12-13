# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay the fixed film ratio, packet clocks and chained EOF drains."""
import unittest

from native_replay import extract, run_c, source


HEADERS = r'''
#define CONFIG_SFDEC
#include "global.h"
#include "stream.h"
#include "ac3_recode.h"
#include <assert.h>
#include <math.h>
#include <string.h>
#define DBG if(0)
#define serprintf(...) ((void)0)
'''


class Ac3FilmTest(unittest.TestCase):
    def test_only_explicit_film_backend_can_start_recode_filter(self):
        video = source('stream_video.c')
        audio = source('stream_audio.c')
        start = audio.index('int atempo_filter_enabled =')
        apply = audio.index('use_atempo = (speed_filter != NULL);', start)
        run_c(HEADERS + r'''
static int enabled, stream_audio_speed_backend;
static float speed;
int audio_interface_is_audio_speed_enabled(void) { return enabled; }
int audio_interface_is_using_atempo(void) { return stream_audio_speed_backend != 1; }
float audio_interface_get_audio_speed(void) { return speed; }
''' + extract(video, 'int stream_audio_ac3_film_enabled(') + r'''
static int filter(STREAM *s, int ac3_recoding, int passthrough, int ac3_output_ready) {
    STREAM_FILTER_AUDIO *speed_filter=s->audio_filter_atempo;
    int use_atempo;
''' + audio[start:audio.index('int atempo_accum_enabled', start)] + audio[
            apply:audio.index('if (atempo_gate_log_count', apply)] + r'''
    assert(atempo_filter_enabled == filter_pcm);
    return filter_pcm;
}
int main(void) {
    STREAM_FILTER_AUDIO atempo={0};
    STREAM state={.audio_filter_atempo=&atempo};
    STREAM *s=&state;
    speed=25.f/24;
    for (enabled=0; enabled<=1; enabled++) {
        for (stream_audio_speed_backend=0; stream_audio_speed_backend<3; stream_audio_speed_backend++) {
            s->ac3_film_enabled=stream_audio_ac3_film_enabled();
            assert(!s->ac3_film_enabled);
            for (int transport=1; transport<=2; transport++) {
                assert(!filter(s,1,transport,0) && !s->ac3_atempo_started);
                assert(!filter(s,0,transport,0));
            }
            assert(filter(s,0,0,0)==(enabled && stream_audio_speed_backend!=1));
        }
    }
    stream_audio_speed_backend=AUDIO_SPEED_AC3_FILM;
    enabled=0;
    assert(!stream_audio_ac3_film_enabled());
    enabled=1;
    s->ac3_film_enabled=stream_audio_ac3_film_enabled();
    speed=1.f;
    assert(!filter(s,1,2,0));
    speed=25.f/24;
    assert(filter(s,1,2,0));
    assert(!filter(s,1,2,1));
    speed=1.f;
    assert(filter(s,1,2,0)); // drain any queued audio after display loss
    return 0;
}
''')

    def test_only_matching_constant_film_rate_and_software_audio(self):
        run_c(HEADERS + r'''
static int software = 1;
int audio_interface_is_using_atempo(void) { return software; }
''' + extract(source('stream.c'), 'static int ac3_film_speed_allowed(') + r'''
int main(void) {
    VIDEO_PROPERTIES v = {.valid=1, .rate=24000, .scale=1001,
                          .frame_rate_num=24000, .frame_rate_den=1001};
    STREAM_DEC_AUDIO dec = {.name="ffmpeg"};
    STREAM_FILTER_AUDIO filter = {0};
    STREAM s = {.video=&v, .audio_dec=&dec, .audio_filter_ac3=&filter, .audio_filter_atempo=&filter};
    assert(!ac3_film_speed_allowed(&s, 25025.f/24000));
    s.ac3_film_enabled = 1;
    assert(ac3_film_speed_allowed(&s, 25025.f/24000));
    assert(!ac3_film_speed_allowed(&s, 25.f/24));
    assert(!ac3_film_speed_allowed(&s, 1.25f));
    v.scale = 1000;
    assert(ac3_film_speed_allowed(&s, 25.f/24));
    software = 0;
    assert(!ac3_film_speed_allowed(&s, 25.f/24));
    software = 1;
    v.frame_rate_num = 0;
    assert(!ac3_film_speed_allowed(&s, 25.f/24));
    v.frame_rate_num = 24000;
    dec.name = "MediaCodec";
    assert(!ac3_film_speed_allowed(&s, 25.f/24));
    dec.name = "ffmpeg";
    s.audio_filter_atempo = NULL;
    assert(!ac3_film_speed_allowed(&s, 25.f/24));
    assert(ac3_film_speed_allowed(&s, 1.f));
    return 0;
}
''')

    def test_transport_clocks_use_output_time_and_first_pts(self):
        audio = source('stream_audio.c')
        gate = 'if( use_atempo || s->ac3_atempo_started )'
        duration, samples = audio.split(gate)[1:]
        run_c(HEADERS + r'''
static void stream_sync_mode2_heard_reset(STREAM *s, int clear) { (void)s; (void)clear; }
static void _set_audio_time(STREAM *s, int time) { s->audio_time=time; }
static void _add_audio_time(STREAM *s, int time) { s->audio_time+=time; }
double ts_to_rst_time(double value) { return value*25/24; }
''' + extract(audio, 'static void stream_audio_enter_mode2_sync_samples(') + r'''
int main(void) {
    STREAM state = {.audio_time=-1, .ac3_atempo_started=1,
                    .audio_start_pending=1, .audio_start_pts=4000};
    STREAM *s=&state;
    int use_atempo=0, add_ms=32;
    stream_audio_enter_mode2_sync_samples(s, 4080, 1);
    assert(s->audio_ref_time==4000 && !s->audio_start_pending);
    for (int i=1;i<=1000;i++) {
        int delta = i*AC3_RECODE_FRAME_SAMPLES*1000LL/AC3_RECODE_SAMPLE_RATE;
''' + extract(gate + duration, gate) + r'''
        assert(s->audio_time==4000+i*32);
''' + extract(gate + samples, gate) + r'''
        assert(s->audio_time==4000+i*32);
    }
    // At 1x without adaptation, seed from the current chunk as before.
    s->ac3_atempo_started=0;
    s->audio_start_pending=1;
    s->audio_start_pts=4000;
    stream_audio_enter_mode2_sync_samples(s, 4080, 1);
    assert(s->audio_ref_time==4080);
    return 0;
}
''')

    def test_speed_tail_precedes_encoder_eof(self):
        audio = source('stream_audio.c')
        run_c(HEADERS + r'''
#define _abort(s) 0
static void _pcm_accum_take(STREAM *s, AUDIO_FRAME *a) { (void)s; (void)a; assert(0); }
static int _stream_audio_wait_pcm_output(STREAM *s) { (void)s; assert(0); return -1; }
void stream_atempo_commit_finish(STREAM *s) { (void)s; assert(0); }
void stream_audio_sink_failed(STREAM *s, const char *why) { (void)s; (void)why; assert(0); }
static int tail(STREAM_FILTER_AUDIO *f, AUDIO_FRAME *a, int end) {
    assert(end);
    a->size = f->priv ? 0 : 480;
    f->priv = f;
    return 0;
}
''' + extract(audio, 'static int _stream_audio_drain_atempo(') + extract(
            audio, 'static int _stream_audio_drain_ac3(') + r'''
int main(void) {
    STREAM_FILTER_AUDIO atempo={.drain=tail}, encoder={.drain=tail};
    STREAM s={.audio_filter_atempo=&atempo, .audio_filter_ac3=&encoder,
              .ac3_atempo_started=1, .audio_atempo_draining=1};
    AUDIO_FRAME a={0};
    int ready=0;
    assert(_stream_audio_drain_atempo(&s,&a,&ready)==1 && ready && a.size==480);
    assert(!s.audio_end && !s.audio_ac3_draining);
    assert(_stream_audio_drain_atempo(&s,&a,&ready)==0);
    assert(!s.audio_end && !s.audio_atempo_draining && s.audio_ac3_draining);
    assert(_stream_audio_drain_ac3(&s,&a)==1 && !s.audio_end);
    assert(_stream_audio_drain_ac3(&s,&a)==0 && s.audio_end);
    return 0;
}
''')

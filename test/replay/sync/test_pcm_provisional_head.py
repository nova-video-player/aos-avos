# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay continuity when a broken DAC timestamp leaves atempo uncalibrated."""
import re
import unittest
from native_replay import ROOT, source, extract, run_c


def harness():
    sync = source('stream_sync.c')
    helpers = ''.join(extract(sync, marker) for marker in (
        'static int _stream_pcm_clock_ref_matches(',
        'static int _stream_pcm_head_bridge(',
        'static int _stream_atempo_presented_frames(',
        'int stream_atempo_presentation('))
    names = set(re.findall(r's->(\w+)', helpers)) - {'audio_ctx'}
    header = (ROOT / 'Include/stream.h').read_text()
    fields = '\n'.join(re.search(
        rf'^\s*(?:unsigned int|\w+)\s+{name}\s*;', header, re.M)[0]
        for name in sorted(names))
    return r'''
#include <assert.h>
#include <stdint.h>
#include <limits.h>
#define STREAM_NO_PTS_VALUE INT_MIN
#define AT_PRESENTED_FRAMES_SRC_TIMESTAMP 1
#define AT_PRESENTED_FRAMES_SRC_PLAYHEAD 2
#define MAX(a,b) ((a)>(b)?(a):(b))
#define DBG if(0)
#define serprintf(...) ((void)0)
typedef uint64_t UINT64;
typedef struct { double rst_anchor, ts_anchor, speed; } timeline_state_t;
static timeline_state_t timeline = {10,20,1};
static timeline_state_t timeline_snapshot(void) { return timeline; }
static int stream_dbg_delay, pcm_clock_mutex;
static void pthread_mutex_lock(int *m) { assert(!*m); *m=1; }
static void pthread_mutex_unlock(int *m) { assert(*m); *m=0; }
typedef struct { void *audio_ctx;
''' + fields + r'''
} STREAM;
static int timestamp_returned, last_preference;
static int audio_interface_get_presented_frames(void *ctx, UINT64 *f, int *r,
                                                int *src, int *age, int fresh) {
    assert(ctx && !pcm_clock_mutex); last_preference=fresh;
    *f=48000; *r=48000; *age=0;
    *src=(timestamp_returned && fresh!=2) ? 1 : 2;
    return 1;
}
typedef struct { int heard, heard_rst, state; } ATEMPO_LEDGER_LOOKUP;
static ATEMPO_LEDGER_LOOKUP _stream_atempo_ledger_lookup(STREAM *s, UINT64 f, int r) {
    (void)s; (void)f; (void)r;
    return (ATEMPO_LEDGER_LOOKUP){500000,500000,0};
}
''' + helpers + r'''
static const int64_t start=3000000000LL;
static STREAM seed(void) {
    return (STREAM){.audio_ctx=(void*)1, .put_time_mode=1,
        .pcm_clock_ref_valid=1, .pcm_clock_ref_rst_anchor=10,
        .pcm_clock_ref_ts_anchor=20, .pcm_clock_ref_speed=1,
        .video_speed_num=1, .video_speed_den=1,
        .atempo_ledger_active=1, .atempo_ledger_count=1};
}
static void publish(STREAM *s, int64_t now, int raw) {
    s->pcm_clock_ref_wall_ms=now-20;
    s->pcm_clock_ref_ts=raw-90;
    // Legacy fallback has no measured presentation source.
    s->pcm_clock_ref_source=s->pcm_head_bridge_active ? 2 : 0;
}
static int sample(STREAM *s, int64_t now, int raw, UINT64 frames, int *heard) {
    return _stream_pcm_head_bridge(s,raw,frames,48000,2,0,0,1,now,heard);
}
static STREAM arm(void) {
    STREAM s=seed(); int heard=-1;
    for(int i=0;i<=15;i++) {
        publish(&s,start+i*100,500000+i*100);
        int ok=sample(&s,start+i*100,500000+i*100,48000+i*4800,&heard);
        assert(ok==(i==15));
    }
    assert(heard==501430 && s.pcm_head_bridge_estimated);
    assert(s.pcm_head_bridge_active && s.pcm_head_bridge_offset_ms==-70);
    assert(!s.atempo_ledger_lat_valid);
    return s;
}
'''


class ProvisionalHeadTest(unittest.TestCase):
    def test_advancing_head_recovers_without_timestamp_or_fake_commit(self):
        run_c(harness() + r'''
int main(void) {
    STREAM s=arm(); int heard;
    // Accepted ledger position advances; the preserved phase stays fixed.
    publish(&s,start+1532,501532);
    assert(sample(&s,start+1532,501532,121536,&heard) && heard==501462);
    for(int i=1;i<=200;i++) {
        publish(&s,start+1532+i*10,501532);
        assert(sample(&s,start+1532+i*10,501532,121536,&heard));
        assert(heard==501462); // no wall-time extrapolation of a stalled head
    }
    UINT64 f; int rate,src,age,ts,rst,state;
    // A briefly returning timestamp must not replace the continuity source.
    timestamp_returned=1;
    assert(_stream_atempo_presented_frames(&s,&f,&rate,&src,&age));
    assert(last_preference==2 && src==2);
    assert(!stream_atempo_presentation(&s,&f,&rate,&ts,&rst,&state));
    // A pending speed boundary stops pinning the provisional source. It still
    // cannot commit on an uncalibrated head; fresh DAC evidence can commit.
    s.atempo_commit_count=1; timestamp_returned=0;
    assert(!stream_atempo_presentation(&s,&f,&rate,&ts,&rst,&state));
    assert(last_preference==1);
    timestamp_returned=1;
    assert(stream_atempo_presentation(&s,&f,&rate,&ts,&rst,&state));
    assert(!sample(&s,start+4000,504000,240000,&heard));
    assert(!s.pcm_head_bridge_active && !s.pcm_head_bridge_samples);
    // Independent calibration retains the pre-existing fixed-head policy.
    s=arm(); s.atempo_ledger_lat_valid=1;
    assert(!sample(&s,start+1600,501600,124800,&heard));
    assert(stream_atempo_presentation(&s,&f,&rate,&ts,&rst,&state));
    assert(last_preference==2);
    return 0;
}
''')

    def test_stalled_regressing_stale_and_discontinuous_candidates_do_not_arm(self):
        run_c(harness() + r'''
int main(void) {
    int heard; STREAM s=arm();
    s=seed();
    for(int i=0;i<100;i++) {
        publish(&s,start+i*100,500000);
        assert(!sample(&s,start+i*100,500000,48000,&heard));
    }
    assert(!s.pcm_head_bridge_active);
    s=seed();
    for(int i=0;i<15;i++) {
        publish(&s,start+i*100,500000+i*100);
        assert(!sample(&s,start+i*100,500000+i*100,48000+i*4800,&heard));
    }
    // Counter regression, rate reset and a long observation gap restart grace.
    publish(&s,start+1500,501500);
    assert(!sample(&s,start+1500,501500,1,&heard));
    assert(s.pcm_head_bridge_samples==1);
    assert(!_stream_pcm_head_bridge(&s,501500,48000,44100,2,0,0,1,start+1510,&heard));
    assert(s.pcm_head_bridge_start_ms==start+1510);
    publish(&s,start+2000,502000);
    assert(!sample(&s,start+2000,502000,96000,&heard));
    assert(s.pcm_head_bridge_start_ms==start+2000);
    // Old references and old counter observations cannot contribute evidence.
    assert(!sample(&s,start+2200,502200,105600,&heard));
    assert(!s.pcm_head_bridge_samples);
    publish(&s,start+2210,502210);
    assert(!_stream_pcm_head_bridge(&s,502210,106080,48000,2,101,0,1,start+2210,&heard));
    assert(!s.pcm_head_bridge_samples);
    // A valid immediate timestamp handoff keeps the original behavior.
    s=seed(); publish(&s,start,500000); s.pcm_clock_ref_source=1;
    assert(sample(&s,start,500000,48000,&heard) && heard==499930);
    assert(!s.pcm_head_bridge_estimated);
    return 0;
}
''')

    def test_lifecycle_and_non_unit_speed_invalidate_estimated_bridge(self):
        run_c(harness() + r'''
int main(void) {
    STREAM s; int heard; UINT64 f; int rate,src,age;
#define INVALID(change) do { s=arm(); change; \
    assert(_stream_atempo_presented_frames(&s,&f,&rate,&src,&age)); \
    assert(last_preference==1); \
    assert(!sample(&s,start+1600,501600,124800,&heard)); \
    assert(!s.pcm_head_bridge_active && !s.pcm_head_bridge_samples); } while(0)
    INVALID(s.paused=1); INVALID(s.paused_internal=1);
    INVALID(s.seek_paused=1); INVALID(s.seek_epoch++);
    INVALID(s.audio_lifecycle_generation++); INVALID(s.audio_reconfiguring=1);
    INVALID(s.audio_resume_pending=1); INVALID(s.audio_start_pending=1);
    INVALID(s.audio_speed_diag_epoch++); INVALID(s.atempo_commit_count=1);
    INVALID(s.video_speed_num=12); INVALID(s.manual_audio_hold_pending_ms=1);
    INVALID(s.av_delay++); INVALID(stream_dbg_delay++); stream_dbg_delay=0;
    INVALID(timeline.speed=1.2); timeline.speed=1;
    INVALID(timeline.rst_anchor++); timeline.rst_anchor=10;
    INVALID(timeline.ts_anchor++); timeline.ts_anchor=20;
    s=arm();
    assert(!_stream_pcm_head_bridge(&s,501600,124800,48000,2,0,0,1.2,start+1600,&heard));
    s=arm();
    assert(!sample(&s,start+1600,500000,48000,&heard));
    assert(!sample(&s,start+1601,500001,48048,&heard));
    return 0;
}
''')

    def test_candidate_cleared_on_publication_epoch_change_and_explicit_reset(self):
        sync=source('stream_sync.c')
        for marker in ('void stream_sync_anchor_reset(', 'static int _stream_sync_restart_locked('):
            body=extract(sync, marker)
            self.assertIn('s->pcm_head_bridge_samples = 0;', body)
            self.assertIn('s->pcm_head_bridge_estimated = 0;', body)
        publication=extract(sync, 'static int _stream_sync_anchor_publish(')
        self.assertIn('s->pcm_head_bridge_samples = 0;', publication)
        self.assertIn('!_stream_pcm_clock_ref_matches(s, pcm_timeline)', publication)

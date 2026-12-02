#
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
#

"""Check extracted renderer arithmetic against its frozen predecessor and lifecycle rules."""
import re
import unittest

from native_replay import ROOT, extract, run_c, slew_helpers, source, typedef


class SlewOffsetTest(unittest.TestCase):
    def test_steps_guards_deadbands_pause_and_seek(self):
        text = source('codec_sfdec2.c')
        functions = '\n'.join(extract(text, marker) for marker in (
            'static void speed_cadence_reset(',
            'static void pcm_drift_history_follow(',
            'static int pcm_drift_fast_eligible_l(',
            'static INT64 pcm_drift_late_drop_step_ns(',
            'static int mode1_phase_matches_audio_l(',
            'static void mode1_resume_observe_l(',
            'static int pcm_resume_matches_audio_l(',
            'static void sfdec2_reset_sync_state_on_seek_locked(',
            'static void sfdec2_android_sync_on_pause_locked('))
        guards = ''
        for name in ('mode2_new_slew_frame', 'pcm_startup_new_slew_frame'):
            start = text.index('int ' + name + ' =')
            guards += text[start:text.index(';', start) + 1] + '\n'
        step = extract(text, 'if (p->slew_active &&')
        remember = '\n'.join(extract(text, marker) for marker in (
            'if( p->mode2_dynamic_slew && mode2_new_slew_frame )',
            'if( (p->pcm_startup_slew || p->pcm_resume_calibration_active || p->mode1_resume_slew) && pcm_startup_new_slew_frame )'))
        start = text.index('const INT64 mode2_deadband_ns =')
        end = text.index('p->pending_seek_reanchor = 0;', start) + len('p->pending_seek_reanchor = 0;')
        settle = text[start:end]
        invalidate = extract(text, 'if (timeline_changed || allow_reanchor)')
        fields = set(re.findall(r'p->(\w+)', functions + guards + step + remember + settle + invalidate)) - {'locked'}
        private_source = text[text.index('typedef struct priv {'):text.index('} priv_t;')]
        declarations = []
        for name in sorted(fields):
            match = re.search(r'^\s*([\w \t*]+\b' + name + r')\s*;', private_source, re.M)
            if not match:
                raise AssertionError('Missing renderer field declaration: ' + name)
            declarations.append(match[1].strip() + ';')
        run_c(r'''
#define CONFIG_SFDEC
#include "global.h"
#include "stream.h"
#include "stream_dec_video.h"
#include "audio_interface.h"
#include "util.h"
#include "video_startup_watchdog.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#define DBGSI if (0)
#define serprintf printf
#define serprintf_record printf
static INT64 _get_monotonic_ns(void) { return 0; }
static int64_t now_ms=10000;
int64_t atime64(void) { return now_ms; }
static timeline_state_t timeline={.speed=1,.inv_speed=1};
timeline_state_t timeline_snapshot(void) { return timeline; }
static int mode, preserves=1;
static INT64 replay_lateness;
float audio_interface_get_audio_speed(void) { return timeline.speed; }
static int passthrough(STREAM *s) { (void)s; return mode; }
int audio_interface_pause_preserves_output(audio_ctx_t *ctx) { (void)ctx; return preserves; }
''' + typedef(text, 'speed_cadence_t') + '\n' + typedef(text, 'pcm_drift_t') + '\n' + typedef(text, 'pcm_drift_history_t') + r'''
typedef struct {
    struct { pthread_mutex_t mtx; } locked;
''' + '\n'.join(declarations) + '\n} priv_t;\n' + slew_helpers(text) + functions + r'''
static void advance(priv_t *p,STREAM *s,VIDEO_FRAME *f,int mode2_dynamic_active) {
''' + '''INT64 pcm_drift_step_ns = pcm_drift_fast_eligible_l(p,s,mode,f->epoch) ?
    pcm_drift_late_drop_step_ns(p->render_offset_ns,p->target_offset_ns,replay_lateness) : 1000000LL;
''' + guards + step + remember + r'''
}
''' + (ROOT / 'test/fixtures/slew_before_refactor.c').read_text() + r'''
static void invalidate_seek_policy(priv_t *p,int timeline_changed,int allow_reanchor) {
''' + invalidate + r'''
}
static void qualify_target(priv_t *p,int mode2_dynamic_active) {
''' + settle + r'''
}
static void arm(priv_t *p,int policy,INT64 delta) {
    p->render_offset_ns=1000000000LL; p->target_offset_ns=p->render_offset_ns+delta;
    p->slew_active=1; p->render_offset_from_audio=1;
    p->pcm_startup_slew=policy==1 || policy==2;
    p->pcm_resume_slew=policy==2;
    p->mode1_resume_slew=policy==3;
    p->mode2_dynamic_slew=policy==4 || policy==5;
    p->mode2_dynamic_fast_slew=policy==4;
    p->pcm_startup_slew_frame_time=p->mode2_slew_frame_time=INT_MIN;
}
int main(void) {
    assert(pcm_drift_late_drop_step_ns(0,1000000000,450000000)==16000000);
    AUDIO_PROPERTIES audio={.valid=1}; VIDEO_PROPERTIES video={.msPerFrame=40};
    STREAM_SINK_AUDIO as={.get_passthrough=passthrough};
    STREAM s={.audio=&audio,.video=&video,.audio_sink=&as,.audio_time=1000,.video_time=1000};
    pthread_mutex_init(&s.audio_lifecycle_mutex,NULL);
    // Compare the complete old and new step paths, including guards and cleanup.
    // Cover overlapping flags too: do not assume mode flags are exclusive.
    const INT64 deltas[]={0,1,199999,200000,300000,400001,999999,1000000,
        1500000,2000001,3999999,4000000,6000000,9999999,150000000};
    const int durations[]={-1,0,1,8,20,40,80};
    for(int flags=0;flags<128;flags++) for(int sign=-1;sign<=1;sign+=2)
    for(unsigned d=0;d<sizeof(deltas)/sizeof(*deltas);d++) {
        priv_t actual={0}, expected;
        arm(&actual,0,sign*deltas[d]);
        actual.pcm_startup_slew=!!(flags&1);
        actual.pcm_resume_slew=!!(flags&2);
        actual.mode1_resume_slew=!!(flags&4);
        actual.mode2_dynamic_slew=!!(flags&8);
        actual.mode2_dynamic_fast_slew=!!(flags&16);
        actual.pcm_resume_calibration_active=!!(flags&32);
        actual.pause_armed=!!(flags&64);
        actual.mode2_dynamic_settle_frames=3;
        memcpy(&expected,&actual,sizeof(actual));
        VIDEO_FRAME f={.time=10,.epoch=1};
        for(unsigned i=0;i<sizeof(durations)/sizeof(*durations);i++) {
            f.duration=durations[i]; f.time++; f.epoch+=i%2;
            s.paused=i%2;
            for(int retry=0;retry<2;retry++) {
                advance(&actual,&s,&f,i%2);
                advance_reference(&expected,&s,&f,i%2);
                assert(memcmp(&actual,&expected,sizeof(actual))==0);
            }
        }
    }
    s.paused=0;
    // Exact step/remainder outcomes in both directions for every bounded policy.
    for(int policy=1;policy<=5;policy++) for(int sign=-1;sign<=1;sign+=2) {
        priv_t p={0}; VIDEO_FRAME f={.time=10,.epoch=1,.duration=40};
        INT64 increment=policy==1?1000000:policy==4?5000000:policy==5?200000:4000000;
        INT64 initial=1000000000LL, delta=sign*(increment+increment/2);
        arm(&p,policy,delta);
        advance(&p,&s,&f,policy>=4);
        assert(p.render_offset_ns==initial+sign*increment && p.slew_active);
        // A retry cannot spend the half-step remainder on the same frame.
        advance(&p,&s,&f,policy>=4);
        assert(p.render_offset_ns==initial+sign*increment);
        f.time++; advance(&p,&s,&f,policy>=4);
        assert(p.render_offset_ns==initial+delta && !p.slew_active);
    }
    // Qualified 1x PCM seek: replay the Pixel's 122.345ms residual at
    // 24/30/60/120 fps in both directions. Keep the established cadence bound,
    // forbid retries spending another step, and finish in under 1.5 seconds.
    for(int sign=-1;sign<=1;sign+=2) {
        const int intervals[]={41,33,16,8};
        for(unsigned i=0;i<sizeof(intervals)/sizeof(*intervals);i++) {
            priv_t p={0}; VIDEO_FRAME f={.time=1,.epoch=12,.duration=intervals[i]};
            arm(&p,1,sign*122345168LL); p.pcm_seek_startup_slew=1;
            int frames=0;
            while(p.slew_active) {
                INT64 before=p.render_offset_ns, target=p.target_offset_ns;
                advance(&p,&s,&f,0);
                INT64 step=p.render_offset_ns-before;
                assert(sign*step>0 && llabs(step)<=4000000);
                assert(llabs(step)<=f.duration*100000LL);
                assert(llabs(target-p.render_offset_ns)<llabs(target-before));
                before=p.render_offset_ns;
                advance(&p,&s,&f,0); assert(before==p.render_offset_ns);
                f.time+=f.duration; assert(++frames*f.duration<1500);
            }
            assert(!p.pcm_seek_startup_slew && !p.pcm_startup_slew);
            assert(p.render_offset_ns==1000000000LL+sign*122345168LL);
        }
    }
    for(int timeline=0;timeline<2;timeline++) for(int reanchor=0;reanchor<2;reanchor++) {
        priv_t p={0}; arm(&p,1,122345168); p.pcm_seek_startup_slew=1;
        invalidate_seek_policy(&p,timeline,reanchor);
        assert(p.pcm_seek_startup_slew==!(timeline || reanchor));
    }
    // Qualified seek recovery is discarded on pause and seek, not inherited
    // by retained resume corrections or the next startup target.
    for(int pause=0;pause<2;pause++) {
        priv_t p={0}; pthread_mutex_init(&p.locked.mtx,NULL);
        STREAM_SINK_VIDEO vs={.name="sfdec2",.priv=&p};
        STREAM_DEC_VIDEO vd={.name="sfdec2",.priv=&p,.is_open=1};
        s.video_sink=&vs; s.video_dec=&vd; mode=0; s.audio_speed_diag_epoch=3;
        arm(&p,1,122345168); p.pcm_seek_startup_slew=1;
        p.at_clock_active=p.at_clock_handoff_pending=1;
        memset(&p.pcm_drift_history,1,sizeof(p.pcm_drift_history));
        if(pause) sfdec2_android_sync_on_pause_locked(&s,1);
        else {
            sfdec2_reset_sync_state_on_seek_locked(&s);
            assert(p.pcm_seek_startup_speed_epoch==3);
            assert(!p.at_clock_active);
        }
        pcm_drift_history_t empty={0};
        assert(!memcmp(&p.pcm_drift_history,&empty,sizeof(empty)));
        assert(!p.at_clock_handoff_pending);
        assert(!p.pcm_seek_startup_slew && !p.pcm_startup_slew && !p.slew_active);
        pthread_mutex_destroy(&p.locked.mtx);
    }
    // Preserve the source's unflagged fallback semantics, without assuming reachability.
    {
        priv_t p={0}; VIDEO_FRAME f={.duration=40}; arm(&p,0,300000);
        advance(&p,&s,&f,0); assert(p.render_offset_ns==1000300000 && !p.slew_active);
    }
    for(int policy=2;policy<=3;policy++) {
        priv_t p={0}; VIDEO_FRAME f={.time=1,.epoch=1,.duration=40};
        arm(&p,policy,100000000);
        const int durations[]={80,40,20,8,0,-1};
        const INT64 increments[]={4000000,4000000,2000000,800000,1000000,1000000};
        for(int i=0;i<6;i++) {
            INT64 before=p.render_offset_ns; f.duration=durations[i]; f.time++;
            advance(&p,&s,&f,0); assert(p.render_offset_ns-before==increments[i]);
        }
        // Identity includes time, epoch and handle, not just frame address.
        INT64 before=p.render_offset_ns; f.epoch++;
        advance(&p,&s,&f,0); assert(p.render_offset_ns-before==1000000);
        before=p.render_offset_ns; f.android_handle=&s;
        advance(&p,&s,&f,0); assert(p.render_offset_ns-before==1000000);
    }
    // Target deadbands are separate from remainder completion.
    {
        priv_t p={0}; arm(&p,1,8000000); qualify_target(&p,0);
        assert(!p.slew_active && p.target_offset_ns==p.render_offset_ns);
        arm(&p,1,8000001); qualify_target(&p,0); assert(p.slew_active);
        arm(&p,4,8000000); qualify_target(&p,1); assert(!p.slew_active);
        arm(&p,5,24000000); qualify_target(&p,1); assert(!p.slew_active);
        arm(&p,5,24000001); qualify_target(&p,1); assert(p.slew_active);
    }
    for(int policy=1;policy<=5;policy++) {
        priv_t p={0}; pthread_mutex_init(&p.locked.mtx,NULL);
        STREAM_SINK_VIDEO vs={.name="sfdec2",.priv=&p};
        STREAM_DEC_VIDEO vd={.name="sfdec2",.priv=&p,.is_open=1};
        s.video_sink=&vs; s.video_dec=&vd; s.seek_paused=0; s.seek_epoch=1;
        mode=policy==3?1:policy>=4?2:0;
        arm(&p,policy,150000000);
        p.video_timeline=p.pcm_resume_timeline=timeline;
        p.pcm_resume_epoch=s.seek_epoch;
        p.mode1_phase_valid=1; p.venc_ref_time=now_ms-10;
        p.last_mode2_dynamic_active=policy>=4;
        INT64 old_ref=p.venc_ref_time;
        s.paused=1; sfdec2_android_sync_on_pause_locked(&s,1);
        if(policy==1) assert(!p.pcm_startup_slew && !p.slew_active); // Cold start cancels.
        if(policy==2 || policy==3) {
            assert(!p.slew_active);
            VIDEO_FRAME f={.duration=40,.time=1}; advance(&p,&s,&f,0);
            assert(p.render_offset_ns==1000000000LL);
        }
        now_ms+=3000;
        sfdec2_android_sync_on_pause_locked(&s,0); s.paused=0;
        assert(p.target_offset_ns==4150000000LL);
        assert(p.venc_ref_time==old_ref+3000 && !p.pause_armed);
        if(policy==2 || policy==3) {
            // Retained resumes repay at most two frames at the pause boundary.
            assert(p.render_offset_ns==4080000000LL && p.slew_active);
            assert(p.target_offset_ns-p.render_offset_ns==70000000LL);
        } else assert(p.render_offset_ns==4000000000LL);
        if(policy>=4) assert(p.mode2_dynamic_fast_slew);
        s.seek_paused=1; p.pause_armed=1; p.pause_start_ms=now_ms-500;
        sfdec2_reset_sync_state_on_seek_locked(&s);
        assert(p.render_offset_ns==-1 && !p.slew_active && !p.pcm_resume_slew);
        assert(!p.pcm_startup_slew && !p.mode1_resume_slew && p.pending_seek_reanchor);
        assert(p.pause_start_ms==now_ms); // Pre-seek pause time is not reapplied.
        // Mode 1 retains a generation-owned relative phase, never its old target.
        assert(p.mode1_phase_valid==(policy==3));
        assert(p.mode1_seek_pending==(policy==3));
        assert(p.target_offset_ns==0 && !p.pcm_resume_calibration_active);
        pthread_mutex_destroy(&p.locked.mtx);
    }
    // Resume-boundary rules are intentionally different for PCM and Mode 1.
    for(int policy=2;policy<=3;policy++) for(int sign=-1;sign<=1;sign+=2)
    for(int speed=0;speed<(policy==2?3:1);speed++) for(int short_pause=0;short_pause<2;short_pause++) {
        priv_t p={0}; pthread_mutex_init(&p.locked.mtx,NULL);
        STREAM_SINK_VIDEO vs={.name="sfdec2",.priv=&p};
        STREAM_DEC_VIDEO vd={.name="sfdec2",.priv=&p,.is_open=1};
        s.video_sink=&vs; s.video_dec=&vd; s.seek_paused=0; s.audio_lifecycle_generation=0;
        mode=policy==3?1:0;
        const double speeds[]={1.0,1.6,0.5};
        timeline.speed=speeds[speed]; timeline.inv_speed=1.0/timeline.speed;
        arm(&p,policy,sign*150000000LL);
        p.video_timeline=p.pcm_resume_timeline=timeline;
        p.pcm_resume_epoch=s.seek_epoch; p.mode1_phase_valid=1;
        s.paused=1; sfdec2_android_sync_on_pause_locked(&s,1);
        assert(!p.slew_active);
        INT64 pause_ns=short_pause?5000000LL:3000000000LL;
        now_ms+=pause_ns/1000000;
        INT64 limit=policy==2?MIN(100000000LL,(INT64)(40*timeline.inv_speed*2000000.0)):80000000LL;
        INT64 correction=sign*limit;
        if(policy==2 && sign<0) correction=-MIN(limit,pause_ns);
        sfdec2_android_sync_on_pause_locked(&s,0); s.paused=0;
        assert(p.render_offset_ns==1000000000LL+pause_ns+correction);
        assert(p.target_offset_ns==1000000000LL+pause_ns+sign*150000000LL);
        assert(p.slew_active && !p.pause_armed);
        assert(p.pcm_startup_slew==(policy==2));
        assert(p.pcm_resume_slew==(policy==2));
        assert(p.mode1_resume_slew==(policy==3));
        pthread_mutex_destroy(&p.locked.mtx);
    }
    timeline.speed=timeline.inv_speed=1;
    // The recorded Shield baseline was +1.214ms while its steady full-queue
    // observation was -57.786ms. Two stable windows must qualify either sign.
    for(int sign=-1;sign<=1;sign+=2) {
        priv_t p={.render_offset_ns=1308402214083LL};
        mode1_resume_observe_l(&p,1000,1309401,250);
        mode1_resume_observe_l(&p,1256,1309657,250);
        assert(p.mode1_phase_ns==1214083LL);
        int offset=1308401+sign*59;
        mode1_resume_observe_l(&p,1314485-offset,1314485,250);
        mode1_resume_observe_l(&p,1314752-offset,1314752,250);
        assert(p.mode1_phase_ns==1214083LL); // one window cannot replace it
        mode1_resume_observe_l(&p,1314790-offset,1314790,250);
        mode1_resume_observe_l(&p,1315046-offset,1315046,250);
        assert(p.mode1_phase_ns==1214083LL-sign*59000000LL);
        assert(p.render_offset_ns==1308402214083LL && !p.slew_active);
    }
    // Preserve the renderer's running phase as initial IEC occupancy settles.
    {
        priv_t p={0}; pthread_mutex_init(&p.locked.mtx,NULL);
        STREAM_SINK_VIDEO vs={.name="sfdec2",.priv=&p};
        STREAM_DEC_VIDEO vd={.name="sfdec2",.priv=&p,.is_open=1};
        s.video_sink=&vs; s.video_dec=&vd; s.seek_paused=0;
        s.audio_lifecycle_generation=0; s.av_delay=0; mode=1;
        p.render_offset_ns=p.target_offset_ns=1000000000LL;
        p.render_offset_from_audio=1;
        mode1_resume_observe_l(&p,9000,10000,250);
        mode1_resume_observe_l(&p,9256,10256,250);
        assert(p.mode1_phase_valid && !p.mode1_phase_frozen && p.mode1_phase_ns==0);
        mode1_resume_observe_l(&p,9364,10300,250);
        mode1_resume_observe_l(&p,9620,10556,250);
        assert(p.mode1_phase_ns==0);
        mode1_resume_observe_l(&p,9664,10600,250);
        mode1_resume_observe_l(&p,9920,10856,250);
        assert(p.mode1_phase_ns==64000000LL);
        assert(p.render_offset_ns==1000000000LL && !p.slew_active);
        // A transient queue fluctuation or repeated publication cannot qualify.
        mode1_resume_observe_l(&p,9980,10900,250);
        mode1_resume_observe_l(&p,10236,11156,250);
        assert(p.mode1_phase_ns==64000000LL);
        mode1_resume_observe_l(&p,10264,11200,250);
        mode1_resume_observe_l(&p,10264,11800,250);
        assert(p.mode1_sample_wall_ms==11200 && p.mode1_phase_ns==64000000LL);
        // First pause freezes the refined baseline and drops its partial
        // startup window, rather than reusing it as resume evidence.
        now_ms=12000; s.paused=1;
        sfdec2_android_sync_on_pause_locked(&s,1);
        assert(p.mode1_phase_frozen && p.mode1_resume_pending && !p.mode1_sample_wall_ms);
        now_ms=12700; sfdec2_android_sync_on_pause_locked(&s,0); s.paused=0;
        assert(p.render_offset_ns==1700000000LL);
        mode1_resume_observe_l(&p,11120,12700,250);
        mode1_resume_observe_l(&p,11376,12956,250);
        assert(p.mode1_phase_ns==64000000LL && p.mode1_phase_frozen);
        assert(p.target_offset_ns==1644000000LL && p.mode1_resume_slew);
        // Settled playback cannot relearn the post-resume clock and accumulate
        // drift. A subsequent interrupted recovery retains its own window.
        mode1_resume_observe_l(&p,12000,13000,250);
        assert(p.mode1_phase_ns==64000000LL && !p.mode1_sample_wall_ms);
        p.render_offset_ns=p.target_offset_ns; p.mode1_resume_slew=p.slew_active=0;
        now_ms=14000; s.paused=1; sfdec2_android_sync_on_pause_locked(&s,1);
        now_ms=14700; sfdec2_android_sync_on_pause_locked(&s,0); s.paused=0;
        mode1_resume_observe_l(&p,12420,14700,250);
        now_ms=14800; s.paused=1; sfdec2_android_sync_on_pause_locked(&s,1);
        assert(p.mode1_sample_wall_ms==14700);
        now_ms=15300; sfdec2_android_sync_on_pause_locked(&s,0); s.paused=0;
        assert(p.mode1_sample_wall_ms==15200 && p.mode1_sample_crossed_pause);
        mode1_resume_observe_l(&p,12676,15456,250);
        assert(p.mode1_phase_ns==64000000LL && p.mode1_resume_pending);
        // Seek preserves the frozen relative phase, not a partial observation.
        s.seek_paused=1; sfdec2_reset_sync_state_on_seek_locked(&s);
        assert(p.mode1_phase_frozen && p.mode1_phase_ns==64000000LL);
        assert(p.mode1_seek_pending && !p.mode1_sample_wall_ms);
        s.audio_lifecycle_generation++; sfdec2_reset_sync_state_on_seek_locked(&s);
        assert(!p.mode1_phase_valid && !p.mode1_phase_frozen);
        pthread_mutex_destroy(&p.locked.mtx);
        // Seeking before the first pause must freeze an existing reference too.
        priv_t q={0}; pthread_mutex_init(&q.locked.mtx,NULL);
        vs.priv=vd.priv=&q; s.audio_lifecycle_generation=0;
        q.mode1_phase_valid=1; q.mode1_phase_ns=64000000LL;
        sfdec2_reset_sync_state_on_seek_locked(&s);
        assert(q.mode1_phase_frozen && q.mode1_seek_pending);
        assert(q.mode1_phase_ns==64000000LL);
        pthread_mutex_destroy(&q.locked.mtx);
        s.seek_paused=0;
    }
    // A PCM target cannot cross a new mapping, seek epoch, delay or output owner.
    for(int mismatch=0;mismatch<7;mismatch++) {
        priv_t p={0}; arm(&p,2,150000000);
        mode=0; s.seek_paused=0; s.audio_reconfiguring=0;
        s.audio_lifecycle_generation=0; s.av_delay=0;
        p.video_timeline=p.pcm_resume_timeline=timeline;
        p.pcm_resume_epoch=s.seek_epoch;
        assert(pcm_resume_matches_audio_l(&p,&s));
        switch(mismatch) {
        case 0: p.pcm_resume_epoch--; break;
        case 1: s.audio_reconfiguring=1; break;
        case 2: p.pcm_resume_timeline.speed=1.2; break;
        case 3: p.pcm_resume_timeline.rst_anchor++; break;
        case 4: p.pcm_resume_timeline.ts_anchor++; break;
        case 5: s.av_delay=20; break;
        case 6: s.audio_lifecycle_generation++; break;
        }
        assert(!pcm_resume_matches_audio_l(&p,&s));
    }
    s.av_delay=0; s.audio_reconfiguring=0;
    // A target cannot survive replacement of its audio output, even at the same speed.
    for(int policy=2;policy<=3;policy++) {
        priv_t p={0}; pthread_mutex_init(&p.locked.mtx,NULL);
        STREAM_SINK_VIDEO vs={.name="sfdec2",.priv=&p};
        STREAM_DEC_VIDEO vd={.name="sfdec2",.priv=&p,.is_open=1};
        s.video_sink=&vs; s.video_dec=&vd; s.seek_paused=0;
        mode=policy==3?1:0; s.audio_lifecycle_generation=2;
        arm(&p,policy,150000000);
        p.video_timeline=p.pcm_resume_timeline=timeline;
        p.pcm_resume_epoch=s.seek_epoch; p.mode1_phase_valid=1;
        p.mode1_phase_audio_generation=p.pcm_resume_audio_generation=1;
        sfdec2_android_sync_on_pause_locked(&s,1);
        assert(!p.slew_active && !p.pcm_resume_slew && !p.mode1_resume_slew);
        pthread_mutex_destroy(&p.locked.mtx);
    }
    pthread_mutex_destroy(&s.audio_lifecycle_mutex);

    // Owned positive drift only. Exercise the real step block and frame guard.
    s.paused=0; s.paused_internal=0; s.seek_paused=0; s.audio_start_pending=0;
    s.audio_resume_pending=0; s.audio_reconfiguring=0; s.put_time_mode=1;
    s.play_n_video_frames=0; s.av_delay=0; s.manual_audio_hold_pending_ms=0;
    s.manual_audio_delay_applied_ms=0; s.audio_time=1000; s.seek_epoch=9;
    s.audio_lifecycle_generation=7; mode=0; timeline=(timeline_state_t){.speed=1,.inv_speed=1};
    priv_t fast={0}; arm(&fast,1,480000000);
    fast.video_timeline=timeline;
    fast.pcm_drift_history=(pcm_drift_history_t){.healthy=1,.recovery_owned=1,
        .offset_ns=fast.render_offset_ns,.recovery_target_ns=fast.target_offset_ns,
        .epoch=9,.audio_generation=7};
    VIDEO_FRAME next={.time=1000,.epoch=9,.duration=42};
    assert(pcm_drift_fast_eligible_l(&fast,&s,0,9));
    assert(!pcm_drift_fast_eligible_l(&fast,&s,1,9));
    assert(!pcm_drift_fast_eligible_l(&fast,&s,2,9));
    assert(!pcm_drift_fast_eligible_l(&fast,&s,0,8));
#define EXCLUDE(obj,field,value) do { __typeof__((obj).field) old=(obj).field; \
    (obj).field=(value); assert(!pcm_drift_fast_eligible_l(&fast,&s,0,9)); (obj).field=old; } while(0)
    EXCLUDE(s,paused,1); EXCLUDE(s,paused_internal,1); EXCLUDE(s,seek_paused,1);
    EXCLUDE(s,audio_reconfiguring,1); EXCLUDE(s,audio_start_pending,1);
    EXCLUDE(s,audio_resume_pending,1); EXCLUDE(s,play_n_video_frames,1);
    EXCLUDE(s,av_delay,50); EXCLUDE(s,manual_audio_hold_pending_ms,20);
    EXCLUDE(s,manual_audio_delay_applied_ms,20); EXCLUDE(s,audio_lifecycle_generation,8);
    EXCLUDE(s,seek_epoch,10);
    EXCLUDE(s,atempo_commit_count,2);
    EXCLUDE(fast,pcm_resume_slew,1); EXCLUDE(fast,pcm_seek_startup_slew,1);
    EXCLUDE(fast,mode1_resume_slew,1); EXCLUDE(fast,mode2_dynamic_slew,1);
    EXCLUDE(fast,pause_armed,1); EXCLUDE(fast,pcm_resume_pending,1);
    EXCLUDE(fast,pcm_resume_calibration_active,1); EXCLUDE(fast,pending_reanchor,1);
    EXCLUDE(fast,pending_seek_reanchor,1); EXCLUDE(fast,at_clock_handoff_pending,1);
    EXCLUDE(fast,render_offset_ns,fast.render_offset_ns+1);
    EXCLUDE(fast,target_offset_ns,fast.target_offset_ns+1);
    EXCLUDE(fast.pcm_drift_history,recovery_owned,0);
    EXCLUDE(fast.pcm_drift_history,healthy,0);
    EXCLUDE(fast.speed_cadence,correction_ns,1);
    EXCLUDE(fast.speed_cadence,calibration_offset_ns,1);
    EXCLUDE(fast.video_timeline,speed,1.2); EXCLUDE(timeline,speed,1.2);
    EXCLUDE(timeline,ts_anchor,1);
#undef EXCLUDE
    const INT64 initial=fast.render_offset_ns;
    for(int i=0;i<16;i++) {
        replay_lateness=450000000-(fast.render_offset_ns-initial);
        INT64 before=fast.render_offset_ns;
        advance(&fast,&s,&next,0);
        assert(fast.render_offset_ns-before<=16000000);
        assert(fast.pcm_drift_history.offset_ns==fast.render_offset_ns);
        INT64 once=fast.render_offset_ns;
        advance(&fast,&s,&next,0); assert(fast.render_offset_ns==once);
        next.time+=42;
    }
    // Last accelerated step crosses the cutoff by only 1ms (199ms late).
    assert(450000000-(fast.render_offset_ns-initial)==199000000);
    replay_lateness=199000000;
    INT64 before=fast.render_offset_ns;
    advance(&fast,&s,&next,0); assert(fast.render_offset_ns-before==1000000);
    next.time+=42;
    while(fast.slew_active) { advance(&fast,&s,&next,0); next.time+=42; }
    assert(fast.render_offset_ns==fast.target_offset_ns);
    assert(!fast.pcm_drift_history.recovery_owned);
    assert(pcm_drift_late_drop_step_ns(0,500000,450000000)==500000);
    assert(pcm_drift_late_drop_step_ns(0,-500000000,450000000)==1000000);
    assert(pcm_drift_late_drop_step_ns(0,500000000,200000000)==1000000);

    // Cold start owns a qualified pair, never a fabricated healthy witness.
    s.seek_epoch=1; s.audio_speed_diag_epoch=0; s.atempo_commit_count=0;
    fast=(priv_t){0}; arm(&fast,1,452000000);
    fast.video_timeline=timeline;
    fast.pcm_startup_fast_owned=1;
    fast.pcm_startup_fast_epoch=1;
    fast.pcm_startup_fast_audio_generation=s.audio_lifecycle_generation;
    fast.pcm_startup_fast_offset_ns=fast.render_offset_ns;
    fast.pcm_startup_fast_target_ns=fast.target_offset_ns;
    const priv_t startup=fast;
    assert(pcm_drift_fast_eligible_l(&fast,&s,0,1));
    assert(!fast.pcm_drift_history.healthy);
#define EXCLUDE_START(obj,field,value) do { fast=startup; \
    __typeof__((obj).field) old=(obj).field; (obj).field=(value); \
    assert(!pcm_drift_fast_eligible_l(&fast,&s,0,1)); \
    assert(!fast.pcm_startup_fast_owned); (obj).field=old; \
    assert(!pcm_drift_fast_eligible_l(&fast,&s,0,1)); } while(0)
    EXCLUDE_START(s,paused,1); EXCLUDE_START(s,paused_internal,1);
    EXCLUDE_START(s,seek_paused,1); EXCLUDE_START(s,audio_reconfiguring,1);
    EXCLUDE_START(s,audio_start_pending,1); EXCLUDE_START(s,audio_resume_pending,1);
    EXCLUDE_START(s,play_n_video_frames,1); EXCLUDE_START(s,atempo_commit_count,1);
    EXCLUDE_START(s,av_delay,50); EXCLUDE_START(s,seek_epoch,2);
    EXCLUDE_START(s,audio_speed_diag_epoch,1); EXCLUDE_START(s,audio_lifecycle_generation,8);
    EXCLUDE_START(fast,render_generation,1); EXCLUDE_START(fast,render_offset_ns,0);
    EXCLUDE_START(fast,target_offset_ns,0); EXCLUDE_START(fast,pcm_resume_slew,1);
    EXCLUDE_START(fast,pcm_seek_startup_slew,1); EXCLUDE_START(fast,pending_reanchor,1);
    EXCLUDE_START(fast,slew_active,0); EXCLUDE_START(fast,pcm_startup_slew,0);
    EXCLUDE_START(fast,pause_armed,1); EXCLUDE_START(fast,pcm_resume_calibration_active,1);
    EXCLUDE_START(fast.speed_cadence,correction_ns,1);
    EXCLUDE_START(timeline,speed,1.2); EXCLUDE_START(timeline,ts_anchor,1);
#undef EXCLUDE_START
    for(int m=1;m<=3;m++) { fast=startup;
        assert(!pcm_drift_fast_eligible_l(&fast,&s,m,1));
        assert(!fast.pcm_startup_fast_owned);
    }
    fast=startup; next=(VIDEO_FRAME){.time=1000,.epoch=1,.duration=42};
    const INT64 startup_offset=fast.render_offset_ns;
    int frames=0;
    // Logged 452ms target: regain renderability within 16 distinct 24fps frames.
    while(452000000-(fast.render_offset_ns-startup_offset)>200000000) {
        replay_lateness=452000000-(fast.render_offset_ns-startup_offset);
        INT64 previous=fast.render_offset_ns;
        advance(&fast,&s,&next,0);
        assert(fast.render_offset_ns-previous<=16000000);
        assert(fast.pcm_startup_fast_offset_ns==fast.render_offset_ns);
        assert(!fast.pcm_drift_history.healthy && !fast.pcm_drift_history.recovery_owned);
        INT64 once=fast.render_offset_ns;
        advance(&fast,&s,&next,0); assert(fast.render_offset_ns==once);
        next.time+=42; assert(++frames<=16);
    }
    assert(452000000-(fast.render_offset_ns-startup_offset)==199000000);
    // Visible frames keep the ordinary 1ms correction all the way to target.
    replay_lateness=199000000;
    while(fast.slew_active) {
        INT64 previous=fast.render_offset_ns;
        advance(&fast,&s,&next,0);
        assert(fast.render_offset_ns-previous<=1000000);
        next.time+=42;
    }
    assert(!fast.pcm_startup_fast_owned && fast.render_offset_ns==fast.target_offset_ns);
    // Explicit pause and seek clear permission even if no frame is rendered.
    STREAM_SINK_VIDEO startup_sink={.name="sfdec2",.priv=&fast};
    STREAM_DEC_VIDEO startup_decoder={.name="sfdec2",.priv=&fast,.is_open=1};
    s.video_sink=&startup_sink; s.video_dec=&startup_decoder;
    fast=startup; pthread_mutex_init(&fast.locked.mtx,NULL);
    pthread_mutex_init(&s.audio_lifecycle_mutex,NULL);
    sfdec2_android_sync_on_pause_locked(&s,1);
    assert(!fast.pcm_startup_fast_owned && fast.pcm_startup_fast_blocked);
    pthread_mutex_destroy(&fast.locked.mtx);
    fast=startup; pthread_mutex_init(&fast.locked.mtx,NULL);
    sfdec2_reset_sync_state_on_seek_locked(&s);
    assert(!fast.pcm_startup_fast_owned);
    pthread_mutex_destroy(&fast.locked.mtx);
    pthread_mutex_destroy(&s.audio_lifecycle_mutex);
    return 0;
}
''')


if __name__ == '__main__':
    unittest.main()

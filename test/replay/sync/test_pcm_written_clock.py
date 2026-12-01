# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay plain-PCM presentation mapping with batched writes and lifecycle changes."""
import re
import unittest
from native_replay import source, extract, run_c, ROOT


def replay():
    sync = source('stream_sync.c')
    helpers = ''.join(extract(sync, marker) for marker in (
        'static int _stream_pcm_written_clock_eligible(',
        'void stream_sync_pcm_written(',
        'static int _stream_pcm_written_heard('))
    header = (ROOT / 'Include/stream.h').read_text()
    names = set(re.findall(r's->(\w+)', helpers)) - {'audio_ctx'}
    fields = '\n'.join(re.search(
        rf'^\s*(?:unsigned int|\w+)\s+{name}\s*;', header, re.M)[0]
        for name in sorted(names))
    return r'''
#include <assert.h>
#include <stdint.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define MAX(a,b) ((a)>(b)?(a):(b))
#define DBG if(0)
#define serprintf(...) ((void)0)
#define AT_PRESENTED_FRAMES_SRC_TIMESTAMP 1
typedef uint64_t UINT64;
typedef struct STREAM { void *audio_ctx;
''' + fields + r'''
} STREAM;
static pthread_mutex_t pcm_clock_mutex = PTHREAD_MUTEX_INITIALIZER;
static int enabled, epoch_active, query_ok=1, written_ok=1, source_id=1, age, rate=48000;
static float speed=1;
static UINT64 written=54144, presented=48000;
static void (*during_query)(void);
static int audio_interface_is_audio_speed_enabled(void) { return enabled; }
static float audio_interface_get_audio_speed(void) { return speed; }
static int stream_audiotrack_epoch_active(STREAM *s) { (void)s; return epoch_active; }
static int audio_interface_get_written_frames(void *ctx, UINT64 *f, int *r) {
    assert(ctx); *f=written; *r=rate; return written_ok;
}
static int audio_interface_get_presented_frames(void *ctx, UINT64 *f, int *r,
    int *src, int *a, int fresh) {
    assert(ctx && fresh==0);
    // No PCM mutex may be held across the AudioTrack query.
    assert(!pthread_mutex_trylock(&pcm_clock_mutex));
    pthread_mutex_unlock(&pcm_clock_mutex);
    *f=presented; *r=rate; *src=source_id; *a=age;
    if(during_query) during_query();
    return query_ok;
}
''' + helpers + r'''
static STREAM seed(void) {
    enabled=epoch_active=age=0; speed=1; source_id=1; query_ok=written_ok=1;
    rate=48000; written=54144; presented=48000; during_query=0;
    STREAM s={.audio_ctx=(void *)1, .audio_time=2128, .put_time_mode=1,
        .video_speed_num=1, .video_speed_den=1, .seek_epoch=1};
    stream_sync_pcm_written(&s);
    return s;
}
static int read_clock(STREAM *s,int fallback) {
    return _stream_pcm_written_heard(s,fallback,1,0);
}
'''


class PcmWrittenClockTest(unittest.TestCase):
    def test_batched_writes_are_smooth_and_bounded_by_accepted_audio(self):
        run_c(replay() + r'''
int main(void) {
    STREAM s=seed();
    // Four 32ms writes accepted per 128ms HAL batch. The old clock stays
    // at 2000 between batches; presentation advances independently.
    for(int ms=0; ms<128; ms+=10) {
        presented=48000+ms*48;
        assert(read_clock(&s,2000)==2000+ms);
    }
    presented=60000; // API can see a write before the stream commits it.
    assert(read_clock(&s,2000)==2128);
    assert(read_clock(&s,2000)==2128); // never invent unaccepted media
    s.audio_time=2256; written+=6144; presented=54144;
    stream_sync_pcm_written(&s);
    assert(read_clock(&s,2128)==2128);
    presented+=480;
    assert(read_clock(&s,2128)==2138);
    return 0;
}
''')

    def test_stalled_expired_or_mixer_samples_do_not_invent_progress(self):
        run_c(replay() + r'''
int main(void) {
    STREAM s=seed(); int src=0;
    assert(_stream_pcm_written_heard(&s,1900,1,&src)==2000 && src==1);
    for(int i=0;i<10;i++) assert(read_clock(&s,1900)==2000);
    // A cached DAC sample can bridge polling, but cannot qualify startup.
    age=101; presented+=480; src=0;
    assert(_stream_pcm_written_heard(&s,1900,1,&src)==2010 && src==0);
    age=2500; presented+=4800;
    assert(read_clock(&s,1900)==2010);
    age=0; source_id=2; // mixer frontier is not the DAC frontier
    assert(read_clock(&s,1900)==2010);
    source_id=1; query_ok=0;
    assert(read_clock(&s,1900)==2010);
    query_ok=1;
    assert(_stream_pcm_written_heard(&s,1900,0,0)==2010);
    // Resume evidence behind the last returned clock: hold, no backwards jump.
    presented=48000; src=0;
    assert(_stream_pcm_written_heard(&s,1900,1,&src)==2010 && src==0);
    presented=48960;
    assert(read_clock(&s,1900)==2020);
    // Without timestamp support, retain the established legacy fallback.
    s=seed(); source_id=2;
    assert(read_clock(&s,1900)==1900 && !s.pcm_presented_valid);
    return 0;
}
''')

    def test_pause_seek_speed_output_and_counter_resets(self):
        run_c(replay() + r'''
int main(void) {
    for(int kind=0;kind<13;kind++) {
        STREAM s=seed(); assert(read_clock(&s,1900)==2000);
        switch(kind) {
        case 0: s.paused=1; break;
        case 1: s.paused_internal=1; break;
        case 2: s.seek_paused=1; break;
        case 3: s.audio_start_pending=1; break;
        case 4: s.audio_resume_pending=1; break;
        case 5: s.audio_reconfiguring=1; break;
        case 6: s.seek_epoch++; break;
        case 7: s.audio_lifecycle_generation++; break;
        case 8: s.audio_speed_diag_epoch++; break;
        case 9: enabled=1; break;
        case 10: speed=1.6f; break;
        case 11: s.video_speed_num=2; break;
        case 12: epoch_active=1; break;
        }
        assert(read_clock(&s,100)==100 && !s.pcm_written_valid && !s.pcm_presented_valid);
    }
    STREAM s=seed(); assert(read_clock(&s,1900)==2000);
    written=1536; presented=100; s.audio_time=132;
    stream_sync_pcm_written(&s);
    assert(!s.pcm_presented_valid && read_clock(&s,100)==103);
    written_ok=0; stream_sync_pcm_written(&s);
    assert(!s.pcm_written_valid && !s.pcm_presented_valid);
    stream_sync_pcm_written(0);
    return 0;
}
''')

    def test_query_cannot_publish_across_a_write_or_reset(self):
        run_c(replay() + r'''
static STREAM *active;
static void commit(void) {
    written+=1536; active->audio_time+=32; stream_sync_pcm_written(active);
}
static void reset(void) {
    active->seek_epoch++; active->audio_time=132; written=1536;
    stream_sync_pcm_written(active);
}
int main(void) {
    STREAM s=seed(); active=&s; assert(read_clock(&s,1900)==2000);
    during_query=commit; presented+=480;
    assert(read_clock(&s,1900)==2000); // discard query crossing publication
    during_query=reset;
    assert(read_clock(&s,100)==100 && !s.pcm_presented_valid);
    return 0;
}
''')

    def test_integration_stays_out_of_compressed_and_speed_paths(self):
        audio=source('stream_audio.c')
        sync=source('stream_sync.c')
        self.assertIn('if( !passthrough_active && !ac3_recoding )\n\t\t\t\t\t\tstream_sync_pcm_written(s);', audio)
        self.assertIn('if( !passthrough_mode && !is_mode2_sync && !audio_interface_is_audio_speed_enabled() )\n\t\theard_ts = _stream_pcm_written_heard', sync)
        for marker in ('void stream_sync_anchor_reset(', 'static int _stream_sync_restart_locked('):
            body=extract(sync,marker)
            self.assertIn('s->pcm_written_valid = 0;', body)
            self.assertIn('s->pcm_presented_valid = 0;', body)
            self.assertIn('s->pcm_written_version++;', body)
        self.assertIn('(_stream_pcm_written_clock_eligible(s) && delay_status.has_dynamic_evidence)', sync)


if __name__ == '__main__':
    unittest.main()

"""Replay queued preview intent and immediate submission without moving clocks."""
import unittest
from native_replay import source, block, run_c

class SeekPreviewTest(unittest.TestCase):
    def test_preview_survives_queue_delay_and_recycled_frames(self):
        code = source('codec_sfdec2.c')
        put = block(code, 'static int videosink_put(')
        preview = block(code, 'if (f->android_seek_preview)')
        stale = block(code, 'if( s && f->epoch != s->seek_epoch )')
        obsolete = block(code, 'if (passthrough == 2 && !libavos_get_ac3_recoding_enabled()')
        run_c(r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef int64_t INT64;
#define DBGSI if(0)
#define DBGSI2 if(0)
#define CLOG(...) ((void)0)
#define serprintf(...) ((void)0)
#define serprintf_record(...) ((void)0)
#define pthread_mutex_lock(x) ((void)(x))
#define pthread_mutex_unlock(x) ((void)(x))
#define pthread_cond_broadcast(x) ((void)(x))
typedef struct {int seek_paused, play_n_video_frames, seek_epoch, seek_video_drop, seek_video_target_ts;} STREAM;
typedef struct {int android_seek_preview, epoch, time;} VIDEO_FRAME;
typedef struct {
 struct {int mtx,cond; VIDEO_FRAME *venc_q;} locked;
 int hold_audio_active,hold_audio_until_ms,hold_audio_start_ms,hold_audio_applied_ms;
 INT64 render_offset_ns,target_offset_ns,presentation_end_ns;
 int pending_seek_reanchor, cadence_seq;
} priv_t;
typedef struct {int is_open; void *priv,*ctx;} STREAM_SINK_VIDEO;
static void frame_q_put(VIDEO_FRAME **q, VIDEO_FRAME *f) {*q=f;}
static VIDEO_FRAME *frame_q_get(VIDEO_FRAME **q) {VIDEO_FRAME *f=*q; *q=0; return f;}
static int _get_time_l(priv_t *p) {(void)p;return 0;}
static int recoding;
static int libavos_get_ac3_recoding_enabled(void) {return recoding;}
"""+put+r"""
static int take(priv_t *p, STREAM *s, int passthrough) {
 VIDEO_FRAME *f=p->locked.venc_q;
 int consumed=0,stale_epoch_drop=0,render_preview=0;
 do {
"""+stale+obsolete+preview+r"""
 } while(0);
 assert(consumed || !render_preview);
 return stale_epoch_drop ? -1 : render_preview;
}
int main(void) {
 for(int mode=0;mode<=2;mode++) {
  STREAM s={.seek_epoch=2,.play_n_video_frames=1};
  priv_t p={.render_offset_ns=123,.target_offset_ns=456,.pending_seek_reanchor=1,.cadence_seq=7,.presentation_end_ns=999};
  STREAM_SINK_VIDEO sink={1,&p,&s};
  VIDEO_FRAME f={.epoch=2,.time=1000};
  videosink_put(&sink,&f);
  assert(f.android_seek_preview);
  s.play_n_video_frames=0; // Engine finishes before asynchronous consumption.
  priv_t before=p;
  assert(take(&p,&s,mode)==1 && !p.locked.venc_q);
  assert(p.render_offset_ns==before.render_offset_ns && p.target_offset_ns==before.target_offset_ns);
  assert(p.pending_seek_reanchor && p.cadence_seq==7 && p.presentation_end_ns==999);
  videosink_put(&sink,&f); // Recycled frame resumes ordinary timed playback.
  assert(!f.android_seek_preview && take(&p,&s,mode)==0);
  s.seek_paused=1;
  videosink_put(&sink,&f);
  assert(f.android_seek_preview);
  s.seek_epoch++;
  assert(take(&p,&s,mode)==-1); // Stale preview must never render.
 }
 STREAM s={.seek_epoch=2,.seek_paused=1,.seek_video_drop=1,.seek_video_target_ts=2000};
 priv_t p={0}; STREAM_SINK_VIDEO sink={1,&p,&s}; VIDEO_FRAME f={.epoch=2,.time=1000};
 videosink_put(&sink,&f); s.seek_paused=0;
 assert(take(&p,&s,2)==-1); // Mode 2 resumed obsolete-target guard survives.
 return 0;
}
""")

    def test_preview_deadline_bypasses_lateness_without_cadence_commit(self):
        code=source('codec_sfdec2.c')
        start=code.index('if (render_preview)\n')
        end=code.index('const INT64 k_late_drop_threshold_ns',start)
        release=code[start:end]
        run_c(r"""
#include <stdint.h>
#include <assert.h>
typedef int64_t INT64;
int main(void) {
 for(int preview=0;preview<=1;preview++) {
  int render_preview=preview;
  INT64 now_ns=1000000000LL, render_ts_ns=now_ns-500000000LL;
"""+release+r"""
  assert(lateness_ns==(preview?0:500000000LL));
  assert(render_ts_ns>0);
 }
 return 0;
}
""")
        thread=block(code,'static void *videosink_thread(')
        self.assertLess(thread.index('if( s && f->epoch != s->seek_epoch )'),thread.index('if (f->android_seek_preview)'))
        self.assertLess(thread.index('if (f->android_seek_preview)'),thread.index('int seek_startup ='))
        bookkeeping=block(thread,'if (presented && !render_preview)')
        self.assertIn('speed_cadence_commit(',bookkeeping)
        self.assertIn('p->presentation_end_ns =',bookkeeping)

if __name__=='__main__':
    unittest.main()

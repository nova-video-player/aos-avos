/*
 * Copyright 2017 Archos SA
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "global.h"
#include "types.h"
#include "debug.h"
#include "util.h"
#include <string.h>
#include "codec_utils.h"
#include "stream.h"
#include "stream_sync.h"
#include "stream_alloc.h"
#include "audio_interface.h"
#include "astdlib.h"
#include "athread.h"
#include "rc_clocks.h"
#include "h264.h"
#include "wmv.h"
#include "device_config.h"
#include "xdm_utils.h"
#include "pts_reorder.h"
#include "sfdec.h"
#include "android_window.h"
#include "android_codec.h"
#include "video_pts_recovery.h"
#include "video_startup_watchdog.h"
#include "video_dovi.h"
#include "video_dovi_rpu.h"
#include "video_dovi_reshape.h"

#include <time.h>
#include <limits.h>
#include <libavcodec/codec_id.h>
#ifdef CONFIG_ANDROID
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#ifdef CONFIG_STREAM

#ifdef CONFIG_ANDROID
extern int libavos_get_ac3_recoding_enabled(void);
#else
static inline int libavos_get_ac3_recoding_enabled(void) { return 0; }
#endif

#define DBGS	DBG_IF(0||Debug[DBG_STREAM])
#define DBGCV   DBG_IF(0||Debug[DBG_CV])
#define DBGCV2  DBG_IF(0||Debug[DBG_CV] > 1)
#define DBGCV3  DBG_IF(0||Debug[DBG_CV] > 2)
#define DBGSI   DBG_IF(0||Debug[DBG_SINK])
#define DBGSI2  DBG_IF(0||Debug[DBG_SINK] > 1)

#define MAXW VIDEO_MAX_WIDTH
#define MAXH VIDEO_MAX_HEIGHT

#define SFDEC_MAX_FRAMES 16

#define NSEC_PER_SEC 1000000000L
#define NSEC_PER_MSEC 1000000L

#define CLOG(fmt, ...) serprintf("%s: " fmt "\n", __FUNCTION__, ##__VA_ARGS__)

static int sfdec_max_frames = 2;
static int sfdec_force_hw   = -1;
static int sfdec_force_blit = 0;
static int sfdec_no_drop    = 0;
static int sfdec_threshold  = 200;
DECLARE_DEBUG_PARAM ("sfmf", sfdec_max_frames );
DECLARE_DEBUG_PARAM ("sfhw", sfdec_force_hw );
DECLARE_DEBUG_TOGGLE("sffb", sfdec_force_blit );
DECLARE_DEBUG_TOGGLE("sfnd", sfdec_no_drop );
DECLARE_DEBUG_PARAM ("sfth", sfdec_threshold );

// Helper: detect whether audio passthrough (IEC/encoded) is active
static inline int _is_passthrough(STREAM *s) {
	if (s && s->audio_sink && s->audio_sink->get_passthrough) {
		return s->audio_sink->get_passthrough(s);
	}
	return 0;
}

enum {
	THREAD_STATE_READING	= 0x01,
	THREAD_STATE_RENDERING	= 0x02,
	THREAD_STATE_FLUSHING	= 0x04,
	THREAD_STATE_WRITING	= 0x08,
};

enum {
	SEEK_STATE_NONE = 0,
	SEEK_STATE_INPUT_SENDING,
	SEEK_STATE_INPUT_SENT,
	SEEK_STATE_OUTPUT_SENDING,
	SEEK_STATE_OUTPUT_SENT,
};

// Renderer-local speed-boundary compensation. Audio's committed map remains
// authoritative; only a short-lived presentation correction is carried here.
typedef struct {
	unsigned int generation;
	int enabled;
	int valid;
	int epoch;
	int media_time;
	timeline_state_t timeline;
	INT64 deadline_ns;
	INT64 correction_ns;
	int short_lookahead;
	int calibration_valid;
	int calibration_us;
	int calibration_av_delay;
	unsigned int calibration_audio_generation;
	INT64 calibration_offset_ns;
	INT64 submitted_calibration_offset_ns;
} speed_cadence_t;

static void speed_cadence_reset(speed_cadence_t *c)
{
	c->generation++;
	c->enabled = 0;
	c->valid = 0;
	c->correction_ns = 0;
	c->short_lookahead = 0;
	c->calibration_valid = 0;
	c->calibration_offset_ns = 0;
	c->submitted_calibration_offset_ns = 0;
}

static INT64 speed_cadence_lookahead_ns(const speed_cadence_t *c, double speed)
{
	// Keep most future frames remappable in our queue during speed playback.
	// A 200ms compositor lead amplifies every ramp-down mapping change, before
	// the previous phase correction can drain. Keep the short lead at the final
	// ratio too, including 1.2x or 1x, until a lifecycle reset.
	return c->short_lookahead || fabs(speed - 1.0) > 0.001 ? 50000000LL : 200000000LL;
}

static INT64 speed_cadence_calibration(speed_cadence_t *c, int latency_us,
	unsigned int audio_generation, int av_delay)
{
	if (latency_us < 0) {
		c->calibration_valid = 0;
		return 0;
	}
	INT64 delta = 0;
	if (c->enabled && c->short_lookahead && c->valid && c->calibration_valid &&
		c->calibration_audio_generation == audio_generation &&
		c->calibration_av_delay == av_delay) {
		delta = ((INT64)latency_us - c->calibration_us) * 1000LL;
		if (delta >= -8000000LL && delta <= 8000000LL)
			return 0; // Accumulate small changes without chasing sample noise.
		if (delta < -350000000LL || delta > 350000000LL)
			delta = 0; // A source discontinuity is not a latency correction.
	}
	c->calibration_valid = 1;
	c->calibration_us = latency_us;
	c->calibration_audio_generation = audio_generation;
	c->calibration_av_delay = av_delay;
	c->calibration_offset_ns += delta;
	return delta;
}

// Pure preview: a lookahead wait must not spend the correction again. Commit
// the result only after a successful submission, using the captured generation.
static INT64 speed_cadence_time(const speed_cadence_t *c, timeline_state_t timeline,
	int epoch, int media_time, int media_valid, INT64 nominal_interval_ns,
	INT64 raw_ns, INT64 *correction_ns)
{
	*correction_ns = 0;
	if (!c->enabled || !c->valid || !media_valid || epoch != c->epoch ||
		media_time <= c->media_time || nominal_interval_ns <= 0 || timeline.speed <= 0)
		return raw_ns;

	// A calibration update moves the raw audio schedule. Carry the opposite
	// correction until the bounded per-frame recovery below repays it. Snapshot
	// the applied offset at submission so an update during release is not lost.
	INT64 correction = c->correction_ns -
		(c->calibration_offset_ns - c->submitted_calibration_offset_ns);
	if (timeline.speed != c->timeline.speed || timeline.rst_anchor != c->timeline.rst_anchor ||
		timeline.ts_anchor != c->timeline.ts_anchor) {
		// Start the new map from the last frame actually submitted, not from
		// the current heard sample (video may already be queued 200ms ahead).
		// Keep real source gaps; do not manufacture one frame for every packet.
		INT64 delta_ns = (INT64)llround(((double)media_time - c->media_time) *
			timeline.inv_speed * 1000000.0);
		correction = c->deadline_ns + delta_ns - raw_ns;
	}
	// Rapid commits can add another correction before the previous one has
	// drained. At 24fps, 1ms/frame lets ramp-down build seconds of recovery.
	// Repay up to 4ms, still bounded to 10% of one frame (also for source gaps),
	// matching PCM resume recovery without snapping the remaining correction.
	INT64 step = MIN(4000000LL, nominal_interval_ns / 10);
	correction -= MAX(-step, MIN(step, correction));
	*correction_ns = correction;
	return raw_ns + correction;
}

static void speed_cadence_commit(speed_cadence_t *c, unsigned int generation,
	timeline_state_t timeline, int epoch, int media_time, int media_valid,
	INT64 deadline_ns, INT64 correction_ns, INT64 calibration_offset_ns)
{
	// A seek/pause/flush may have invalidated the state during buffer release.
	// A speed commit alone does not invalidate the last submitted frame.
	if (generation != c->generation)
		return;
	c->valid = media_valid;
	c->epoch = epoch;
	c->media_time = media_time;
	c->timeline = timeline;
	c->deadline_ns = deadline_ns;
	c->correction_ns = correction_ns;
	c->submitted_calibration_offset_ns = calibration_offset_ns;
}

// Keep the existing 100ms handoff tolerance, but allow a larger qualified
// correction if the 5ms/frame recovery can repay it within about three seconds
// for direct passthrough (two seconds for AC3 recoding). ARC qualification can
// leave a 236ms residual at 24fps, just beyond the old two-second budget; a hard
// reanchor would turn that small budget overrun into a quarter-second long frame.
// Include the added frame time for a positive correction. Missing cadence keeps
// the old limit; the 350ms cap still rejects a badly wrong provisional anchor.
static INT64 mode2_clock_entry_limit_ns(int frame_ms, int direct_passthrough)
{
	if (frame_ms <= 0)
		return 100000000LL;
	INT64 frames = (direct_passthrough ? 3000LL : 2000LL) / ((INT64)frame_ms + 5);
	return MAX(100000000LL, MIN(350000000LL, frames * 5000000LL));
}

// A sub-hard clock step is only actionable if the wall-anchor mismatch persists.
typedef struct {
	INT64 start_ns;
	INT64 last_ns;
	INT64 target_ns;
	int start_time;
	int last_time;
	int samples;
} pcm_drift_t;

// Evidence for accumulated PCM lag belongs to one unchanged output/anchor.
typedef struct {
	pcm_drift_t window;
	INT64 last_ns;
	INT64 offset_ns;
	int last_time;
	int epoch;
	unsigned int audio_generation;
	int healthy;
	int sampling_healthy;
	int phase_rejected;
	int recovery_owned;
	int fractional_slew;
	INT64 recovery_target_ns;
} pcm_drift_history_t;

typedef struct priv {
	sfdec_t *sfdec;
	void *surface_handle;
	// GPU Dolby Vision reshaping granted by sfdec: RPU of each access unit is
	// parsed here (libdovi lives in libavos) and passed with its timestamp.
	int dovi_reshape;
	int dovi_nal_unit_size;
	int dovi_rpu_errors;
	// RPU history in decode order (RPUs may reuse earlier mappings). A flush
	// bumps dovi_flush_gen; the input path resets the state when it changed.
	VIDEO_DOVI_RESHAPE_STATE *dovi_state;
	int dovi_flush_gen, dovi_state_gen;

	pthread_t dec_thread;
	int dec_thread_started;
	pthread_t sink_thread;
	int sink_thread_started;

	VIDEO_FRAME *frames[SFDEC_MAX_FRAMES];
	int num_frames;
	int reorder_pts;
	int pts_reorder_depth;
	int repair_decode_order_pts;
	int pts_is_dts;
	int pts_input_monotonic;
	int pts_input_seen;
	int pts_input_last;
	int vc1_last_display;
	int vc1_frame_ms;
	int pts_repair_logged;
	VIDEO_PTS_RECOVERY output_pts;
	int input_eos;
	int output_eos;
	VIDEO_STARTUP_WATCHDOG startup_watchdog;
	INT64 presentation_end_ns;
	unsigned int render_generation; // invalidates peeked work across seek/flush

	struct XDM_ctx XDM_ctx;

	struct {
		pthread_mutex_t mtx;
		pthread_cond_t cond;

		int run;

		FRAME_Q dec_q;
		FRAME_Q out_q;
		FRAME_Q venc_q;
		FRAME_Q get_q;
		int error;
		int width;
		int height;
	int rotation;
	int interlaced;
	int state;
} locked;

	int venc_put_time;
	int64_t venc_ref_time;

	int dropped;
	UINT64 render_submit_seq; // render-thread owned; persists across pause/seek/flush
	int video_frame_rate_num;
	int video_frame_rate_den;
	timeline_state_t video_timeline; // adopted with the heard-clock anchor under locked.mtx
	speed_cadence_t speed_cadence;
	INT64 sched_start_off_ns;
	INT64 sched_start_mono_ns;
	INT64 sched_last_off_ns;
	INT64 sched_last_mono_ns;
	int sched_late;
	INT64 sched_debt_ns;	// schedule delay accumulated by the late ratchet, recovered by slew
	int prev_paused;
	int64_t pause_start_ms;
	int pause_armed;
	int pcm_resume_pending; // renderer-owned; acknowledged by a committed audio clock
	int pcm_resume_sample_stage; // legacy write clock: refill, then measure; zero is inactive
	INT64 pcm_resume_sample_start_ns;
	INT64 pcm_resume_sample_wall_ns;
	int pcm_resume_sample_start_ts;
	int pcm_resume_sample_last_ts;
	INT64 pcm_resume_sample_offset_ns;
	int mode1_phase_valid;
	int mode1_phase_frozen; // stop startup refinement at the first retained pause/seek
	INT64 mode1_phase_candidate_ns;
	int mode1_phase_av_delay;
	unsigned int mode1_phase_audio_generation;
	INT64 mode1_phase_ns; // established renderer phase relative to the full-queue clock
	int mode1_seek_pending;
	int mode1_resume_pending;
	int mode1_resume_slew;
	int64_t mode1_sample_wall_ms;
	int mode1_sample_crossed_pause;
	int mode1_sample_start_ts;
	int mode1_sample_last_ts;
	INT64 mode1_sample_offset_ns;
	int slew_active;
	int mode2_dynamic_slew;
	int mode2_dynamic_fast_slew;
	int mode2_dynamic_settle_frames;
	int last_mode2_dynamic_active;
	const void *mode2_slew_frame_handle;
	int mode2_slew_frame_time;
	int mode2_slew_frame_epoch;
	// Qualified cold-start ownership, separate from healthy drift history.
	int pcm_startup_fast_owned;
	int pcm_startup_fast_blocked; // a pause ends cold-start eligibility
	int pcm_startup_fast_epoch;
	int pcm_startup_fast_speed_epoch;
	unsigned int pcm_startup_fast_audio_generation;
	unsigned int pcm_startup_fast_render_generation;
	INT64 pcm_startup_fast_offset_ns;
	INT64 pcm_startup_fast_target_ns;
	int pcm_startup_slew; // bounded PCM startup/resume correction, once per frame
	int pcm_seek_startup_slew; // qualified software-PCM seek target at 1x
	int pcm_seek_startup_speed_epoch; // speed generation captured at seek reset
	int pcm_resume_slew; // faster correction only for a retained-output resume
	int pcm_resume_calibration_active;
	int pcm_resume_calibration_us;
	unsigned int pcm_resume_audio_generation;
	int pcm_resume_epoch;
	int pcm_resume_av_delay;
	timeline_state_t pcm_resume_timeline;
	const void *pcm_startup_slew_frame_handle;
	int pcm_startup_slew_frame_time;
	int pcm_startup_slew_frame_epoch;
	int64_t target_offset_ns;
	int pending_reanchor;
	int pending_seek_reanchor;
	int last_seek_epoch;
	int last_audio_resume_pending;
	int snap_origin_time;
	int snap_origin_epoch;
	STREAM_DEC_VIDEO *dec;
	STREAM *s;
	int64_t render_offset_ns;
	int render_offset_from_audio;
	float last_av_speed;
	int passthrough_cached;		// cached passthrough state to avoid repeated sink queries
	int64_t grace_until_ms;
	int last_user_av_delay;
	int effective_av_delay_ms;
	pcm_drift_t pcm_drift;
	pcm_drift_history_t pcm_drift_history;
	int at_clock_active;
	int at_clock_handoff_pending;
	INT64 at_clock_handoff_deadline_ns;
	pcm_drift_t at_clock_handoff;
	int hold_audio_active;
	int64_t hold_audio_until_ms;	// monotonic passthrough startup deadline
	int64_t hold_audio_start_ms;	// monotonic start of passthrough startup hold
	int hold_audio_applied_ms;	// ms held during passthrough startup
	int mode2_seek_start_epoch;	// qualification is attempted once per real seek
	unsigned int mode2_seek_audio_generation;
	int64_t mode2_seek_wait_start_ms;
	int64_t mode2_seek_wait_until_ms;
	int mode2_seek_preroll;	// discard frames overtaken during qualification
	int mode2_cold_entry_seen;	// never rearmed by seek, resume or clock loss
	int mode2_cold_entry_epoch;
	unsigned int mode2_cold_entry_audio_generation;
	int64_t mode2_cold_entry_until_ms;
} priv_t;

// Only the first ordinary playback window may repay a larger provisional-clock
// error. Preview frames do not consume it. The caller owns the renderer mutex;
// lifecycle hooks cancel it even when no frames are processed during a pause.
static int mode2_cold_entry_l(priv_t *p, STREAM *s, int passthrough, INT64 now_ns)
{
	if( !s || s->seek_paused || s->play_n_video_frames > 0 )
		return 0;
	int64_t now_ms = now_ns / NSEC_PER_MSEC;
	if( !p->mode2_cold_entry_seen ) {
		p->mode2_cold_entry_seen = 1;
		p->mode2_cold_entry_epoch = s->seek_epoch;
		p->mode2_cold_entry_audio_generation = s->audio_lifecycle_generation;
		p->mode2_cold_entry_until_ms = now_ms + 5000;
	}
	if( passthrough != 2 || libavos_get_ac3_recoding_enabled() ||
		!s->audio || !s->audio->valid || s->av_delay ||
		s->paused || s->paused_internal || p->pause_armed ||
		p->mode2_cold_entry_epoch != s->seek_epoch ||
		p->mode2_cold_entry_audio_generation != s->audio_lifecycle_generation ||
		now_ms >= p->mode2_cold_entry_until_ms )
		p->mode2_cold_entry_until_ms = 0;
	return p->mode2_cold_entry_until_ms != 0;
}

static INT64 mode2_cold_entry_limit_ns(int frame_ms)
{
	if( frame_ms <= 0 )
		return 100000000LL;
	// Keep 5ms/frame, but allow four seconds for this first cold handoff,
	// including added frame time. The observed 428ms residual at 30fps needs
	// about 3.3 seconds; the ordinary three-second limit would snap instead.
	// Later transitions and recoding retain mode2_clock_entry_limit_ns().
	INT64 frames = 4000LL / ((INT64)frame_ms + 5);
	return MAX(100000000LL, MIN(750000000LL, frames * 5000000LL));
}

// Bounded renderer-offset arithmetic. The caller owns mode selection, target
// qualification, frame identity and lifecycle state; completion only means that
// this arithmetic reached the target (including the legacy fallback snap).
#define ANDROID_SYNC_LATE_DROP_NS 200000000LL
typedef struct {
	int64_t step_ns;
	int step_from_frame_duration;
	int snap_small_remainder;
} offset_slew_policy_t;

static int offset_slew_step(int64_t *offset_ns, int64_t target_ns,
		offset_slew_policy_t policy, int frame_duration_ms)
{
	int64_t step = policy.step_ns;
	if (policy.step_from_frame_duration) {
		// Recompute from the current speed-adjusted frame interval on every step.
		step = frame_duration_ms > 0 ? MIN(4000000LL,
			(int64_t)frame_duration_ms * 100000LL) : 1000000LL;
	}
	int64_t delta = target_ns - *offset_ns;
	if (delta > step) {
		delta = step;
	} else if (delta < -step) {
		delta = -step;
	}
	*offset_ns += delta;
	int64_t remaining = llabs(target_ns - *offset_ns);
	// Bounded policies carry the remainder to the next distinct frame. Only
	// the unflagged fallback retains the historical small-remainder snap.
	if (remaining == 0 || (policy.snap_small_remainder && remaining <= step)) {
		*offset_ns = target_ns;
		return 1;
	}
	return 0;
}

// Qualify the retained anchor, not differences between successive publications:
// after one real step those differences are normal again. Require advancing
// audio and wall time, spaced observations, and a stable phase for 500ms.
static int pcm_drift_observe(pcm_drift_t *d, int eligible, INT64 step_ms,
	INT64 now_ns, int heard_ms, INT64 offset_ns, int threshold_ms, int hard_ms,
	INT64 *target_ns)
{
	INT64 target = now_ns - (INT64)heard_ms * 1000000LL;
	INT64 phase = target - offset_ns;
	if (!eligible || llabs(phase) < (INT64)threshold_ms * 1000000LL ||
		llabs(phase) >= (INT64)hard_ms * 1000000LL) {
		d->samples = 0;
		return 0;
	}
	if (d->samples && (now_ns < d->last_ns || now_ns - d->last_ns > 200000000LL ||
		heard_ms < d->start_time || llabs(target - d->target_ns) > 40000000LL))
		d->samples = 0;
	if (!d->samples) {
		// Do not chase an old route bias. Arm only on a new, same-direction
		// sub-hard discontinuity that the burst policy deliberately ignored.
		if (llabs(step_ms) < threshold_ms || llabs(step_ms) >= hard_ms ||
			((step_ms > 0) == (phase > 0)))
			return 0;
		d->start_ns = d->last_ns = now_ns;
		d->target_ns = target;
		d->start_time = heard_ms;
		d->samples = 1;
		return 0;
	}
	if (now_ns - d->last_ns < 50000000LL)
		return 0;
	d->last_ns = now_ns;
	d->samples++;
	if (d->samples < 6 || now_ns - d->start_ns < 500000000LL ||
		(INT64)heard_ms - d->start_time < 400)
		return 0;
	*target_ns = d->target_ns;
	d->samples = 0;
	return 1;
}

// Only spend the extra step while the current frame would be discarded.
// Cross the renderable boundary by at most the ordinary 1ms step, never
// overshoot the qualified target, and never accelerate a negative correction.
static INT64 pcm_drift_late_drop_step_ns(INT64 offset_ns, INT64 target_ns,
	INT64 lateness_ns)
{
	const INT64 normal = 1000000LL;
	if (target_ns <= offset_ns || lateness_ns <= ANDROID_SYNC_LATE_DROP_NS)
		return normal;
	INT64 excess = lateness_ns - ANDROID_SYNC_LATE_DROP_NS;
	INT64 step = excess >= 15000000LL ? 16000000LL : excess + normal;
	return MIN(step, target_ns - offset_ns);
}

// A series of small clock delays can bypass single-step recovery and leave the
// upstream audio gate and the retained renderer deadlines permanently at odds.
// Only recover lag that follows observed healthy PCM on this same anchor;
// never infer a clock error from dropped frames or an existing route bias.
static int pcm_drift_history_observe(pcm_drift_history_t *h, int eligible, int fractional_atempo, int correcting,
	INT64 now_ns, int heard_ms, INT64 offset_ns, int epoch,
	unsigned int audio_generation, int threshold_ms, INT64 *target_ns, const char **event)
{
	*event = NULL;
	if (!eligible) {
		if (h->last_ns)
			*event = "context_reset";
		memset(h, 0, sizeof(*h));
		return 0;
	}
	if (h->last_ns) {
		const char *reset = offset_ns != h->offset_ns ? "anchor_reset" :
			epoch != h->epoch ? "epoch_reset" :
			audio_generation != h->audio_generation ? "output_reset" :
			now_ns < h->last_ns ? "wall_regression" :
			heard_ms < h->last_time ? "audio_regression" : NULL;
		if (reset) {
			*event = reset;
			memset(h, 0, sizeof(*h));
		} else if (now_ns - h->last_ns > 200000000LL) {
			// Missing observations invalidate a qualification window, not
			// the historical fact that this same anchor played in sync.
			// Preserve owned slew too; after it completes, any residual
			// still needs a fresh, uninterrupted advancing-audio window.
			*event = "gap_window_reset";
			h->window.samples = 0;
		}
	}
	h->last_ns = now_ns;
	h->last_time = heard_ms;
	h->offset_ns = offset_ns;
	h->epoch = epoch;
	h->audio_generation = audio_generation;
	// Keep the healthy witness while our own target is being applied, but
	// collect no new target until it completes. All identity/continuity checks
	// above still apply, and a remaining lag must qualify for two seconds anew.
	if (correcting) {
		// Qualification is suspended; do not report a previous rejection.
		h->phase_rejected = 0;
		h->window.samples = 0;
		return 0;
	}
	INT64 target = now_ns - (INT64)heard_ms * 1000000LL;
	INT64 phase = target - offset_ns;
	int healthy = llabs(phase) < (INT64)threshold_ms * 1000000LL;
	// The atempo output clock can catch up after a stall. A qualified clock
	// advance then needs the opposite correction to release the audio lead gate.
	int phase_rejected = !healthy && (llabs(phase) > 750000000LL ||
		(phase <= 0 && !fractional_atempo));
	if (!healthy && (!h->healthy || phase_rejected)) {
		if (!*event && (h->window.samples ||
			(h->healthy && phase_rejected && !h->phase_rejected)))
			*event = phase_rejected ? "phase_out_of_range" : "no_healthy_history";
		// Reject this window, not the healthy witness for the same anchor.
		// Returning inside the bound must qualify from scratch. Keep the
		// rejection visible alongside gap events without logging every sample.
		h->phase_rejected = phase_rejected;
		h->window.samples = 0;
		return 0;
	}
	h->phase_rejected = 0;
	pcm_drift_t *w = &h->window;
	if (healthy != h->sampling_healthy ||
		(w->samples && llabs(target - w->target_ns) > 40000000LL))
		w->samples = 0;
	h->sampling_healthy = healthy;
	if (!w->samples) {
		w->start_ns = w->last_ns = now_ns;
		w->start_time = heard_ms;
		w->target_ns = target;
		w->samples = 1;
		return 0;
	}
	if (now_ns - w->last_ns < 50000000LL)
		return 0;
	w->last_ns = now_ns;
	w->samples++;
	// Learn healthy playback over one second. A new lag needs two seconds of
	// stability so a brief plateau during a slowdown cannot immediately arm
	// a long-lived correction. Both windows require advancing audio.
	if (w->samples < (healthy ? 11 : 21) ||
		now_ns - w->start_ns < (healthy ? 1000000000LL : 2000000000LL) ||
		(INT64)heard_ms - w->start_time < (healthy ? 800 : 1600))
		return 0;
	if (healthy) {
		h->healthy = 1;
		return 0;
	}
	*target_ns = w->target_ns;
	w->samples = 0;
	return 1;
}

// Renderer-side recheck: ownership alone must not survive a new lifecycle or
// timeline decision between put_time() and consuming the next frame.
static int pcm_drift_fast_eligible_l(priv_t *p, STREAM *s, int passthrough, int epoch)
{
	if (!s || passthrough || !s->put_time_mode || !s->audio || !s->audio->valid ||
		s->audio_time < 0 || s->paused || s->paused_internal || s->seek_paused ||
		s->audio_reconfiguring || s->audio_start_pending || s->audio_resume_pending || s->atempo_commit_count ||
		s->play_n_video_frames || s->av_delay || s->manual_audio_hold_pending_ms ||
		s->manual_audio_delay_applied_ms || p->effective_av_delay_ms ||
		p->pause_armed || p->pcm_resume_pending || p->pcm_resume_calibration_active ||
		p->pending_reanchor || p->pending_seek_reanchor || p->at_clock_handoff_pending ||
		!p->slew_active || !p->pcm_startup_slew || p->pcm_resume_slew ||
		p->pcm_seek_startup_slew || p->mode1_resume_slew || p->mode2_dynamic_slew ||
		p->mode2_dynamic_fast_slew || p->render_offset_ns == -1 || !p->render_offset_from_audio ||
		p->target_offset_ns <= p->render_offset_ns ||
		epoch != s->seek_epoch ||
		p->speed_cadence.correction_ns ||
		p->speed_cadence.calibration_offset_ns != p->speed_cadence.submitted_calibration_offset_ns) {
		p->pcm_startup_fast_owned = 0;
		return 0;
	}
	timeline_state_t current = timeline_snapshot();
	int timeline_matches = p->video_timeline.speed == 1.0 && current.speed == 1.0 &&
		audio_interface_get_audio_speed() == 1.0f &&
		current.rst_anchor == p->video_timeline.rst_anchor &&
		current.ts_anchor == p->video_timeline.ts_anchor &&
		(!p->speed_cadence.enabled || !p->speed_cadence.valid ||
		 (p->speed_cadence.timeline.speed == current.speed &&
		  p->speed_cadence.timeline.rst_anchor == current.rst_anchor &&
		  p->speed_cadence.timeline.ts_anchor == current.ts_anchor));
	// A qualified startup pair can own recovery without pretending that this
	// anchor has already played healthily. Retargeting or any generation change
	// permanently ends that permission; the ordinary slew remains unchanged.
	if (p->pcm_startup_fast_owned && (!timeline_matches ||
		epoch != p->pcm_startup_fast_epoch ||
		s->audio_speed_diag_epoch != p->pcm_startup_fast_speed_epoch ||
		s->audio_lifecycle_generation != p->pcm_startup_fast_audio_generation ||
		p->render_generation != p->pcm_startup_fast_render_generation ||
		p->render_offset_ns != p->pcm_startup_fast_offset_ns ||
		p->target_offset_ns != p->pcm_startup_fast_target_ns))
		p->pcm_startup_fast_owned = 0;
	int drift_owned = p->pcm_drift_history.healthy && p->pcm_drift_history.recovery_owned &&
		p->render_offset_ns == p->pcm_drift_history.offset_ns &&
		p->target_offset_ns == p->pcm_drift_history.recovery_target_ns &&
		epoch == p->pcm_drift_history.epoch &&
		s->audio_lifecycle_generation == p->pcm_drift_history.audio_generation;
	return timeline_matches && (drift_owned || p->pcm_startup_fast_owned);
}

// Called under the renderer mutex only for ordinary PCM startup/drift slew.
// Accept exactly our target's offset movement, including the final frame. An
// unrelated target or anchor change must still invalidate the healthy witness.
static void pcm_drift_history_follow(pcm_drift_history_t *h, INT64 before_ns,
	INT64 after_ns, INT64 target_ns)
{
	if (!h->recovery_owned || h->offset_ns != before_ns ||
		h->recovery_target_ns != target_ns)
		return;
	h->offset_ns = after_ns;
	if (after_ns == target_ns)
		h->recovery_owned = 0;
}

// One-time write-clock -> PlaybackParams-clock handoff. A transient rejects
// the candidate, not the entire handoff. Require a new stable 500ms window
// within the original deadline; retries and speed taps never extend it.
// Return -1 to abandon, 0 to keep qualifying, 1 for a qualified target.
static int audiotrack_handoff_observe(pcm_drift_t *d, INT64 now_ns, int heard_ms,
	INT64 offset_ns, INT64 deadline_ns, INT64 *target_ns, const char **reason)
{
	*reason = NULL;
	INT64 target = now_ns - (INT64)heard_ms * 1000000LL;
	if (now_ns >= deadline_ns) {
		*reason = "timeout";
		return -1;
	}
	if (llabs(target - offset_ns) >= 350000000LL) {
		*reason = "hard-discontinuity";
		return -1;
	}
	if (d->samples) {
		if (now_ns < d->last_ns || heard_ms < d->last_time) {
			*reason = "clock-regression";
			return -1;
		}
		if (now_ns - d->last_ns > 200000000LL)
			*reason = "observation-gap";
		else if (llabs(target - d->target_ns) > 40000000LL)
			*reason = "phase-jitter";
		if (*reason)
			d->samples = 0;
	}
	if (!d->samples) {
		d->start_ns = d->last_ns = now_ns;
		d->start_time = d->last_time = heard_ms;
		d->target_ns = target;
		d->samples = 1;
		return 0;
	}
	d->last_time = heard_ms;
	if (now_ns - d->last_ns < 50000000LL)
		return 0;
	d->last_ns = now_ns;
	d->target_ns += (target - d->target_ns) / ++d->samples;
	if (d->samples < 6 || now_ns - d->start_ns < 500000000LL ||
		(INT64)heard_ms - d->start_time < 400)
		return 0;
	*target_ns = d->target_ns;
	return 1;
}

// Caller must hold p->locked.mtx so venc_put_time/venc_ref_time are sampled
// from the same published clock anchor.
static int _get_time_l( priv_t *p )
{
	if (!p->venc_ref_time)
		return p->venc_put_time;
	int64_t time = p->venc_put_time + atime64() - p->venc_ref_time;
	return (int)MAX(INT_MIN, MIN(INT_MAX, time));
}

static inline INT64 _get_monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (INT64)ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

// Per-thread, debug-only observations: never publish diagnostics while holding
// locked.mtx. Queue depths are snapshots taken under the existing lock; waits
// include lifecycle/condition-variable wakeup time, not just starvation.
typedef struct {
	INT64 start_ns, last_output_ns;
	INT64 gap_max_ns, call_max_ns, wait_ns, wait_max_ns;
	unsigned int generation;
	int active, calls, outputs, slow_calls;
	int queue_min, queue_max;
} video_flow_diag_t;

static void video_flow_diag_update(video_flow_diag_t *d, const char *stage,
	unsigned int generation, INT64 now_ns, INT64 call_ns, INT64 wait_ns,
	int output, int pts, int queue_depth, int free_depth, int out_depth, int paused)
{
	if (!d->active || d->generation != generation) {
		memset(d, 0, sizeof(*d));
		d->active = 1;
		d->generation = generation;
		d->start_ns = now_ns;
		d->queue_min = queue_depth;
	}
	d->calls++;
	d->outputs += output;
	d->slow_calls += call_ns >= 100 * NSEC_PER_MSEC;
	d->call_max_ns = MAX(d->call_max_ns, call_ns);
	d->wait_ns += wait_ns;
	d->wait_max_ns = MAX(d->wait_max_ns, wait_ns);
	d->queue_min = MIN(d->queue_min, queue_depth);
	d->queue_max = MAX(d->queue_max, queue_depth);
	if (output) {
		if (d->last_output_ns)
			d->gap_max_ns = MAX(d->gap_max_ns, now_ns - d->last_output_ns);
		d->last_output_ns = now_ns;
	}
	if (now_ns - d->start_ns < NSEC_PER_SEC)
		return;
	serprintf_record("video_flow_diag: stage=%s generation=%u wall_ns=%lld window_ms=%lld calls=%d outputs=%d pts=%d output_gap_max_us=%lld call_max_us=%lld slow_calls=%d wait_us=%lld wait_max_us=%lld render_q_min=%d render_q_max=%d free_q=%d out_q=%d paused=%d\n",
		stage, generation, (long long)now_ns,
		(long long)((now_ns - d->start_ns) / NSEC_PER_MSEC), d->calls, d->outputs, pts,
		(long long)(d->gap_max_ns / 1000), (long long)(d->call_max_ns / 1000),
		d->slow_calls, (long long)(d->wait_ns / 1000), (long long)(d->wait_max_ns / 1000),
		d->queue_min, d->queue_max, free_depth, out_depth, paused);
	d->start_ns = now_ns;
	d->calls = d->outputs = d->slow_calls = 0;
	d->gap_max_ns = d->call_max_ns = d->wait_ns = d->wait_max_ns = 0;
	d->queue_min = queue_depth;
	d->queue_max = queue_depth;
}

// Measure only the MediaCodec release, excluding logging and lock acquisition.
static int video_flow_render(sfdec_t *sfdec, sfbuf_t *buf, int render,
	INT64 deadline_ns, int trace, INT64 *call_ns)
{
	INT64 start_ns = trace ? _get_monotonic_ns() : 0;
	int ret = sfdec_buf_render(sfdec, buf, render, 0, deadline_ns);
	if (trace)
		*call_ns = _get_monotonic_ns() - start_ns;
	return ret;
}

// Caller holds p->locked.mtx; snapping owns epoch-scoped phase state.
static INT64 _snap_timestamp_ns(priv_t *p, int frame_time, int frame_epoch)
{
	if( frame_time < 0 )
		return 0;
	if( p->snap_origin_epoch != frame_epoch ) {
		p->snap_origin_time = frame_time;
		p->snap_origin_epoch = frame_epoch;
		DBGSI serprintf("android_sync: snap origin frame=%d epoch=%d\n",
			frame_time, frame_epoch);
	}
	INT64 timestamp_us = (INT64)frame_time * 1000LL;
	if( p->video_frame_rate_den ) {
		double rendering_num = p->video_frame_rate_num * p->video_timeline.speed;
		int rendering_den = p->video_frame_rate_den;
		if( rendering_num && rendering_den ) {
			// Preserve the stream's timestamp phase. Absolute snapping around zero
			// aliases a half-frame stream offset into duplicate/skipped deadlines.
			double frame_length = (double)rendering_num / (double)rendering_den;
			INT64 origin_us = (INT64)p->snap_origin_time * 1000LL;
			double relative_us = (double)(timestamp_us - origin_us);
			double frame_index = relative_us * frame_length / 1000000.0;
			INT64 snapped_index = (INT64)llround(frame_index);
			double snapped_delta =
				(double)snapped_index * 1000.0 * 1000.0 / frame_length;
			timestamp_us = origin_us + (INT64)snapped_delta;
		}
	}
	return timestamp_us * 1000LL;
}

static int64_t _get_render_heard_ts(priv_t *p, STREAM *s, int allow_put_time,
	int *used_put_time, int *put_age_ms)
{
	const int k_put_time_fresh_ms = 100;
	int use_put = 0;
	int64_t age_ms = 0;
	int64_t heard_ts = 0;

	if (allow_put_time && p && s && s->audio_time > 0 &&
		p->venc_put_time > 0 && p->venc_ref_time > 0) {
		age_ms = atime64() - p->venc_ref_time;
		if (age_ms >= 0 && age_ms <= k_put_time_fresh_ms) {
			heard_ts = p->venc_put_time;
			use_put = 1;
		}
	}
	if (!use_put) {
		heard_ts = s ? (int64_t)stream_get_heard_audio_ts_renderer_locked(
			s, s->audio_time) : 0;
	}
	if (used_put_time) {
		*used_put_time = use_put;
	}
	if (put_age_ms) {
		*put_age_ms = (int)MAX(INT_MIN, MIN(INT_MAX, age_ms));
	}
	return heard_ts;
}

static int _update_effective_av_delay_ts(priv_t *p, STREAM *s)
{
	// Video can only be delayed; negative user delay is realized by holding
	// audio, so the sfdec2 video-delay state must never slew below zero.
	int target_av_delay = (s && s->av_delay > 0) ? s->av_delay : 0;
	int effective_av_delay = p->effective_av_delay_ms;
	const int av_delay_slew_step_ms = 40;
	if( effective_av_delay < 0 )
		effective_av_delay = 0;

	if( effective_av_delay < target_av_delay ) {
		int step = target_av_delay - effective_av_delay;
		if( step > av_delay_slew_step_ms )
			step = av_delay_slew_step_ms;
		effective_av_delay += step;
	} else if( effective_av_delay > target_av_delay ) {
		int step = effective_av_delay - target_av_delay;
		if( step > av_delay_slew_step_ms )
			step = av_delay_slew_step_ms;
		effective_av_delay -= step;
	}

	p->effective_av_delay_ms = effective_av_delay;
	return (int)(effective_av_delay * p->video_timeline.inv_speed);
}

// Reproduce MediaCodec-style WC pacing locally so reordered frames still map to
// the correct deadline.
static int _compute_blit_wait_ms(priv_t *p, VIDEO_FRAME *f, int av_delay_ts)
{
	int frame_time = f ? f->time : -1;
	// Video can only be delayed; negative user delay is realized by holding audio.
	int video_av_delay_ts = av_delay_ts > 0 ? av_delay_ts : 0;
	INT64 timestamp_ns =
		_snap_timestamp_ns(p, frame_time, f ? f->epoch : INT_MIN);
	if( frame_time >= 0 )
		frame_time += video_av_delay_ts;
	timestamp_ns += (INT64)video_av_delay_ts * 1000000LL;
	INT64 now_ns = _get_monotonic_ns();
	INT64 start_off = p->sched_start_off_ns;
	INT64 start_mono = p->sched_start_mono_ns;
	INT64 target_ns = timestamp_ns - start_off + start_mono;
	INT64 delta = target_ns - now_ns;
	int asap = 0;
	int reset_sched = 0;
	int late_before = p->sched_late;

	if( !start_off ||
	    (now_ns - p->sched_last_mono_ns) > 500 * NSEC_PER_MSEC ||
	    (delta < -500 * NSEC_PER_MSEC || delta > 500 * NSEC_PER_MSEC) ) {
		p->sched_start_mono_ns = now_ns + 100 * NSEC_PER_MSEC;
		p->sched_start_off_ns = timestamp_ns;
		p->sched_debt_ns = 0;
		asap = 1;
		reset_sched = 1;
	}

	target_ns = timestamp_ns - p->sched_start_off_ns + p->sched_start_mono_ns;
	delta = target_ns - now_ns;

	// Only count a frame as "late" for the ratchet when it misses by more
	// than half a frame duration (min 10ms).  At high playback speeds the
	// frame cadence shrinks (~21ms at 1.45x) and ordinary jitter makes
	// 3 consecutive small misses (1-6ms) common; with zero tolerance the
	// ratchet then fires every ~1s, holding video 25-55ms behind audio —
	// a real, audible A/V offset invisible to every clock-domain diff.
	int frame_ms = (f && f->duration > 0) ? f->duration : 16;
	INT64 late_tol_ns = (INT64)(frame_ms > 20 ? frame_ms / 2 : 10) * NSEC_PER_MSEC;
	if( !asap && delta < -late_tol_ns ) {
		p->sched_late++;
		if( p->sched_late >= 3 ) {
			int step_ms = frame_ms * 2;
			p->sched_start_mono_ns += (INT64)step_ms * NSEC_PER_MSEC;
			// Remember the push so it can be slewed back once frames are
			// on time again; otherwise each ratchet is a permanent A/V
			// offset below the put_time reanchor threshold.
			p->sched_debt_ns += (INT64)step_ms * NSEC_PER_MSEC;
		}
	} else {
		p->sched_late = 0;
		if( !asap && p->sched_debt_ns > 0 && delta > 0 ) {
			// Recover ratchet debt with a bounded slew (max 2ms per frame),
			// never making the current frame late (step <= delta).
			INT64 step = 2 * NSEC_PER_MSEC;
			if( step > p->sched_debt_ns )
				step = p->sched_debt_ns;
			if( step > delta )
				step = delta;
			p->sched_start_mono_ns -= step;
			p->sched_debt_ns -= step;
		}
	}

	target_ns = timestamp_ns - p->sched_start_off_ns + p->sched_start_mono_ns;
	p->sched_last_mono_ns = now_ns;
	p->sched_last_off_ns = timestamp_ns;

	if( asap ) {
		DBGSI serprintf(
			"sink_wait_calc: frame=%d base=%d ts_ms=%d now_mono_ms=%lld target_mono_ms=%lld wait_ms=0 asap=1 reset=%d late=%d->%d start_off_ms=%lld start_mono_ms=%lld av_ts=%d debt_ms=%lld\n",
			f ? f->index : -1,
			f ? f->time : -1,
			frame_time,
			(long long)(now_ns / NSEC_PER_MSEC),
			(long long)(target_ns / NSEC_PER_MSEC),
			reset_sched,
			late_before,
			p->sched_late,
			(long long)(p->sched_start_off_ns / NSEC_PER_MSEC),
			(long long)(p->sched_start_mono_ns / NSEC_PER_MSEC),
			av_delay_ts,
			(long long)(p->sched_debt_ns / NSEC_PER_MSEC));
		return 0;
	}

	delta = target_ns - now_ns;
	if( delta > (INT64)INT_MAX * NSEC_PER_MSEC )
		delta = (INT64)INT_MAX * NSEC_PER_MSEC;
	if( delta < (INT64)INT_MIN * NSEC_PER_MSEC )
		delta = (INT64)INT_MIN * NSEC_PER_MSEC;

	{
		int wait_ms = (int)( delta / 1000000LL );
		DBGSI serprintf(
			"sink_wait_calc: frame=%d base=%d ts_ms=%d now_mono_ms=%lld target_mono_ms=%lld wait_ms=%d asap=0 reset=%d late=%d->%d start_off_ms=%lld start_mono_ms=%lld av_ts=%d debt_ms=%lld\n",
			f ? f->index : -1,
			f ? f->time : -1,
			frame_time,
			(long long)(now_ns / NSEC_PER_MSEC),
			(long long)(target_ns / NSEC_PER_MSEC),
			wait_ms,
			reset_sched,
			late_before,
			p->sched_late,
			(long long)(p->sched_start_off_ns / NSEC_PER_MSEC),
			(long long)(p->sched_start_mono_ns / NSEC_PER_MSEC),
			av_delay_ts,
			(long long)(p->sched_debt_ns / NSEC_PER_MSEC));
		return wait_ms;
	}
}

static inline void timespec_add_ns(struct timespec *a, INT64 ns)
{
	long sec = (a->tv_nsec + ns) / NSEC_PER_SEC;
	a->tv_sec += sec;
	a->tv_nsec = a->tv_nsec + ns - sec * NSEC_PER_SEC;
}

static inline void timespec_add_ms(struct timespec *a, int ms)
{
	timespec_add_ns(a, (INT64)ms * 1000000L);
}

static inline void set_state_l(priv_t *p, int state, int mask)
{
	int prev_state = p->locked.state;
	p->locked.state = (p->locked.state&~mask) | (state&mask);

	if (prev_state != p->locked.state) {
		DBGCV3 CLOG("%s|%s|%s|%s",
		    p->locked.state & THREAD_STATE_READING ? "reading" : "!reading",
		    p->locked.state & THREAD_STATE_RENDERING ? "rendering" : "!rendering",
		    p->locked.state & THREAD_STATE_FLUSHING ? "flushing" : "!flushing",
		    p->locked.state & THREAD_STATE_WRITING ? "writing" : "!writing");
		pthread_cond_broadcast(&p->locked.cond);
	}
}

static inline void add_state_l(priv_t *p, int state)
{
	set_state_l(p, state, state);
}

static inline void rm_state_l(priv_t *p, int state)
{
	set_state_l(p, 0, state);
}

static inline int has_state_l(priv_t *p, int state)
{
	return (p->locked.state & state) == state;
}

static int videosink_open(STREAM_SINK_VIDEO *sink, VIDEO_PROPERTIES *video, void *ctx, int num_frames, STREAM_RC *rc)
{
	sink->ctx = ctx;
	priv_t *p = (priv_t *) sink->priv;
	STREAM *s = (STREAM *)ctx;
	p->last_av_speed = 1.0f;
	p->grace_until_ms = 0;
	p->last_user_av_delay = s ? s->av_delay : 0;

	pthread_mutex_lock(&p->locked.mtx);
	p->at_clock_active = 0;
	p->at_clock_handoff_pending = 0;
	int i;
	for (i = 0; i < p->num_frames; ++i)
		frame_q_put(&p->locked.get_q, p->frames[i]);
	pthread_mutex_unlock(&p->locked.mtx);
	sink->is_open = 1;
	CLOG("opened");
	return sink->flush(sink);
}

static int videosink_close(STREAM_SINK_VIDEO *sink)
{
	if (!sink->is_open)
		return 1;

	CLOG();

	sink->is_open = 0;
	return 0;
}

static int videosink_delete(STREAM_SINK_VIDEO *sink)
{
	CLOG();

	afree(sink);
	return 0;
}

static int videosink_put(STREAM_SINK_VIDEO *sink, VIDEO_FRAME *frame)
{
	priv_t *p = (priv_t *) sink->priv;
	int time;

	if (!sink->is_open)
		return 0;

	pthread_mutex_lock(&p->locked.mtx);
	STREAM *s = (STREAM *)sink->ctx;
	// The engine clears play_n_video_frames as soon as put() returns. Retain
	// preview intent on the queued frame for the asynchronous renderer.
	frame->android_seek_preview = s && (s->seek_paused || s->play_n_video_frames > 0);
	frame_q_put(&p->locked.venc_q, frame);
	pthread_cond_broadcast(&p->locked.cond);
	time = _get_time_l(p);
	pthread_mutex_unlock(&p->locked.mtx);

DBGSI2 CLOG("frame %2d/%8d handle %p", frame->index, frame->time, frame->android_handle);
	return time;
}

static int videosink_get(STREAM_SINK_VIDEO *sink, VIDEO_FRAME **pframe)
{
	priv_t *p = (priv_t *) sink->priv;

	pthread_mutex_lock(&p->locked.mtx);
	*pframe = frame_q_get(&p->locked.get_q);
	pthread_mutex_unlock(&p->locked.mtx);

	return *pframe ? 0 : 1;
}

static int videosink_flush_and_enqueue(STREAM_SINK_VIDEO *sink)
{
	return 0;
}

static int videosink_end(STREAM_SINK_VIDEO *sink)
{
	return 0;
}

static int videosink_drained(STREAM_SINK_VIDEO *sink)
{
	priv_t *p = sink->priv;
	pthread_mutex_lock(&p->locked.mtx);
	int done = !frame_q_count(&p->locked.venc_q) &&
		!has_state_l(p, THREAD_STATE_RENDERING) &&
		_get_monotonic_ns() >= p->presentation_end_ns;
	pthread_mutex_unlock(&p->locked.mtx);
	return done;
}

static int videosink_syncable(STREAM_SINK_VIDEO *sink)
{
	return 1;
}

static VIDEO_FRAME *videosink_get_frame(STREAM_SINK_VIDEO *sink, int index)
{
	if (!sink || !sink->is_open)
		return NULL;
		
	priv_t *p = (priv_t *) sink->priv;
	return index < p->num_frames ? p->frames[index] : NULL;
}

// Audio replacement owns this generation. A seek flushes the queue but does
// not replace the output, so only the relative phase may survive that reset.
static int mode1_phase_matches_audio_l(priv_t *p, STREAM *s)
{
	if( !s || !p->mode1_phase_valid || p->mode1_phase_av_delay != s->av_delay ||
		!s->audio_sink || !s->audio_sink->get_passthrough ||
		s->audio_sink->get_passthrough(s) != 1 )
		return 0;
	pthread_mutex_lock(&s->audio_lifecycle_mutex);
	int matches = !s->audio_reconfiguring &&
		p->mode1_phase_audio_generation == s->audio_lifecycle_generation;
	pthread_mutex_unlock(&s->audio_lifecycle_mutex);
	return matches;
}

// An interrupted PCM resume correction belongs to one output and timestamp
// mapping. Never carry its absolute target into a seek or reconfiguration.
static int pcm_resume_matches_audio_l(priv_t *p, STREAM *s)
{
	if( !s || (!p->pcm_resume_sample_stage && !p->pcm_resume_calibration_active &&
		(!p->pcm_resume_slew || !p->pcm_startup_slew)) ||
		!s->audio || !s->audio->valid || s->audio_time < 0 ||
		s->seek_paused || s->audio_start_pending || p->pending_seek_reanchor ||
		p->render_offset_ns == -1 || !p->render_offset_from_audio ||
		p->pcm_resume_epoch != s->seek_epoch || p->pcm_resume_av_delay != s->av_delay )
		return 0;
	timeline_state_t timeline = timeline_snapshot();
	if( timeline.speed != p->pcm_resume_timeline.speed ||
		timeline.rst_anchor != p->pcm_resume_timeline.rst_anchor ||
		timeline.ts_anchor != p->pcm_resume_timeline.ts_anchor )
		return 0;
	pthread_mutex_lock(&s->audio_lifecycle_mutex);
	int matches = !s->audio_reconfiguring &&
		p->pcm_resume_audio_generation == s->audio_lifecycle_generation;
	pthread_mutex_unlock(&s->audio_lifecycle_mutex);
	return matches;
}

// The first accepted write can precede the actual queue restart. For the
// legacy write-minus-delay clock, first let both wall and media time advance
// through a refill window, then measure a fresh full-queue reference. Do not
// include the first resume sample in that minimum: it can precede a restart
// stall. Duplicate publications and a burst alone cannot complete a window.
// Return 1 with a target, 0 while observing, or -1 to keep the shifted anchor
// when progress remains insufficient. Caller holds locked.mtx.
static int pcm_resume_write_target_l(priv_t *p, int time, INT64 now_ns, INT64 *target)
{
	const INT64 window_ns = 250000000LL;
	INT64 offset = now_ns - (INT64)time * 1000000LL;
	if( !p->pcm_resume_sample_stage ) {
		p->pcm_resume_sample_stage = 1;
		p->pcm_resume_sample_start_ns = now_ns;
		p->pcm_resume_sample_wall_ns = now_ns;
		p->pcm_resume_sample_start_ts = time;
		p->pcm_resume_sample_last_ts = time;
		return 0;
	}
	if( now_ns < p->pcm_resume_sample_wall_ns ||
		now_ns - p->pcm_resume_sample_start_ns > 2000000000LL ||
		time < p->pcm_resume_sample_last_ts ) {
		p->pcm_resume_sample_stage = 0;
		return -1;
	}
	if( time == p->pcm_resume_sample_last_ts )
		return 0;
	p->pcm_resume_sample_last_ts = time;
	if( p->pcm_resume_sample_stage == 2 )
		p->pcm_resume_sample_offset_ns = MIN(p->pcm_resume_sample_offset_ns, offset);
	if( now_ns - p->pcm_resume_sample_wall_ns < window_ns ||
		((INT64)time - p->pcm_resume_sample_start_ts) * 1000000LL < window_ns )
		return 0;
	if( p->pcm_resume_sample_stage == 1 ) {
		p->pcm_resume_sample_stage = 2;
		p->pcm_resume_sample_wall_ns = now_ns;
		p->pcm_resume_sample_start_ts = time;
		p->pcm_resume_sample_offset_ns = offset;
		return 0;
	}
	*target = p->pcm_resume_sample_offset_ns;
	p->pcm_resume_sample_stage = 0;
	return 1;
}

// Follow only the change in calibrated mixer latency after resume, not the
// bursty wall-minus-heard sample. The first resume target already includes the
// baseline. Keep watching after its slew completes: calibration can take
// several seconds to settle. Caller holds locked.mtx.
static void pcm_resume_calibration_observe_l(priv_t *p, int latency_us)
{
	if( !p->pcm_resume_calibration_active )
		return;
	INT64 delta = ((INT64)latency_us - p->pcm_resume_calibration_us) * 1000LL;
	if( latency_us < 0 || llabs(delta) > 350000000LL ||
		llabs(p->target_offset_ns + delta - p->render_offset_ns) > 350000000LL ||
		p->pending_reanchor ||
		(p->slew_active && !p->pcm_startup_slew) ) {
		p->pcm_resume_calibration_active = 0;
		return;
	}
	// Accumulate small changes; do not chase calibration rounding/noise.
	if( llabs(delta) <= 8000000LL )
		return;
	p->pcm_resume_calibration_us = latency_us;
	p->target_offset_ns += delta;
	p->slew_active = p->target_offset_ns != p->render_offset_ns;
	p->pcm_startup_slew = p->slew_active;
	p->pcm_seek_startup_slew = 0;
	p->pcm_resume_slew = p->slew_active;
	// Retargeting must not reset the distinct-frame guard: an already peeked
	// frame may have consumed its correction allowance before this publication.
	p->render_generation++;
	DBGSI serprintf("android_sync: PCM resume calibration delta=%lldus latency=%dus target=%lld\n",
		(long long)(delta / 1000), latency_us, (long long)p->target_offset_ns);
}

// Caller holds locked.mtx. Only Mode 1 invokes this observation path. Keep
// its static-delay clock and measure a change in phase, not absolute DAC time.
static void mode1_resume_observe_l(priv_t *p, int time, int64_t now_ms, int window_ms)
{
	if( p->mode1_phase_valid && p->mode1_phase_frozen && !p->mode1_resume_pending )
		return;
	INT64 offset = now_ms * 1000000LL - (INT64)time * 1000000LL;
	if( !p->mode1_sample_wall_ms ) {
		p->mode1_sample_wall_ms = now_ms;
		p->mode1_sample_crossed_pause = 0;
		p->mode1_sample_start_ts = time;
		p->mode1_sample_last_ts = time;
		p->mode1_sample_offset_ns = offset;
		return;
	}
	if( time <= p->mode1_sample_last_ts )
		return;
	p->mode1_sample_last_ts = time;
	// Completed writes can refill several IEC bursts at once. The minimum
	// wall-minus-heard offset represents the fullest queue in this window.
	// Require both running time and accepted media to span a buffer duration;
	// the first resumed burst alone cannot distinguish refill from phase drift.
	p->mode1_sample_offset_ns = MIN(p->mode1_sample_offset_ns, offset);
	if( now_ms - p->mode1_sample_wall_ms < window_ms ||
		(int64_t)time - p->mode1_sample_start_ts < window_ms )
		return;
	// A window spanning pauses can start recovery promptly, but confirm it
	// with a fresh window: queue phase may have changed after its old minimum.
	int confirm_after_pause = p->mode1_sample_crossed_pause && p->mode1_phase_valid;
	if( !p->mode1_phase_valid ) {
		p->mode1_phase_ns = p->render_offset_ns - p->mode1_sample_offset_ns;
		p->mode1_phase_valid = 1;
		p->mode1_phase_frozen = 0;
		p->mode1_phase_candidate_ns = p->mode1_phase_ns;
		DBGSI serprintf("android_sync: mode1 phase baseline=%lldus window=%dms\n",
			(long long)(p->mode1_phase_ns / 1000), window_ms);
	} else if( !p->mode1_phase_frozen && !p->mode1_resume_pending ) {
		// The first window can finish before IEC queue occupancy settles.
		// Require two complete windows to agree within 8ms, in either direction,
		// before retaining the fuller of their two queue observations. This only
		// learns the existing phase: it never moves the renderer anchor. Freeze
		// at the first transition so post-resume refill cannot train it away.
		INT64 phase_ns = p->render_offset_ns - p->mode1_sample_offset_ns;
		INT64 qualified_ns = MAX(phase_ns, p->mode1_phase_candidate_ns);
		if( llabs(phase_ns - p->mode1_phase_candidate_ns) <= 8000000LL &&
			qualified_ns != p->mode1_phase_ns ) {
			DBGSI serprintf("android_sync: mode1 phase baseline refined=%lldus previous=%lldus window=%dms\n",
				(long long)(qualified_ns / 1000), (long long)(p->mode1_phase_ns / 1000), window_ms);
			p->mode1_phase_ns = qualified_ns;
		}
		p->mode1_phase_candidate_ns = phase_ns;
	} else {
		p->target_offset_ns = p->mode1_sample_offset_ns + p->mode1_phase_ns;
		p->slew_active = p->target_offset_ns != p->render_offset_ns;
		p->mode1_resume_slew = p->slew_active;
		// Mode 1 and PCM are mutually exclusive; share the per-frame guard.
		p->pcm_startup_slew_frame_handle = NULL;
		p->pcm_startup_slew_frame_time = INT_MIN;
		p->pcm_startup_slew_frame_epoch = INT_MIN;
		p->pending_reanchor = 0;
		p->render_generation++;
		DBGSI serprintf("android_sync: mode1 %s slew correction=%lldus phase=%lldus window=%dms confirm=%d\n",
			p->mode1_seek_pending ? "seek" : "resume",
			(long long)((p->target_offset_ns - p->render_offset_ns) / 1000),
			(long long)(p->mode1_phase_ns / 1000), window_ms, confirm_after_pause);
	}
	p->mode1_resume_pending = confirm_after_pause;
	p->mode1_seek_pending = 0;
	p->mode1_sample_wall_ms = 0;
}

// The renderer can already be running on negative heard time before the first
// nonnegative put_time initializes the scheduler. Keep that epoch's submitted
// cadence for a small handoff; preview-only, lifecycle and large jumps reset.
static int pcm_startup_anchor_target_l(priv_t *p, STREAM *s, int passthrough,
	int time, int transition, INT64 now_ns, INT64 *target)
{
	if (passthrough || transition || !s || !s->put_time_mode ||
		!s->audio || !s->audio->valid || s->audio_time < 0 || time < 0 ||
		s->paused || s->seek_paused || s->play_n_video_frames > 0 ||
		s->audio_start_pending || s->audio_resume_pending ||
		p->pause_armed || p->pcm_resume_pending || p->pending_seek_reanchor ||
		p->venc_ref_time || p->sched_start_mono_ns ||
		p->render_offset_ns == -1 || !p->render_offset_from_audio ||
		!p->speed_cadence.valid || p->speed_cadence.epoch != s->seek_epoch)
		return 0;

	*target = now_ns - (INT64)time * 1000000LL;
	return llabs(*target - p->render_offset_ns) <= 100000000LL;
}

static int videosink_put_time( STREAM_SINK_VIDEO *sink, int time )
{
	priv_t *p = (priv_t *) sink->priv;
	STREAM *s = (STREAM*)sink->ctx;
	if( !s ) {
		pthread_mutex_lock(&p->locked.mtx);
		s = p->s;
		pthread_mutex_unlock(&p->locked.mtx);
	}

	// Query other subsystems before taking the codec-private lock. The lock
	// serializes this sink's clock/scheduler state only.
	int passthrough_mode = (s && s->audio_sink && s->audio_sink->get_passthrough) ?
		s->audio_sink->get_passthrough( s ) : 0;
	int preserve_output = s && audio_interface_pause_preserves_output(s->audio_ctx);
	float requested_speed = audio_interface_get_audio_speed();
	int pcm_write_clock = !audio_interface_is_audio_speed_enabled() &&
		s && !stream_audiotrack_epoch_active(s);
	int at_clock_active = !passthrough_mode && s &&
		audio_interface_is_audio_speed_enabled() && !audio_interface_is_using_atempo() &&
		!libavos_get_ac3_recoding_enabled() && stream_audiotrack_epoch_active(s);
	int mode1_window_ms = passthrough_mode == 1 && s && s->audio_ctx ?
		MAX(250, audio_interface_get_latency(s->audio_ctx)) : 250;

	pthread_mutex_lock(&p->locked.mtx);
	if (!p->s && s)
		p->s = s;
	if( passthrough_mode == 1 && s &&
		(p->mode1_phase_av_delay != s->av_delay ||
		 (p->mode1_phase_valid && !mode1_phase_matches_audio_l(p, s))) ) {
		// A user delay change or audio replacement establishes a new phase.
		// Never restore the previous output's phase after a seek or pause.
		p->mode1_phase_av_delay = s->av_delay;
		p->mode1_phase_valid = 0;
		p->mode1_phase_frozen = 0;
		p->mode1_resume_pending = 0;
		p->mode1_seek_pending = 0;
		p->mode1_sample_wall_ms = 0;
		if( p->mode1_resume_slew ) {
			p->mode1_resume_slew = 0;
			p->slew_active = 0;
		}
	}

	// The global requested speed can lead presentation by the entire audio queue.
	// Adopt the committed mapping, cadence and anchor together. Pending video
	// frames retain RST and are remapped each time the renderer peeks the queue.
	timeline_state_t timeline = timeline_snapshot();
	int speed_ratio_changed = timeline.speed != p->video_timeline.speed;
	int timeline_changed = timeline.speed != p->video_timeline.speed ||
		timeline.rst_anchor != p->video_timeline.rst_anchor ||
		timeline.ts_anchor != p->video_timeline.ts_anchor;
	float current_speed = timeline.speed;
	if (timeline_changed) {
		p->video_timeline = timeline;
		p->snap_origin_time = 0;
		p->snap_origin_epoch = INT_MIN;
	}
	int64_t now_ms = atime64();
	INT64 published_clock_ns = (passthrough_mode == 1 || passthrough_mode == 2) ?
		_get_monotonic_ns() : 0;
	int dt = time - p->venc_put_time;
	int64_t dr = p->venc_ref_time ? now_ms - p->venc_ref_time : 0;

	// Detect speed change (explicit discontinuity)
	int speed_changed = 0;
	if (timeline_changed || fabsf(current_speed - p->last_av_speed) > 0.001f) {
		speed_changed = 1;
		p->last_av_speed = current_speed;
		DBGSI serprintf("videosink_put_time: speed changed to %.2f\n", current_speed);
		p->grace_until_ms = now_ms + 1000;
	}

	// Detect seek epoch changes to force reanchor
	int epoch_changed = 0;
	int resume_started = 0;
	if (s) {
		if (s->seek_epoch != p->last_seek_epoch) {
			epoch_changed = 1;
			p->last_seek_epoch = s->seek_epoch;
		}
		if (s->audio_resume_pending && !p->last_audio_resume_pending) {
			resume_started = 1;
		}
		p->last_audio_resume_pending = s->audio_resume_pending;
	}
	// The writer consumes audio_resume_pending before write(), so its edge is
	// normally gone by the time put_time() publishes the accepted output. Keep
	// our own notification until a real post-resume clock reaches this sink.
	// A speed commit can overlap resume; it must not consume the pending
	// correction before the first accepted post-resume audio clock arrives.
	if( epoch_changed || passthrough_mode )
		p->pcm_resume_pending = 0;
	int pcm_resume = p->pcm_resume_pending && s && !s->paused &&
		!s->seek_paused && !s->audio_start_pending &&
		!s->audio_resume_pending &&
		__atomic_load_n( &s->audio_resume_write_committed, __ATOMIC_ACQUIRE ) &&
		s->audio && s->audio->valid && s->audio_time >= 0 && time >= 0;
	int pcm_latency_us = s ?
		s->pcm_playhead_latency_us : -1;
	// Only plain PCM without a presentation clock needs refill qualification.
	// Speed backends and calibrated clocks retain their existing resume policy.
	int sample_pcm_resume = pcm_write_clock && pcm_latency_us < 0 &&
		fabsf(current_speed - 1.0f) < 0.001f;
	if( p->pcm_resume_sample_stage &&
		(!pcm_resume || !sample_pcm_resume || speed_changed || epoch_changed ||
		 p->pause_armed || !pcm_resume_matches_audio_l(p, s)) )
		p->pcm_resume_sample_stage = 0;
	if( p->pcm_resume_calibration_active &&
		(!s || passthrough_mode || speed_changed || epoch_changed || s->paused ||
		 p->pause_armed || pcm_resume || !pcm_resume_matches_audio_l(p, s)) )
		p->pcm_resume_calibration_active = 0;

	int64_t expected = p->venc_put_time + dr;
	int64_t diff = time - expected;
	int64_t abs_diff = diff < 0 ? -diff : diff;
	int drift_threshold_ms = 200;
	int manual_hold_ms = 0;
	if( s && s->manual_audio_hold_pending_ms > 0 ) {
		// A manual negative A/V delay just inserted an intentional audio hold
		// (PCM silence). The next put_time sees that gap as grown dr; subtract it
		// so the gap is not mistaken for clock drift and reanchored away, which
		// would cancel the user delay.
		manual_hold_ms = s->manual_audio_hold_pending_ms;
		s->manual_audio_hold_pending_ms = 0;
	}
	int64_t dr_for_sync = dr - manual_hold_ms;
	if( dr_for_sync < 0 )
		dr_for_sync = 0;
	if( s && s->put_time_mode && !passthrough_mode ) {
		int frame_ms = (s->video && s->video->msPerFrame > 0) ?
			s->video->msPerFrame : 33;
		drift_threshold_ms = MAX( 160, frame_ms * 4 );
	}
	expected = p->venc_put_time + dr_for_sync;
	diff = time - expected;
	abs_diff = diff < 0 ? -diff : diff;
	int discontinuity = p->venc_put_time && abs_diff >= drift_threshold_ms;
	int reanchor_discontinuity = discontinuity;
	// Committing a PCM speed changes the RST-to-TS mapping, not the rate of
	// TS against wall time. Replacing a valid wall anchor with a bursty audio
	// observation here introduces a pause/catch-up on each step of a ramp.
	// Keep lifecycle transitions and missing/static anchors on the reset path.
	int continuous_speed_commit = speed_changed && s && s->put_time_mode &&
		!passthrough_mode && s->audio && s->audio->valid &&
		s->audio_time >= 0 && time >= 0 &&
		p->render_offset_ns != -1 && p->render_offset_from_audio &&
		!epoch_changed && !p->pending_seek_reanchor &&
		!s->paused && !s->seek_paused && !p->pause_armed &&
		!s->audio_start_pending && !s->audio_resume_pending &&
		!p->pcm_resume_pending && !resume_started;
	int smooth_burst_mode = s && s->put_time_mode &&
		(!passthrough_mode || passthrough_mode >= 2) &&
		(!speed_changed || continuous_speed_commit);
	if( discontinuity && smooth_burst_mode ) {
		int frame_ms = (s->video && s->video->msPerFrame > 0) ?
			s->video->msPerFrame : 33;
		int hard_drift_ms = (passthrough_mode >= 2) ?
			MAX( 1500, frame_ms * 16 ) : MAX( 350, frame_ms * 8 );
		// PCM and mode-2 passthrough heard time can legitimately move in write
		// bursts while the physical sink clock remains continuous.  Keep the
		// existing scheduler anchor unless this is hard drift.
		reanchor_discontinuity = (abs_diff >= hard_drift_ms);
	}
	if( discontinuity ) {
		if( passthrough_mode ) {
			if( !smooth_burst_mode || reanchor_discontinuity ) {
				p->grace_until_ms = now_ms + 1000;
			}
		} else if( reanchor_discontinuity && !speed_changed ) {
			p->grace_until_ms = 0;
		}
	}

	if( !pcm_resume && !speed_changed && !discontinuity && p->venc_put_time && time < p->venc_put_time ) {
		time = p->venc_put_time;
		diff = time - expected;
		abs_diff = diff < 0 ? -diff : diff;
	}

	if( !p->venc_put_time ) {
		p->grace_until_ms = now_ms + 1000;
	}
	int in_grace = (p->grace_until_ms > 0 && now_ms < p->grace_until_ms);

	// Zero is a valid first heard timestamp. Mode 1 publishes its renderer
	// anchor here, so do not replace that anchor on the next IEC burst at 0ms.
	int no_sched_anchor = (p->sched_start_mono_ns == 0 ||
		(passthrough_mode != 1 && p->sched_start_off_ns == 0));
	// A retained PCM queue already has a wall anchor shifted by the pause.
	// Keep it through the first clock publication too: the resume write is
	// acknowledged just after that call, so treating it as hard drift would
	// destroy the anchor before the one-shot resume correction can use it.
	int preserve_pcm_resume_anchor = p->pcm_resume_pending && s &&
		preserve_output && !passthrough_mode && !epoch_changed && !speed_changed &&
		!s->seek_paused && !s->audio_start_pending && !p->pending_seek_reanchor &&
		p->render_offset_ns != -1 && p->render_offset_from_audio && !no_sched_anchor;
	INT64 pcm_resume_target_ns = 0;
	if( pcm_resume && preserve_pcm_resume_anchor && sample_pcm_resume ) {
		p->pcm_resume_audio_generation = s->audio_lifecycle_generation;
		p->pcm_resume_epoch = s->seek_epoch;
		p->pcm_resume_av_delay = s->av_delay;
		p->pcm_resume_timeline = p->video_timeline;
		int ready = pcm_resume_write_target_l(p, time, _get_monotonic_ns(),
			&pcm_resume_target_ns);
		if( ready <= 0 ) {
			pcm_resume = 0;
			if( ready < 0 ) {
				p->pcm_resume_pending = 0;
				DBGSI serprintf("android_sync: PCM resume clock unsettled; keeping shifted anchor\n");
			}
		}
	}
	if( pcm_resume && preserve_pcm_resume_anchor ) {
		int manual_hold_ts = MAX(0, s->manual_audio_delay_applied_ms);
		if( audio_interface_is_audio_speed_enabled() &&
			!audio_interface_is_using_atempo() ) {
			manual_hold_ts = (int)(manual_hold_ts * p->video_timeline.inv_speed);
		}
		INT64 target = (sample_pcm_resume ? pcm_resume_target_ns :
			_get_monotonic_ns() - (INT64)time * 1000000LL) -
			(INT64)manual_hold_ts * 1000000LL;
		INT64 correction = target - p->render_offset_ns;
		// Correct a bounded resume phase once per distinct video frame.
		// Large discontinuities still use the hard reset.
		if( llabs(correction) <= 350000000LL ) {
			p->target_offset_ns = llabs(correction) > 8000000LL ? target : p->render_offset_ns;
			p->slew_active = p->target_offset_ns != p->render_offset_ns;
			p->pcm_startup_slew = p->slew_active;
			p->pcm_seek_startup_slew = 0;
			p->pcm_resume_slew = p->slew_active;
			p->pcm_resume_audio_generation = s->audio_lifecycle_generation;
			p->pcm_resume_epoch = s->seek_epoch;
			p->pcm_resume_av_delay = s->av_delay;
			p->pcm_resume_timeline = p->video_timeline;
			p->pcm_resume_calibration_us = pcm_latency_us;
			p->pcm_resume_calibration_active = pcm_latency_us >= 0 &&
				fabsf(current_speed - 1.0f) < 0.001f;
			p->pcm_startup_slew_frame_handle = NULL;
			p->pcm_startup_slew_frame_time = INT_MIN;
			p->pcm_startup_slew_frame_epoch = INT_MIN;
			p->pending_reanchor = 0;
			p->pcm_resume_pending = 0;
			p->render_generation++;
			DBGSI serprintf("android_sync: PCM resume slew heard=%d correction=%lldus offset=%lld target=%lld epoch=%d\n",
				time, (long long)(correction / 1000), (long long)p->render_offset_ns,
				(long long)p->target_offset_ns, s->seek_epoch);
		} else {
			preserve_pcm_resume_anchor = 0;
		}
	}
	// sfdec2_android_sync_on_pause() already shifts a valid compressed render
	// offset by the paused wall duration. Reanchoring it again from the
	// submitted-frontier heard clock can discard the established device/route
	// phase when that frontier is ahead of physical presentation. Missing
	// anchors and real discontinuities still take the normal reanchor path.
	int preserve_mode1_resume_anchor = passthrough_mode == 1 && preserve_output && s &&
		p->render_offset_ns != -1 && p->render_offset_from_audio && !no_sched_anchor &&
		!epoch_changed && !speed_changed && !p->pending_seek_reanchor &&
		!s->seek_paused && !s->audio_start_pending;
	int resume_reanchor = pcm_resume || (resume_started && !p->pcm_resume_pending &&
		!preserve_mode1_resume_anchor &&
		(passthrough_mode < 2 || p->render_offset_ns == -1));
	int preserve_speed_anchor = continuous_speed_commit &&
		!reanchor_discontinuity && !no_sched_anchor && !resume_reanchor;
	int allow_reanchor = (speed_changed && !preserve_speed_anchor) ||
		reanchor_discontinuity || no_sched_anchor || epoch_changed || resume_reanchor;
	INT64 startup_target_ns = 0;
	INT64 startup_offset_ns = p->render_offset_ns;
	int preserve_pcm_startup_anchor = allow_reanchor &&
		pcm_startup_anchor_target_l(p, s, passthrough_mode, time,
			speed_changed || reanchor_discontinuity || resume_started || pcm_resume,
			_get_monotonic_ns(), &startup_target_ns);
	if( preserve_pcm_resume_anchor )
		allow_reanchor = 0;
	if( in_grace && !speed_changed && !discontinuity && !no_sched_anchor &&
		!epoch_changed && !resume_reanchor ) {
		allow_reanchor = 0;
	}
	// Per-publication tracing is verbose and runs under the renderer mutex.
	DBGSI2 serprintf(
		"put_time_calc: req=%d now=%lld old_put=%d old_ref=%lld dt=%d dr=%lld expected=%lld diff=%lld abs=%lld thresh=%d streak=%d speed=%.3f speed_changed=%d disc=%d reanchor_disc=%d grace=%d no_sched=%d resume=%d allow_reanchor=%d\n",
		time,
		(long long)now_ms,
		p->venc_put_time,
		(long long)p->venc_ref_time,
		dt,
		(long long)dr,
		(long long)expected,
		(long long)diff,
		(long long)abs_diff,
		drift_threshold_ms,
		p->pcm_drift.samples,
		current_speed,
		speed_changed,
		discontinuity,
		reanchor_discontinuity,
		in_grace,
		no_sched_anchor,
		resume_started || pcm_resume,
		allow_reanchor);
	p->venc_put_time = time;
	p->venc_ref_time = now_ms;
	// A preserved wall anchor still has a new timestamp map/cadence. Invalidate
	// renderer calculations made while its queue lock was temporarily dropped.
	if (timeline_changed || allow_reanchor) {
		p->pcm_startup_fast_owned = 0;
		p->pcm_seek_startup_slew = 0;
		p->render_generation++;
	}
	if (preserve_speed_anchor) {
		p->speed_cadence.enabled = 1;
		if (speed_ratio_changed)
			p->speed_cadence.short_lookahead = 1;
		DBGSI serprintf("android_sync: speed commit preserves clock speed=%.3f offset=%lld sample_diff=%lld epoch=%d\n",
			current_speed, (long long)p->render_offset_ns, (long long)diff,
			s->seek_epoch);
	}
	if (allow_reanchor) {
		p->pcm_resume_sample_stage = 0;
		p->pcm_resume_calibration_active = 0;
		speed_cadence_reset(&p->speed_cadence);
		// Rebuild all absolute seek anchors as before. Keep only a matching
		// output's relative phase until the new queue has refilled; otherwise
		// whichever IEC burst the renderer first sees becomes a lasting bias.
		int keep_mode1_phase = passthrough_mode == 1 && p->mode1_seek_pending &&
			p->mode1_phase_valid && !speed_changed && !reanchor_discontinuity;
		p->mode1_phase_valid = keep_mode1_phase;
		p->mode1_phase_frozen = keep_mode1_phase;
		p->mode1_resume_pending = keep_mode1_phase;
		p->mode1_seek_pending = keep_mode1_phase;
		p->mode1_resume_slew = 0;
		p->mode1_sample_wall_ms = 0;
		p->pcm_resume_slew = 0;
		if( epoch_changed ) {
			p->pending_seek_reanchor = 1;
		}
		p->sched_start_off_ns  = (INT64)time * 1000000LL;
		p->sched_start_mono_ns = _get_monotonic_ns();
		p->sched_last_off_ns   = p->sched_start_off_ns;
		p->sched_last_mono_ns  = p->sched_start_mono_ns;
		p->sched_late          = 0;
		p->sched_debt_ns       = 0;
		p->render_offset_ns    = -1; // Re-anchor lifecycle events, hard drift and speed changes without a valid clock.
		p->render_offset_from_audio = 0;
		p->pending_reanchor    = 1;
		if (preserve_pcm_startup_anchor) {
			// Initialize scheduler bookkeeping, but do not move deadlines that
			// are already queued on this audio epoch. Repay the phase once per
			// distinct frame using the existing PCM startup slew.
			p->render_offset_ns = startup_offset_ns;
			p->render_offset_from_audio = 1;
			p->target_offset_ns = startup_target_ns;
			p->slew_active = startup_target_ns != startup_offset_ns;
			p->pcm_startup_slew = p->slew_active;
			p->pcm_seek_startup_slew = 0;
			p->pcm_startup_slew_frame_handle = NULL;
			p->pcm_startup_slew_frame_time = INT_MIN;
			p->pcm_startup_slew_frame_epoch = INT_MIN;
			p->pending_reanchor = 0;
			p->pending_seek_reanchor = 0;
			DBGSI serprintf("android_sync: PCM first clock slew heard=%d correction=%lldus epoch=%d\n",
				time, (long long)((startup_target_ns - startup_offset_ns) / 1000), s->seek_epoch);
		}
		if( pcm_resume ) {
			// Use this clock sample and its wall reference as one pair. Merely
			// adding paused wall time assumes AudioTrack froze at exactly the
			// same instant as video; small differences accumulate on each pause.
			// Silence inserted for negative user delay deliberately leaves video
			// ahead of heard audio. Preserve that phase instead of inserting it
			// again or cancelling it by aligning both clocks to zero offset.
			int manual_hold_ts = MAX(0, s->manual_audio_delay_applied_ms);
			if( audio_interface_is_audio_speed_enabled() &&
				!audio_interface_is_using_atempo() ) {
				manual_hold_ts = (int)(manual_hold_ts * p->video_timeline.inv_speed);
			}
			p->render_offset_ns = p->sched_start_mono_ns -
				((INT64)time + manual_hold_ts) * 1000000LL;
			p->render_offset_from_audio = 1;
			p->target_offset_ns = p->render_offset_ns;
			p->slew_active = 0;
			p->pcm_startup_slew = 0;
			p->pcm_seek_startup_slew = 0;
			p->pcm_resume_slew = 0;
			p->pending_reanchor = 0;
			p->pcm_resume_pending = 0;
			DBGSI serprintf("android_sync: PCM resume anchor heard=%d manual_hold=%d offset=%lld epoch=%d\n",
				time, manual_hold_ts, (long long)p->render_offset_ns, s->seek_epoch);
		}
		if( s && time >= 0 && !s->paused && !s->seek_paused &&
			(passthrough_mode == 1 ||
			 (passthrough_mode == 2 && !libavos_get_ac3_recoding_enabled() &&
			  p->pending_seek_reanchor &&
			  s->play_n_video_frames <= 0 && !s->seek_video_target_pending &&
			  s->seek_video_ready_ts != STREAM_NO_PTS_VALUE)) ) {
			// Publish the renderer anchor with the first clock sample, under
			// the same lock. Deferring this to videosink_thread lets an arbitrary
			// number of compressed refill bursts advance heard time before it anchors.
			// That race changes the learned startup phase and forces a large
			// compensating slew after seek. Use this sample's wall timestamp,
			// not the later time at which the renderer happens to run.
			// atime64 may have a process-relative origin; render deadlines
			// must use the absolute CLOCK_MONOTONIC domain sampled above.
			p->render_offset_ns = published_clock_ns - (INT64)time * 1000000LL;
			p->render_offset_from_audio = 1;
			p->target_offset_ns = p->render_offset_ns;
			p->slew_active = 0;
			p->pcm_startup_slew = 0;
			p->pcm_seek_startup_slew = 0;
			p->mode2_dynamic_slew = 0;
			p->mode2_dynamic_fast_slew = 0;
			p->mode2_dynamic_settle_frames = 0;
			p->last_mode2_dynamic_active = 0;
			p->pending_reanchor = 0;
			p->pending_seek_reanchor = 0;
			DBGSI serprintf_record("android_sync: mode%d published anchor heard=%d wall_ns=%lld offset=%lld epoch=%d\n",
				passthrough_mode, time, (long long)published_clock_ns,
				(long long)p->render_offset_ns, s->seek_epoch);
		}
		DBGSI serprintf("videosink_put_time: reset sched and render anchors at time=%d, diff=%lld (speed_changed=%d disc=%d no_sched=%d resume=%d)\n",
			time, (long long)diff, speed_changed, discontinuity, no_sched_anchor, resume_started || pcm_resume);
	}

	// Commit-only publications have no paired calibration. Preserve the last
	// baseline across them; ordinary missing/DAC samples invalidate it. Metadata
	// is valid at every software speed, even though learning happens only at 1x.
	if (!speed_changed || pcm_latency_us >= 0) {
		INT64 delta = speed_cadence_calibration(&p->speed_cadence,
			!passthrough_mode && s && !s->paused && !s->seek_paused &&
			!p->pcm_resume_calibration_active && p->render_offset_from_audio &&
			!p->pending_reanchor && !p->pending_seek_reanchor ? pcm_latency_us : -1,
			s ? s->audio_lifecycle_generation : 0, s ? s->av_delay : 0);
		if (delta) {
			p->render_offset_ns += delta;
			p->target_offset_ns += delta;
			p->render_generation++;
			DBGSI serprintf("android_sync: PCM speed calibration delta=%lldus latency=%dus speed=%.3f\n",
				(long long)(delta / 1000), pcm_latency_us, current_speed);
		}
	}
	pcm_resume_calibration_observe_l(p, pcm_latency_us);

	// Only reconcile the first hardware clock on a continuous timeline. A
	// preserved wall anchor is useful for cadence, but its unfinished startup
	// target belongs to the old write clock and cannot remain authoritative.
	int at_handoff_allowed = at_clock_active && s->put_time_mode &&
		s->audio && s->audio->valid && s->audio_time >= 0 && time >= 0 &&
		!s->paused && !s->paused_internal && !s->seek_paused &&
		!s->audio_start_pending && !s->audio_resume_pending && !s->audio_reconfiguring &&
		!s->play_n_video_frames && !s->av_delay &&
		!manual_hold_ms && !s->manual_audio_delay_applied_ms &&
		!epoch_changed && !resume_started && !pcm_resume && !allow_reanchor &&
		!p->pause_armed && !p->pcm_resume_pending && !p->pcm_resume_slew &&
		!p->pcm_resume_calibration_active && !p->pending_seek_reanchor &&
		(!p->pending_reanchor || p->pcm_startup_slew) &&
		(!p->slew_active || p->pcm_startup_slew) &&
		p->render_offset_ns != -1 && p->render_offset_from_audio;
	if (!at_handoff_allowed && p->at_clock_handoff_pending) {
		DBGSI serprintf("android_sync: AudioTrack clock handoff cancelled (lifecycle/clock ownership)\n");
		p->at_clock_handoff_pending = 0;
	}
	if (at_handoff_allowed && !p->at_clock_active && preserve_speed_anchor) {
		p->at_clock_handoff_pending = 1;
		p->at_clock_handoff.samples = 0;
		p->at_clock_handoff_deadline_ns = _get_monotonic_ns() + 3000000000LL;
		DBGSI serprintf("android_sync: AudioTrack clock handoff armed epoch=%d timeout=3000ms\n", s->seek_epoch);
		if (p->pcm_startup_slew) {
			p->target_offset_ns = p->render_offset_ns;
			p->slew_active = 0;
			p->pcm_startup_slew = 0;
			p->pcm_seek_startup_slew = 0;
			p->pending_reanchor = 0;
			p->render_generation++;
		}
	}
	// The epoch is armed before the hardware setter and timeline commit. An
	// intervening audio publication must not consume its rising edge. Lifecycle
	// anchors already adopt the new clock and need no later handoff.
	if (!at_clock_active || speed_changed || allow_reanchor || epoch_changed || resume_started)
		p->at_clock_active = at_clock_active;
	// Commit publications carry the checkpoint sampled before the hardware
	// setter. Only ordinary audio publications supply fresh heard-time evidence.
	INT64 at_handoff_now_ns = p->at_clock_handoff_pending ? _get_monotonic_ns() : 0;
	if (p->at_clock_handoff_pending &&
		(!speed_changed || at_handoff_now_ns >= p->at_clock_handoff_deadline_ns)) {
		INT64 target_ns;
		const char *reason;
		int result = audiotrack_handoff_observe(&p->at_clock_handoff,
			at_handoff_now_ns, time, p->render_offset_ns,
			p->at_clock_handoff_deadline_ns, &target_ns, &reason);
		if (reason) {
			DBGSI serprintf("android_sync: AudioTrack clock handoff %s reason=%s remaining=%lldms epoch=%d\n",
				result < 0 ? "cancelled" : "retry", reason,
				(long long)MAX(0LL, (p->at_clock_handoff_deadline_ns - at_handoff_now_ns) / 1000000LL),
				s->seek_epoch);
		}
		if (result)
			p->at_clock_handoff_pending = 0;
		if (result > 0 && llabs(target_ns - p->render_offset_ns) <= 8000000LL) {
			DBGSI serprintf("android_sync: AudioTrack clock handoff complete within deadband epoch=%d\n", s->seek_epoch);
		}
		if (result > 0 && llabs(target_ns - p->render_offset_ns) > 8000000LL) {
			p->target_offset_ns = target_ns;
			p->slew_active = 1;
			p->pcm_startup_slew = 1;
			p->pcm_seek_startup_slew = 0;
			p->pcm_startup_slew_frame_handle = NULL;
			p->pcm_startup_slew_frame_time = INT_MIN;
			p->pcm_startup_slew_frame_epoch = INT_MIN;
			p->render_generation++;
			DBGSI serprintf("android_sync: AudioTrack clock handoff slew correction=%lldus epoch=%d\n",
				(long long)((target_ns - p->render_offset_ns) / 1000), s->seek_epoch);
		}
	}

	// Lifecycle recovery, manual delay and speed-boundary cadence own their
	// anchors. Only qualify an otherwise idle PCM anchor, then reuse the
	// existing once-per-frame bounded startup slew without a hard reanchor.
	// Requested and committed speeds may match during a rapid round trip
	// while the sink still holds samples from an intermediate tempo.
	int drift_speed_settled = s && !speed_changed && !s->atempo_commit_count &&
		fabsf(requested_speed - current_speed) < 0.001f;
	int pcm_drift_context_eligible = !passthrough_mode && s && s->put_time_mode &&
		s->audio && s->audio->valid && s->audio_time >= 0 && time >= 0 &&
		!s->paused && !s->paused_internal && !s->seek_paused &&
		!s->audio_reconfiguring && !s->audio_start_pending &&
		!s->audio_resume_pending && s->play_n_video_frames == 0 &&
		!s->av_delay && !manual_hold_ms && !s->manual_audio_delay_applied_ms &&
		drift_speed_settled && !epoch_changed && !resume_started && !pcm_resume &&
		!in_grace && !allow_reanchor && !p->pause_armed && !p->pcm_resume_pending &&
		!p->pcm_resume_calibration_active && !p->pending_reanchor &&
		!p->pending_seek_reanchor && !p->at_clock_handoff_pending &&
		p->render_offset_ns != -1 && p->render_offset_from_audio &&
		p->speed_cadence.correction_ns == 0;
	int pcm_drift_eligible = pcm_drift_context_eligible && !p->slew_active;
	int pcm_history_slew = p->slew_active && p->pcm_startup_slew &&
		!p->pcm_resume_slew && !p->pcm_seek_startup_slew &&
		p->pcm_drift_history.recovery_owned &&
		p->target_offset_ns == p->pcm_drift_history.recovery_target_ns;
	INT64 drift_target_ns;
	int frame_ms = s && s->video && s->video->msPerFrame > 0 ? s->video->msPerFrame : 33;
	INT64 drift_now_ns = _get_monotonic_ns();
	INT64 drift_gap_ns = p->pcm_drift_history.last_ns ?
		drift_now_ns - p->pcm_drift_history.last_ns : 0;
	const char *drift_event;
	// At a settled software tempo the ledger TS already scales media time to
	// wall time. Seek, rate transitions and calibrated output keep their policies.
	int fractional_atempo = pcm_drift_context_eligible && fabsf(current_speed - 1.0f) >= 0.001f &&
		s->audio_filter_atempo && s->atempo_ledger_active && !s->atempo_ledger_lat_valid &&
		audio_interface_is_audio_speed_enabled() && audio_interface_is_using_atempo();
	int owned_slew = pcm_history_slew && p->render_offset_ns == p->pcm_drift_history.offset_ns;
	int fractional_slew = owned_slew && p->pcm_drift_history.fractional_slew;
	int accumulated_drift = pcm_drift_history_observe(&p->pcm_drift_history,
		pcm_drift_context_eligible && (!p->slew_active || pcm_history_slew) &&
			(fabsf(current_speed - 1.0f) < 0.001f || fractional_atempo), fractional_atempo, pcm_history_slew,
		drift_now_ns, time, p->render_offset_ns, s ? s->seek_epoch : 0,
		s ? s->audio_lifecycle_generation : 0, drift_threshold_ms, &drift_target_ns, &drift_event);
	if ((owned_slew && !drift_speed_settled) ||
		(fractional_slew && (!fractional_atempo || !p->pcm_drift_history.recovery_owned))) {
		// A speed or clock handoff owns future deadlines. Keep the offset
		// already applied, and retire only this observer's outstanding target.
		p->target_offset_ns = p->render_offset_ns;
		p->slew_active = 0;
		p->pcm_startup_slew = 0;
		pcm_history_slew = 0;
		p->render_generation++;
	}
	if (drift_event) DBGSI {
		int phase_valid = time >= 0 && p->render_offset_ns != -1 && p->render_offset_from_audio;
		INT64 phase_ms = phase_valid ?
			(drift_now_ns - (INT64)time * NSEC_PER_MSEC - p->render_offset_ns) / NSEC_PER_MSEC : 0;
		serprintf("android_sync: PCM drift evidence event=%s gap_ms=%lld phase_valid=%d phase_ms=%lld phase_rejected=%d healthy=%d owned=%d correcting=%d epoch=%d generation=%u context=%d speed=%.3f\n",
			drift_event, (long long)(drift_gap_ns / NSEC_PER_MSEC),
			phase_valid, (long long)phase_ms, p->pcm_drift_history.phase_rejected,
			p->pcm_drift_history.healthy, p->pcm_drift_history.recovery_owned,
			pcm_history_slew, s ? s->seek_epoch : 0,
			s ? s->audio_lifecycle_generation : 0, pcm_drift_context_eligible, current_speed);
	}
	int single_step_drift = pcm_drift_observe(&p->pcm_drift, pcm_drift_eligible, diff,
		drift_now_ns, time, p->render_offset_ns, drift_threshold_ms,
		MAX(350, frame_ms * 8), &drift_target_ns);
	if (single_step_drift || accumulated_drift) {
		// A qualified single-step correction may win over the accumulated path.
		// Follow its target too, but only if the same healthy playback witness exists.
		if (p->pcm_drift_history.healthy) {
			p->pcm_drift_history.recovery_owned = 1;
			p->pcm_drift_history.fractional_slew = fractional_atempo && !single_step_drift;
			p->pcm_drift_history.recovery_target_ns = drift_target_ns;
			p->pcm_drift_history.window.samples = 0;
		}
		p->target_offset_ns = drift_target_ns;
		p->slew_active = 1;
		p->pcm_startup_slew = 1;
		p->pcm_seek_startup_slew = 0;
		p->pcm_resume_slew = 0;
		p->pcm_startup_slew_frame_handle = NULL;
		p->pcm_startup_slew_frame_time = INT_MIN;
		p->pcm_startup_slew_frame_epoch = INT_MIN;
		p->render_generation++;
		DBGSI serprintf("android_sync: PCM persistent drift slew correction=%lldus epoch=%d\n",
			(long long)((drift_target_ns - p->render_offset_ns) / 1000), s->seek_epoch);
	}

	if( passthrough_mode == 1 && preserve_output && s && !s->paused &&
		!s->seek_paused && !s->audio_start_pending && !s->audio_resume_pending &&
		!s->video_hold_for_resume_audio && !p->pending_seek_reanchor &&
		p->render_offset_ns != -1 && p->render_offset_from_audio &&
		!p->pending_reanchor && time >= 0 ) {
		if( !p->mode1_phase_valid ) {
			pthread_mutex_lock(&s->audio_lifecycle_mutex);
			p->mode1_phase_audio_generation = s->audio_lifecycle_generation;
			pthread_mutex_unlock(&s->audio_lifecycle_mutex);
		}
		mode1_resume_observe_l(p, time, now_ms, mode1_window_ms);
	}

	if (timeline_changed || (allow_reanchor && passthrough_mode == 1))
		pthread_cond_broadcast(&p->locked.cond);
DBGSI2 serprintf("[[put %8d|%4d|%4lld]]", time, dt, (long long)dr );
	pthread_mutex_unlock(&p->locked.mtx);
	return 0;
}

// Zero the scheduler anchors so the next put_time() call sees no_sched_anchor=1
// and is forced to reanchor even if the heard timestamp hasn't changed.
// Used by the post-seek converge path when the normal put_time() would be a no-op.
void sfdec2_refresh_sched_anchor_locked( STREAM *s )
{
	if( !s || !s->video_sink || !s->video_sink->is_open || !s->video_sink->priv )
		return;
	if( !s->video_sink->name || strcmp( s->video_sink->name, "sfdec2" ) != 0 )
		return;
	priv_t *p = (priv_t*) s->video_sink->priv;
	pthread_mutex_lock(&p->locked.mtx);
	p->s = (STREAM*)s->video_sink->ctx;
	p->sched_start_off_ns  = 0;
	p->sched_start_mono_ns = 0;
	p->sched_last_off_ns   = 0;
	p->sched_last_mono_ns  = 0;
	p->sched_late          = 0;
	p->sched_debt_ns       = 0;
	pthread_mutex_unlock(&p->locked.mtx);
}

static int sfdec2_request_pcm_startup_correction_locked( STREAM *s, int heard_ts, INT64 sample_ns )
{
	if( !s || !s->video_sink || !s->video_sink->priv )
		return 0;
	if( !s->video_sink->name || strcmp( s->video_sink->name, "sfdec2" ) != 0 )
		return 1;
	priv_t *p = (priv_t*)s->video_sink->priv;
	pthread_mutex_lock(&p->locked.mtx);
	if( sample_ns ) {
		INT64 age_ns = _get_monotonic_ns() - sample_ns;
		if( heard_ts < 0 || age_ns < 0 || age_ns > 100000000LL ||
			s->paused || s->paused_internal || s->seek_paused ||
			s->audio_start_pending || s->audio_resume_pending || s->audio_reconfiguring ||
			s->atempo_commit_count || p->pending_seek_reanchor ||
			p->pause_armed || p->pcm_resume_pending ||
			s->pcm_startup_correction_seek_epoch != s->seek_epoch ||
			s->pcm_startup_correction_speed_epoch != s->audio_speed_diag_epoch ) {
			pthread_mutex_unlock(&p->locked.mtx);
			return 0;
		}
	}
	if( p->render_offset_ns != -1 && p->render_offset_from_audio ) {
		// Software PCM supplies a paired wall/heard sample. Do not replace it
		// with venc_put_time, which may still be clamped to an older clock.
		p->pcm_startup_fast_owned = 0;
		p->pending_reanchor = sample_ns ? 0 : 1;
		p->pcm_resume_sample_stage = 0;
		p->pcm_resume_calibration_active = 0;
		p->pcm_startup_slew = 1;
		p->pcm_seek_startup_slew = 0;
		p->pcm_resume_slew = 0;
		p->pcm_startup_slew_frame_handle = NULL;
		p->pcm_startup_slew_frame_time = INT_MIN;
		p->pcm_startup_slew_frame_epoch = INT_MIN;
		if( sample_ns ) {
			// A qualified, fixed post-seek target can repay a larger residual
			// without chasing codec-block jitter. Speed transitions retain the
			// conservative startup policy; resume owns its separate correction.
			// Epoch 1 is initial positioning, not an established seek.
			p->pcm_seek_startup_slew = s->seek_epoch > 1 &&
				p->pcm_seek_startup_speed_epoch == s->audio_speed_diag_epoch &&
				s->video_speed_num > 0 && s->video_speed_num == s->video_speed_den;
			p->target_offset_ns = sample_ns - (INT64)heard_ts * 1000000LL;
			if( llabs(p->target_offset_ns - p->render_offset_ns) <= 8000000LL ) {
				p->target_offset_ns = p->render_offset_ns;
				p->pcm_startup_slew = 0;
				p->pcm_seek_startup_slew = 0;
			}
			p->slew_active = p->target_offset_ns != p->render_offset_ns;
			// Invalidate a renderer calculation that dropped this mutex while
			// the qualified target was being installed.
			p->render_generation++;
			// Only the initial, settled 1x qualified pair may accelerate while
			// frames are already unrenderable. Keep seek/resume/speed policies.
			INT64 correction_ns = p->target_offset_ns - p->render_offset_ns;
			p->pcm_startup_fast_owned = !p->pcm_startup_fast_blocked && s->seek_epoch == 1 &&
				s->audio_speed_diag_epoch == p->pcm_seek_startup_speed_epoch &&
				s->video_speed_num > 0 && s->video_speed_num == s->video_speed_den &&
				correction_ns > 0 && correction_ns <= 750000000LL;
			p->pcm_startup_fast_epoch = s->seek_epoch;
			p->pcm_startup_fast_speed_epoch = s->audio_speed_diag_epoch;
			p->pcm_startup_fast_audio_generation = s->audio_lifecycle_generation;
			p->pcm_startup_fast_render_generation = p->render_generation;
			p->pcm_startup_fast_offset_ns = p->render_offset_ns;
			p->pcm_startup_fast_target_ns = p->target_offset_ns;
			DBGSI serprintf("android_sync: PCM startup qualified target heard=%d target=%lld\n",
				heard_ts, (long long)p->target_offset_ns);
		}
		pthread_cond_broadcast(&p->locked.cond);
		DBGSI serprintf("android_sync: PCM startup correction armed offset=%lld\n",
			(long long)p->render_offset_ns);
	} else {
		DBGSI serprintf("android_sync: PCM startup correction already covered by pending anchor offset=%lld from_audio=%d\n",
			(long long)p->render_offset_ns, p->render_offset_from_audio);
	}
	pthread_mutex_unlock(&p->locked.mtx);
	return 1;
}

static int videosink_get_time( STREAM_SINK_VIDEO *sink )
{
	priv_t *p = (priv_t *) sink->priv;
	int time;

	pthread_mutex_lock(&p->locked.mtx);
	time = _get_time_l( p );
	pthread_mutex_unlock(&p->locked.mtx);
	return time;
}

static int videosink_clear(STREAM_SINK_VIDEO *sink)
{
	return 0;
}

static int videosink_resize(STREAM_SINK_VIDEO *sink, VIDEO_PROPERTIES *video)
{
	return 0;
}

static STREAM_SINK_VIDEO *videosink_new(priv_t *p)
{
	STREAM_SINK_VIDEO *sink = (STREAM_SINK_VIDEO *) acalloc(1, sizeof(STREAM_SINK_VIDEO));

	if (!sink)
		goto err;

	sink->name      = "sfdec2";
	sink->open	= videosink_open;
	sink->close	= videosink_close;
	sink->delete	= videosink_delete;
	sink->put	= videosink_put;
	sink->get	= videosink_get;
	sink->flush	= videosink_flush_and_enqueue;
	sink->end	= videosink_end;
	sink->drained = videosink_drained;
	sink->syncable	= videosink_syncable;
	sink->get_frame = videosink_get_frame;
	sink->get_time	= videosink_get_time;
	sink->put_time	= videosink_put_time;
	sink->clear	= videosink_clear;
	sink->resize	= videosink_resize;

	sink->primary	= STREAM_SINK_DEFAULT_SCREEN;

	sink->allocates_frames = 1;

	sink->priv = p;

	return sink;
err:
	if (sink)
		afree(sink);
	return NULL;
}

static int videodec_get_error(priv_t *p)
{
	int error;

	pthread_mutex_lock(&p->locked.mtx);
	error = p->locked.error;
	pthread_mutex_unlock(&p->locked.mtx);
	return error;
}

static void videodec_check_startup_l(priv_t *p, int accepted, int blocked, int draining)
{
	STREAM *s = p->dec->ctx;
	int active = s && !s->paused && !s->paused_internal && !s->seek_paused &&
		!s->play_n_video_frames && p->locked.run && !p->locked.error &&
		!has_state_l(p, THREAD_STATE_FLUSHING);
	if (video_startup_watchdog_step(&p->startup_watchdog, atime64(),
	                               accepted, blocked, draining, active)) {
		CLOG("no decoded frame after 10s of active input/draining; retry decoder");
		p->locked.error = 1;
		pthread_cond_broadcast(&p->locked.cond);
	}
}

static int frame_release(sfdec_t *sfdec, VIDEO_FRAME *f)
{
	if (f->android_handle) {
DBGCV3 CLOG("release f(%d) %p ->", f->index, f->android_handle);
		int ret = sfdec_buf_release(sfdec, (sfbuf_t *)f->android_handle);
		f->android_handle = NULL;
DBGCV3 CLOG("release <-");
		return ret;
	}
	return 0;
}

static void frame_discard_after_flush(sfdec_t *sfdec, VIDEO_FRAME *f)
{
	if (f->android_handle) {
		sfdec_buf_discard(sfdec, (sfbuf_t *)f->android_handle);
		f->android_handle = NULL;
	}
}

// A peek does not own the frame. Every unlocked query/wait must revalidate
// before using it, even if a complete flush began and ended while unlocked.
// Caller holds p->locked.mtx; generation also detects reuse of the same frame.
static int videosink_frame_current_l(priv_t *p, STREAM *s, VIDEO_FRAME *f,
	unsigned int generation)
{
	return p->locked.run && !p->locked.error &&
		!has_state_l(p, THREAD_STATE_FLUSHING) &&
		p->render_generation == generation &&
		f && frame_q_peek(&p->locked.venc_q) == f && f->android_handle &&
		(!s || f->epoch == s->seek_epoch);
}

// Called before scheduling any post-seek frame. 1 requests a timed retry,
// 2 discards obsolete preroll through the normal buffer-release path.
static int mode2_seek_startup_l(priv_t *p, STREAM *s, VIDEO_FRAME *f,
	int passthrough, INT64 now_ns)
{
	if( !s || s->seek_epoch <= 1 || s->seek_paused || s->play_n_video_frames > 0 ) {
		p->mode2_seek_preroll = 0;
		return 0;
	}
	int64_t now_ms = now_ns / NSEC_PER_MSEC;
	if( p->mode2_seek_start_epoch != s->seek_epoch ) {
		p->mode2_seek_start_epoch = s->seek_epoch;
		p->mode2_seek_audio_generation = s->audio_lifecycle_generation;
		p->mode2_seek_wait_start_ms = now_ms;
		p->mode2_seek_wait_until_ms = now_ms + 1500;
		p->mode2_seek_preroll = 0;
	}
	if( passthrough != 2 || libavos_get_ac3_recoding_enabled() ||
		s->paused || s->paused_internal || s->av_delay ||
		p->mode2_seek_audio_generation != s->audio_lifecycle_generation ) {
		p->mode2_seek_wait_until_ms = 0;
		p->mode2_seek_preroll = 0;
		return 0;
	}
	if( p->mode2_seek_wait_until_ms ) {
		STREAM_MODE2_SEEK_STARTUP state = stream_sync_mode2_seek_startup(s, now_ms);
		if( state == STREAM_MODE2_SEEK_WAIT && now_ms < p->mode2_seek_wait_until_ms )
			return 1;
		p->mode2_seek_wait_until_ms = 0;
		if( state == STREAM_MODE2_SEEK_READY ) {
			INT64 heard = _get_render_heard_ts(p, s, 0, NULL, NULL);
			if( heard >= 0 ) {
				// No post-seek frame has been submitted yet: adopt the measured
				// phase once, without slewing from the provisional published seed.
				p->render_offset_ns = now_ns - heard * NSEC_PER_MSEC;
				p->render_offset_from_audio = 1;
				p->target_offset_ns = p->render_offset_ns;
				p->slew_active = 0;
				p->pending_reanchor = 0;
				p->pending_seek_reanchor = 0;
				p->last_mode2_dynamic_active = 1;
				p->mode2_dynamic_slew = 1;
				p->mode2_dynamic_fast_slew = 0;
				p->mode2_dynamic_settle_frames = 0;
				p->mode2_slew_frame_handle = NULL;
				p->mode2_slew_frame_time = INT_MIN;
				p->mode2_slew_frame_epoch = INT_MIN;
				p->snap_origin_epoch = INT_MIN;
				p->mode2_seek_preroll = 1;
			}
		}
		DBGSI serprintf_record("android_sync: mode2 seek qualification epoch=%d state=%d waited_ms=%lld anchored=%d\n",
			s->seek_epoch, state, (long long)(now_ms - p->mode2_seek_wait_start_ms),
			p->mode2_seek_preroll);
	}
	if( p->mode2_seek_preroll ) {
		INT64 heard = _get_render_heard_ts(p, s, 0, NULL, NULL);
		if( heard >= 0 && (INT64)f->time + MAX(1, f->duration) < heard ) {
			DBGSI serprintf("android_sync: mode2 seek preroll frame=%d heard=%lld epoch=%d\n",
				f->time, (long long)heard, s->seek_epoch);
			return 2;
		}
		// Passing the heard-clock check is not final admission: the wall
		// deadline can already have expired while the heard clock catches up.
		// Keep preroll armed until a frame is actually submitted.
	}
	return 0;
}

static void *videosink_thread(void *ctx)
{
	priv_t *p = (priv_t*) ctx;
	STREAM *s = (STREAM *)p->dec->ctx;
	video_flow_diag_t flow_diag = {0};

	pthread_mutex_lock(&p->locked.mtx);
	while (p->locked.run && !p->locked.error) {
		if (has_state_l(p, THREAD_STATE_FLUSHING)) {
			rm_state_l(p, THREAD_STATE_RENDERING);
			pthread_cond_wait(&p->locked.cond, &p->locked.mtx);
			continue;
		}

		if( s ) {
			if( s->paused && !p->prev_paused ) {
				p->prev_paused = 1;
			} else if( !s->paused && p->prev_paused ) {
				p->prev_paused = 0;
			}
		}

		int trace_flow = 0;
		DBGSI trace_flow = 1;
		if (!trace_flow)
			memset(&flow_diag, 0, sizeof(flow_diag));
		INT64 flow_wait_ns = 0, flow_call_ns = 0;
		VIDEO_FRAME *f = NULL;
		INT64 render_ts_ns = 0;
		INT64 speed_correction_ns = 0;
		INT64 mode2_preroll_interval_ns = 0;
		unsigned int mode2_preroll_generation = 0;
		int consumed = 0;
		int stale_epoch_drop = 0;
		int render_preview = 0;
		int audio_lease = 0;
		while (p->locked.run && !p->locked.error && !has_state_l(p, THREAD_STATE_FLUSHING)) {
			unsigned int render_generation = p->render_generation;
			// Peek at the frame at the head of the queue without consuming it
			f = frame_q_peek(&p->locked.venc_q);
			if (!f) {
				rm_state_l(p, THREAD_STATE_RENDERING);
				INT64 wait_start_ns = trace_flow ? _get_monotonic_ns() : 0;
				pthread_cond_wait(&p->locked.cond, &p->locked.mtx);
				if (trace_flow)
					flow_wait_ns += _get_monotonic_ns() - wait_start_ns;
				continue;
			}
			if (!f->android_handle) {
				// Invalid frame, consume it and let normal flow handle it
				f = frame_q_get(&p->locked.venc_q);
				consumed = 1;
				break;
			}
			// A rapid seek can leave the asynchronous renderer owning a buffer
			// from the previous generation. Reject it before it can consume the
			// one-shot seek reanchor and anchor on a stale PTS.
			if( s && f->epoch != s->seek_epoch ) {
				f = frame_q_get(&p->locked.venc_q);
				consumed = 1;
				stale_epoch_drop = 1;
				DBGSI serprintf("android_sync: stale epoch frame drop f_time=%d frame_epoch=%d seek_epoch=%d\n",
					f->time, f->epoch, s->seek_epoch);
				break;
			}

			if (f->media_time_valid) {
				f->time = (int)timeline_rst_to_ts(p->video_timeline, f->media_time);
				if (s && s->video)
					f->duration = (int)(s->video->msPerFrame * p->video_timeline.inv_speed);
			}

			if (s && !stream_audio_read_acquire(s)) {
				// Audio replacement needs our scheduler too. Retry without
				// consuming the frame or blocking it with the private lock.
				struct timespec retry;
				clock_gettime(CLOCK_MONOTONIC, &retry);
				timespec_add_ms(&retry, 2);
				pthread_cond_timedwait(&p->locked.cond, &p->locked.mtx, &retry);
				continue;
			}
			audio_lease = s != NULL;

			if( s && s->audio_ctx ) {
				int delta_ms = audio_interface_get_and_clear_latency_delta( s->audio_ctx );
				if( delta_ms != 0 ) {
					// The centralized heard clock already owns normalization phase:
					// initial_latency adopts the corrected raw phase, while a
					// mid-restart delay_monotonic latch preserves the empty-buffer
					// phase. Moving render_offset here applies the same correction a
					// second time and makes the result depend on whether the renderer
					// anchor existed when this notification was consumed.
					DBGSI serprintf("android_sync: observed mode2 latency correction delta=%d ms (heard clock owns phase)\n",
						delta_ms);
				}
			}

			// Under android_sync=1 timed rendering, check lookahead pre-release wait
			INT64 now_ns = _get_monotonic_ns();

			// Establish or update timeline anchor render_offset_ns
			int have_audio_time = (s && s->audio_time >= 0);
			int passthrough = (s && s->audio_sink && s->audio_sink->get_passthrough) ?
				s->audio_sink->get_passthrough( s ) : 0;
			// A refined preview may still be queue-owned when playback resumes.
			// It belongs to this seek epoch but precedes the admitted target.
			// Release it before it can consume the audio reanchor or delay the
			// actual target behind a deadline based on an unfinished preview.
			if (passthrough == 2 && !libavos_get_ac3_recoding_enabled() &&
				!s->seek_paused && s->play_n_video_frames <= 0 &&
				s->seek_video_drop && s->seek_video_target_ts > 0 &&
				f->time < s->seek_video_target_ts) {
				DBGSI serprintf_record("android_sync: mode2 obsolete preview frame=%d target=%d epoch=%d\n",
					f->time, s->seek_video_target_ts, f->epoch);
				f = frame_q_get(&p->locked.venc_q);
				consumed = 1;
				stale_epoch_drop = 1;
				break;
			}
			if (f->android_seek_preview) {
				// Preview has no advancing audio clock. Submit it now instead of
				// giving it startup latency or consuming a playback reanchor.
				// Epoch/obsolete-target checks above still reject stale previews.
				p->hold_audio_active = 0;
				p->hold_audio_until_ms = 0;
				p->hold_audio_start_ms = 0;
				p->hold_audio_applied_ms = 0;
				f = frame_q_get(&p->locked.venc_q);
				consumed = 1;
				render_preview = 1;
				break;
			}
			if (passthrough && p->speed_cadence.enabled)
				speed_cadence_reset(&p->speed_cadence);
			int mode2_cold_entry = mode2_cold_entry_l(p, s, passthrough, now_ns);
			int seek_startup = mode2_seek_startup_l(p, s, f, passthrough, now_ns);
			if( seek_startup == 1 ) {
				struct timespec retry;
				clock_gettime(CLOCK_MONOTONIC, &retry);
				timespec_add_ms(&retry, 10);
				stream_audio_read_release(s);
				audio_lease = 0;
				pthread_cond_timedwait(&p->locked.cond, &p->locked.mtx, &retry);
				goto retry_frame;
			}
			if( seek_startup == 2 ) {
				f = frame_q_get(&p->locked.venc_q);
				consumed = 1;
				stale_epoch_drop = 1;
				break;
			}
			int mode2_dynamic_active = passthrough == 2 ?
				stream_sync_mode2_dynamic_active( s ) : 0;
			int mode2_dynamic_changed = mode2_dynamic_active !=
				p->last_mode2_dynamic_active;
			if( mode2_dynamic_changed ) {
				p->last_mode2_dynamic_active = mode2_dynamic_active;
				// Consume even on failure: later evidence/re-entry is not startup.
				p->mode2_cold_entry_until_ms = 0;
				int smooth_entry = 0;
				INT64 entry_delta_ns = 0;
				if( mode2_dynamic_active && have_audio_time &&
					p->render_offset_ns != -1 && p->render_offset_from_audio &&
					!p->pending_seek_reanchor ) {
					INT64 heard_ts = _get_render_heard_ts(p, s, 0, NULL, NULL);
					entry_delta_ns = now_ns - heard_ts * 1000000LL - p->render_offset_ns;
					// The heard clock has completed its monotonic catch-up. Some
					// eARC routes still need more than 100ms of renderer recovery.
					// Bound that recovery by cadence instead of snapping deadlines
					// for an otherwise recoverable phase difference.
					INT64 entry_limit_ns = mode2_cold_entry ?
						mode2_cold_entry_limit_ns(f->duration) :
						mode2_clock_entry_limit_ns(f->duration,
							!libavos_get_ac3_recoding_enabled());
					smooth_entry = llabs(entry_delta_ns) <= entry_limit_ns;
				}
				int hard_reanchor = mode2_dynamic_active && !smooth_entry;
				if( hard_reanchor ) {
					p->render_offset_ns = -1;
					p->render_offset_from_audio = 0;
					p->target_offset_ns = -1;
					p->slew_active = 0;
					p->pending_reanchor = 0;
				} else {
					p->pending_reanchor = 1;
				}
				// Small entry corrections use fast recovery; exit retains the
				// slow fallback slew. Preserve the frame guard on smooth entry
				// so a lookahead retry cannot adjust the same frame twice.
				p->mode2_dynamic_slew = 1;
				p->mode2_dynamic_fast_slew = smooth_entry;
				p->mode2_dynamic_settle_frames = 0;
				if( !smooth_entry ) {
					p->mode2_slew_frame_handle = NULL;
					p->mode2_slew_frame_time = INT_MIN;
					p->mode2_slew_frame_epoch = INT_MIN;
				}
				DBGSI serprintf_record("android_sync: mode2 dynamic clock transition active=%d hard_reanchor=%d smooth_entry=%d delta_us=%lld cold_entry=%d\n",
					mode2_dynamic_active, hard_reanchor, smooth_entry,
					(long long)(entry_delta_ns / 1000LL), mode2_cold_entry);
			}
			int mode2_new_slew_frame = p->mode2_dynamic_slew &&
				(f->android_handle != p->mode2_slew_frame_handle ||
				 f->time != p->mode2_slew_frame_time ||
				 f->epoch != p->mode2_slew_frame_epoch);
			int pcm_startup_new_slew_frame = (p->pcm_startup_slew || p->mode1_resume_slew) &&
				(f->android_handle != p->pcm_startup_slew_frame_handle ||
				 f->time != p->pcm_startup_slew_frame_time ||
				 f->epoch != p->pcm_startup_slew_frame_epoch);
			int hold_passthrough = 0;

			// Passthrough mode 2 startup hold. Seek preview has no audio producer;
			// holding here would outlive _stream_play_n_frames()'s deadline.
			int seek_preview = s && (s->seek_paused || s->play_n_video_frames > 0);
			if (seek_preview) {
				p->hold_audio_active = 0;
				p->hold_audio_until_ms = 0;
				p->hold_audio_start_ms = 0;
				p->hold_audio_applied_ms = 0;
			}
			if (passthrough == 2 && s && s->audio && s->audio->valid &&
			    !seek_preview &&
			    (s->audio_time < 0 || p->hold_audio_active)) {
				if (!p->hold_audio_active) {
					// stream_get_anchor_delay_ms() can lock s->video_sink_mutex.
					// Other threads lock video_sink_mutex first and then call back
					// into this decoder (e.g. stream_sync_anchor_publish() ->
					// videosink_put_time()), which locks p->locked.mtx. Drop
					// p->locked.mtx here to avoid an ABBA lock-order inversion
					// between the two mutexes.
					pthread_mutex_unlock(&p->locked.mtx);
					int anchor_delay_ms = stream_get_anchor_delay_ms(s, 1);
					pthread_mutex_lock(&p->locked.mtx);
					if (!videosink_frame_current_l(p, s, f, render_generation))
						goto retry_frame;
					int hold_ms = anchor_delay_ms > 0 ? anchor_delay_ms + 200 : 500;
					int64_t hold_start_ms = atime64();
					p->hold_audio_active = 1;
					p->hold_audio_start_ms = hold_start_ms;
					p->hold_audio_until_ms = hold_start_ms + hold_ms;
					p->hold_audio_applied_ms = 0;
					DBGSI serprintf("android_sync: hold video for passthrough start (%d ms)\n", hold_ms);
				}
				if (s->audio_time < 0 && atime64() < p->hold_audio_until_ms) {
					struct timespec ts_wait;
					clock_gettime(CLOCK_MONOTONIC, &ts_wait);
					timespec_add_ms(&ts_wait, 10);
					stream_audio_read_release(s);
					audio_lease = 0;
					pthread_cond_timedwait(&p->locked.cond, &p->locked.mtx, &ts_wait);
					// Re-peek and re-evaluate the epoch, handle, preview policy and
					// audio lifecycle after every wait. Never carry f across a seek.
					goto retry_frame;
				}
				if (s->audio_time >= 0) {
					int64_t elapsed_ms = atime64() - p->hold_audio_start_ms;
					p->hold_audio_applied_ms = (int)MIN(INT_MAX, MAX(0, elapsed_ms));
					p->hold_audio_active = 0;
					p->hold_audio_until_ms = 0;
					p->hold_audio_start_ms = 0;
					DBGSI serprintf("android_sync: passthrough hold done applied=%d ms\n",
						p->hold_audio_applied_ms);
				} else {
					// Timeout reached: keep video blocked until audio becomes available.
					hold_passthrough = 1;
				}
				// Audio time may have become valid while we were waiting.
				have_audio_time = (s && s->audio_time >= 0);
				now_ns = _get_monotonic_ns(); // re-read time after hold
			}

			if (hold_passthrough) {
				// Startup hold timeout: drop this frame immediately to avoid blocking composition queue
				f = frame_q_get(&p->locked.venc_q);
				consumed = 1;
				if (!f || !f->android_handle) {
					goto endloop;
				}
				p->dropped++;
				// Keep flush from invalidating the MediaCodec buffer while the
				// timeout path releases it outside the queue lock.
				add_state_l(p, THREAD_STATE_RENDERING);
				pthread_mutex_unlock(&p->locked.mtx);
				int release_error = sfdec_buf_render(p->sfdec, (sfbuf_t *)f->android_handle, 0, 0, 0);
				pthread_mutex_lock(&p->locked.mtx);
				if (release_error) p->locked.error = 1;
				goto endloop;
			}

			if (p->render_offset_ns == -1) {
				// Anchor Initialization
				if (passthrough == 2 && have_audio_time) {
					// See lock-order note above: drop p->locked.mtx around the call.
					pthread_mutex_unlock(&p->locked.mtx);
					int delay_for_pt = stream_get_anchor_delay_ms(s, 1);
					pthread_mutex_lock(&p->locked.mtx);
					if (!videosink_frame_current_l(p, s, f, render_generation))
						goto retry_frame;
					now_ns = _get_monotonic_ns();
					int max_forward_lead_ms = delay_for_pt + 300;
					if (max_forward_lead_ms < 500) {
						max_forward_lead_ms = 500;
					}
					int used_put_time = 0;
					int put_age_ms = 0;
					// Mode 2 writes arrive in bursts, so audio_time-delay is only the
					// accepted-buffer frontier. Before dynamic evidence is trusted, a
					// fresh audio-thread put_time remains the best startup phase. Once
					// dynamic, use the continuous centralized heard clock instead.
					int64_t heard_ts = _get_render_heard_ts(p, s,
						!mode2_dynamic_active, &used_put_time, &put_age_ms);
					if (p->pending_seek_reanchor && s && s->video_time > 0 && heard_ts > f->time) {
						// Backward seek: avoid anchoring behind the current video frame.
						heard_ts = f->time;
					}
					if (p->pending_seek_reanchor && s && heard_ts >= 0) {
						int64_t forward_lead = (int64_t)f->time - heard_ts;
						if (forward_lead > max_forward_lead_ms) {
							DBGSI serprintf("android_sync: clamp passthrough forward lead %lld -> %d ms (f=%d heard=%lld)\n",
								(long long)forward_lead, max_forward_lead_ms, f->time, (long long)heard_ts);
							heard_ts = (int64_t)f->time - max_forward_lead_ms;
						}
					}
					p->render_offset_ns = now_ns - heard_ts * 1000000LL;
					p->render_offset_from_audio = 1;
					DBGSI serprintf("android_sync: init render_offset from audio_time=%d heard_ts=%lld src=%s put_age=%d delay=%d passthrough=2 seek_reanchor=%d offset=%lld\n",
						s->audio_time, (long long)heard_ts,
						used_put_time ? "put_time" : "interpolated",
						put_age_ms, delay_for_pt, p->pending_seek_reanchor,
						(long long)p->render_offset_ns);
				} else if (have_audio_time) {
					// Mode 1 startup already aligns audio to the admitted video
					// frame (or preserves a real audio gap). Use that published
					// clock consistently; clamping it back to the preview frame
					// creates a different persistent phase after a seek.
					int used_put_time = 0;
					int put_age_ms = 0;
					INT64 heard_ts = _get_render_heard_ts(p, s, 1,
						&used_put_time, &put_age_ms);
					if (passthrough != 1 && p->pending_seek_reanchor && s && s->video_time > 0 && heard_ts > f->time) {
						// Backward seek: avoid anchoring behind the current video frame.
						heard_ts = f->time;
					}
					p->render_offset_ns = now_ns - heard_ts * 1000000LL;
					p->render_offset_from_audio = 1;
					// stream_get_anchor_delay_ms()/stream_sync_av_delay() can lock
					// s->video_sink_mutex; compute them (only when this debug print
					// actually fires) with p->locked.mtx dropped, see lock-order note
					// above. Guarded by the same condition as DBGSI2 so this has no
					// effect when the debug flag is off.
					int dbg_raw_delay = -1, dbg_smooth_delay = -1;
					DBGSI2 {
						pthread_mutex_unlock(&p->locked.mtx);
						dbg_raw_delay = s ? stream_get_anchor_delay_ms(s, 1) : -1;
						dbg_smooth_delay = s ? stream_sync_av_delay(s) : -1;
						pthread_mutex_lock(&p->locked.mtx);
						if (!videosink_frame_current_l(p, s, f, render_generation))
							goto retry_frame;
					}
					DBGSI2 serprintf("android_sync anchor_diag(init): a_time=%d heard_ts=%lld src=%s put_ts=%d put_age=%d raw_delay=%d smooth_delay=%d off=%lld\n",
						s ? s->audio_time : -1, (long long)heard_ts,
						used_put_time ? "put_time" : "recompute",
						p->venc_put_time, put_age_ms,
						dbg_raw_delay,
						dbg_smooth_delay, (long long)p->render_offset_ns);
					DBGSI serprintf("android_sync: init render_offset from audio_time=%d heard_ts=%lld offset=%lld\n",
						s->audio_time, (long long)heard_ts, (long long)p->render_offset_ns);
				} else {
					// See lock-order note above: drop p->locked.mtx around the call.
					pthread_mutex_unlock(&p->locked.mtx);
					int anchor_delay_ms = s ? stream_get_anchor_delay_ms(s, 1) : 0;
					pthread_mutex_lock(&p->locked.mtx);
					if (!videosink_frame_current_l(p, s, f, render_generation))
						goto retry_frame;
					now_ns = _get_monotonic_ns();
					p->render_offset_ns = now_ns + (INT64)anchor_delay_ms * 1000000LL - (INT64)f->time * 1000000LL;
					p->render_offset_from_audio = 0;
					DBGSI serprintf("android_sync: init render_offset static fallback=%d offset=%lld\n",
						anchor_delay_ms, (long long)p->render_offset_ns);
				}
				p->target_offset_ns = p->render_offset_ns;
				p->slew_active = 0;
				p->mode2_dynamic_slew = mode2_dynamic_active;
				p->mode2_dynamic_fast_slew = mode2_dynamic_active;
				p->mode2_dynamic_settle_frames = 0;
				p->mode2_slew_frame_handle = mode2_dynamic_active ?
					f->android_handle : NULL;
				p->mode2_slew_frame_time = mode2_dynamic_active ? f->time : INT_MIN;
				p->mode2_slew_frame_epoch = mode2_dynamic_active ? f->epoch : INT_MIN;
				p->pending_reanchor = 0;
				// A static fallback has not consumed the seek-specific audio
				// clamp; preserve it for the later audio-based reanchor.
				if( have_audio_time ) {
					p->pending_seek_reanchor = 0;
				}
			} else if (have_audio_time && p->render_offset_from_audio == 0) {
				// Audio time became valid after static init: re-anchor once to heard audio.
				int used_put_time = 0;
				int put_age_ms = 0;
				INT64 heard_ts = _get_render_heard_ts(p, s,
					!mode2_dynamic_active, &used_put_time, &put_age_ms);
				if (passthrough != 1 && p->pending_seek_reanchor && s && s->video_time > 0 && heard_ts > f->time) {
					heard_ts = f->time;
				}
				p->render_offset_ns = now_ns - heard_ts * 1000000LL;
				p->render_offset_from_audio = 1;
				p->target_offset_ns = p->render_offset_ns;
				p->slew_active = 0;
				p->mode2_dynamic_slew = mode2_dynamic_active;
				p->mode2_dynamic_fast_slew = mode2_dynamic_active;
				p->mode2_dynamic_settle_frames = 0;
				p->pending_seek_reanchor = 0;
				{
					// See lock-order note above: compute with p->locked.mtx dropped,
					// only when this debug print actually fires.
					int dbg_raw_delay = -1, dbg_smooth_delay = -1;
					DBGSI2 {
						pthread_mutex_unlock(&p->locked.mtx);
						dbg_raw_delay = s ? stream_get_anchor_delay_ms(s, 1) : -1;
						dbg_smooth_delay = s ? stream_sync_av_delay(s) : -1;
						pthread_mutex_lock(&p->locked.mtx);
						if (!videosink_frame_current_l(p, s, f, render_generation))
							goto retry_frame;
					}
					DBGSI2 serprintf("android_sync anchor_diag(reanchor): a_time=%d heard_ts=%lld src=%s put_ts=%d put_age=%d raw_delay=%d smooth_delay=%d off=%lld\n",
						s ? s->audio_time : -1, (long long)heard_ts,
						used_put_time ? "put_time" : "recompute",
						p->venc_put_time, put_age_ms,
						dbg_raw_delay,
						dbg_smooth_delay, (long long)p->render_offset_ns);
				}
				DBGSI serprintf("android_sync: reanchor from audio_time=%d heard_ts=%lld offset=%lld\n",
					s->audio_time, (long long)heard_ts, (long long)p->render_offset_ns);
			} else if (have_audio_time &&
				(passthrough != 2 || mode2_dynamic_active || mode2_dynamic_changed)) {
				// Slew toward a new anchor only on explicit events (seek/resume/speed/discontinuity)
				if (p->pending_reanchor ||
					(mode2_dynamic_active && mode2_new_slew_frame)) {
					int used_put_time = 0;
					int put_age_ms = 0;
					// Dynamic presentation is continuous; the cached put_time remains
					// quantized to compressed writes and would make this target oscillate.
					INT64 heard_ts = _get_render_heard_ts(p, s,
						!mode2_dynamic_active, &used_put_time, &put_age_ms);
					if (passthrough != 1 && p->pending_seek_reanchor && s && s->video_time > 0 && heard_ts > f->time) {
						heard_ts = f->time;
					}
					p->target_offset_ns = now_ns - heard_ts * 1000000LL;
					// See lock-order note above: compute with p->locked.mtx dropped,
					// only when this debug print actually fires.
					int dbg_raw_delay = -1, dbg_smooth_delay = -1;
					DBGSI2 {
						pthread_mutex_unlock(&p->locked.mtx);
						dbg_raw_delay = s ? stream_get_anchor_delay_ms(s, 1) : -1;
						dbg_smooth_delay = s ? stream_sync_av_delay(s) : -1;
						pthread_mutex_lock(&p->locked.mtx);
						if (!videosink_frame_current_l(p, s, f, render_generation))
							goto retry_frame;
					}
					DBGSI2 serprintf("android_sync anchor_diag(slew_target): a_time=%d heard_ts=%lld src=%s put_ts=%d put_age=%d raw_delay=%d smooth_delay=%d off=%lld target=%lld fast=%d settle=%d\n",
						s ? s->audio_time : -1, (long long)heard_ts,
						used_put_time ? "put_time" : "recompute",
						p->venc_put_time, put_age_ms,
						dbg_raw_delay,
						dbg_smooth_delay,
						(long long)p->render_offset_ns, (long long)p->target_offset_ns,
						p->mode2_dynamic_fast_slew,
						p->mode2_dynamic_settle_frames);
					// Timestamp sampling and millisecond clock quantization can leave
					// a small phase error after convergence. Do not turn that noise
					// into a recurring video cadence correction.
					// Converge a real transition closely, then tolerate less than one
					// compressed AC3 frame of steady-state phase noise. An 8ms steady
					// threshold made the renderer correct 0.2ms on hundreds of frames
					// after resume, producing a visible cadence beat every few seconds.
					const INT64 mode2_deadband_ns =
						p->mode2_dynamic_fast_slew ? 8000000LL : 24000000LL;
					if (mode2_dynamic_active &&
						llabs(p->target_offset_ns - p->render_offset_ns) <= mode2_deadband_ns) {
						p->target_offset_ns = p->render_offset_ns;
						p->slew_active = 0;
						if (p->mode2_dynamic_fast_slew) {
							// A single early timestamp can briefly look converged while
							// the presentation clock is still settling. Require a short
							// run of stable video samples before switching to the slow
							// steady-state correction rate.
							if (++p->mode2_dynamic_settle_frames >= 4) {
								p->mode2_dynamic_fast_slew = 0;
								p->mode2_dynamic_settle_frames = 0;
							}
						}
					} else if( p->pcm_startup_slew &&
						llabs(p->target_offset_ns - p->render_offset_ns) <= 8000000LL ) {
						// Do not turn millisecond timestamp noise into a recurring PCM
						// cadence adjustment once the cold-start phase is close enough.
						p->target_offset_ns = p->render_offset_ns;
						p->slew_active = 0;
						p->pcm_startup_slew = 0;
						p->pcm_seek_startup_slew = 0;
						p->pcm_resume_slew = 0;
						p->pcm_startup_slew_frame_handle = NULL;
						p->pcm_startup_slew_frame_time = INT_MIN;
						p->pcm_startup_slew_frame_epoch = INT_MIN;
					} else if (p->target_offset_ns != p->render_offset_ns) {
						p->mode2_dynamic_settle_frames = 0;
						p->slew_active = 1;
					}
					p->pending_reanchor = 0;
					p->pending_seek_reanchor = 0;
				}
			}

			INT64 pcm_drift_step_ns = 1000000LL;
			if (pcm_startup_new_slew_frame &&
				pcm_drift_fast_eligible_l(p, s, passthrough, f->epoch)) {
				INT64 pre_delay_ns = (INT64)(int)(p->effective_av_delay_ms *
					p->video_timeline.inv_speed) * NSEC_PER_MSEC;
				INT64 pre_deadline_ns = _snap_timestamp_ns(p, f->time, f->epoch) +
					p->render_offset_ns + pre_delay_ns;
				INT64 interval_ns = p->video_frame_rate_num > 0 ?
					(INT64)(1000000000.0 * p->video_frame_rate_den /
						(p->video_frame_rate_num * p->video_timeline.speed)) : 0;
				INT64 ignored_correction;
				pre_deadline_ns = speed_cadence_time(&p->speed_cadence, p->video_timeline,
					f->epoch, f->media_time, f->media_time_valid, interval_ns,
					pre_deadline_ns, &ignored_correction);
				pcm_drift_step_ns = pcm_drift_late_drop_step_ns(p->render_offset_ns,
					p->target_offset_ns, _get_monotonic_ns() - pre_deadline_ns);
			}

			if (p->slew_active &&
				(!p->pcm_resume_slew || (!p->pause_armed && (!s || !s->paused))) &&
				(!p->mode2_dynamic_slew || mode2_new_slew_frame) &&
				(!(p->pcm_startup_slew || p->mode1_resume_slew) || pcm_startup_new_slew_frame)) {
				// Fast Mode 2 transitions use 5ms/frame, PCM startup 1ms/frame,
				// and established clock drift 0.2ms/frame. Chasing codec-frame
				// quantization at the fast rate causes cadence reversals. Resume corrections
				// and qualified software-PCM seek corrections at 1x use 10% of
				// the current frame interval, capped at 4ms.
				offset_slew_policy_t policy = {
					.step_ns = p->mode2_dynamic_fast_slew ? 5000000 :
						(p->pcm_startup_slew ? pcm_drift_step_ns : 200000),
					.step_from_frame_duration =
						(p->pcm_startup_slew && (p->pcm_resume_slew || p->pcm_seek_startup_slew)) ||
						p->mode1_resume_slew,
					.snap_small_remainder = !(p->pcm_startup_slew ||
						p->mode1_resume_slew || p->mode2_dynamic_slew),
				};
				INT64 previous_offset_ns = p->render_offset_ns;
				int slew_complete = offset_slew_step(&p->render_offset_ns,
					p->target_offset_ns, policy, f->duration);
				if (pcm_drift_step_ns > 1000000LL) DBGSI
					serprintf_record("android_sync: PCM late recovery frame=%d epoch=%d step_us=%lld remaining_us=%lld wall_ns=%lld startup=%d\n",
						f->time, f->epoch, (long long)((p->render_offset_ns - previous_offset_ns) / 1000),
						(long long)((p->target_offset_ns - p->render_offset_ns) / 1000),
						(long long)_get_monotonic_ns(), p->pcm_startup_fast_owned);
				if (p->pcm_startup_slew && !p->pcm_resume_slew &&
					!p->pcm_seek_startup_slew)
					pcm_drift_history_follow(&p->pcm_drift_history, previous_offset_ns,
						p->render_offset_ns, p->target_offset_ns);
				if (p->pcm_startup_fast_owned) {
					if (p->pcm_startup_fast_offset_ns == previous_offset_ns &&
						p->pcm_startup_fast_target_ns == p->target_offset_ns &&
						p->pcm_startup_fast_render_generation == p->render_generation)
						p->pcm_startup_fast_offset_ns = p->render_offset_ns;
					else
						p->pcm_startup_fast_owned = 0;
					if (slew_complete)
						p->pcm_startup_fast_owned = 0;
				}
				if (slew_complete) {
					p->slew_active = 0;
					if (!p->mode2_dynamic_fast_slew) {
						p->mode2_dynamic_settle_frames = 0;
					}
					if( !mode2_dynamic_active ) {
						p->mode2_dynamic_slew = 0;
						p->mode2_slew_frame_handle = NULL;
						p->mode2_slew_frame_time = INT_MIN;
						p->mode2_slew_frame_epoch = INT_MIN;
					}
					if( p->mode1_resume_slew ) {
						DBGSI serprintf("android_sync: mode1 phase slew complete offset=%lld\n",
							(long long)p->render_offset_ns);
						p->mode1_resume_slew = 0;
					}
					if( p->pcm_startup_slew ) {
						if( p->pcm_resume_slew ) {
							DBGSI serprintf("android_sync: PCM resume slew complete offset=%lld\n",
								(long long)p->render_offset_ns);
						}
						p->pcm_startup_slew = 0;
						p->pcm_seek_startup_slew = 0;
						p->pcm_resume_slew = 0;
						if( !p->pcm_resume_calibration_active ) {
							p->pcm_startup_slew_frame_handle = NULL;
							p->pcm_startup_slew_frame_time = INT_MIN;
							p->pcm_startup_slew_frame_epoch = INT_MIN;
						}
					}
				}
			}
			if( p->mode2_dynamic_slew && mode2_new_slew_frame ) {
				p->mode2_slew_frame_handle = f->android_handle;
				p->mode2_slew_frame_time = f->time;
				p->mode2_slew_frame_epoch = f->epoch;
			}
			if( (p->pcm_startup_slew || p->pcm_resume_calibration_active || p->mode1_resume_slew) && pcm_startup_new_slew_frame ) {
				p->pcm_startup_slew_frame_handle = f->android_handle;
				p->pcm_startup_slew_frame_time = f->time;
				p->pcm_startup_slew_frame_epoch = f->epoch;
			}

			INT64 av_delay_ns = (INT64)(int)(p->effective_av_delay_ms * p->video_timeline.inv_speed) * 1000000LL;
			render_ts_ns = _snap_timestamp_ns(p, f->time, f->epoch) +
				p->render_offset_ns + av_delay_ns;
			INT64 cadence_interval_ns = p->video_frame_rate_num > 0 && p->video_timeline.speed > 0 ?
				(INT64)(1000000000.0 * p->video_frame_rate_den /
				(p->video_frame_rate_num * p->video_timeline.speed)) : 0;
			render_ts_ns = speed_cadence_time(&p->speed_cadence, p->video_timeline,
				f->epoch, f->media_time, f->media_time_valid, cadence_interval_ns,
				render_ts_ns, &speed_correction_ns);
			INT64 delta_ns = render_ts_ns - now_ns;
			const INT64 k_max_lookahead_ns = passthrough ? 200000000LL :
				speed_cadence_lookahead_ns(&p->speed_cadence, p->video_timeline.speed);

			if (p->render_offset_ns != -1 && delta_ns > k_max_lookahead_ns) {
				// Frame is too far in the future; timed-wait until it enters the safe lookahead window
				int64_t wait_ms = (delta_ns - k_max_lookahead_ns) / 1000000LL;
				if (wait_ms > f->duration + 100) wait_ms = f->duration + 100;
				if (wait_ms < 2) wait_ms = 2; // avoid spinning

				struct timespec ts_wait;
				clock_gettime(CLOCK_MONOTONIC, &ts_wait);
				timespec_add_ms(&ts_wait, wait_ms);

				if (audio_lease) {
					stream_audio_read_release(s);
					audio_lease = 0;
				}
				pthread_cond_timedwait(&p->locked.cond, &p->locked.mtx, &ts_wait);
				continue;
			}

			// Target render window reached; consume it from queue
			f = frame_q_get(&p->locked.venc_q);
			consumed = 1;

			if( s ) {
				av_delay_ns = (INT64)_update_effective_av_delay_ts( p, s ) * 1000000LL;
			}
			render_ts_ns = _snap_timestamp_ns(p, f->time, f->epoch) +
				p->render_offset_ns + av_delay_ns;
			render_ts_ns = speed_cadence_time(&p->speed_cadence, p->video_timeline,
				f->epoch, f->media_time, f->media_time_valid, cadence_interval_ns,
				render_ts_ns, &speed_correction_ns);
			if( p->mode2_seek_preroll ) {
				mode2_preroll_interval_ns = cadence_interval_ns > 0 ? cadence_interval_ns :
					(INT64)MAX(1, f->duration) * NSEC_PER_MSEC;
				mode2_preroll_generation = p->render_generation;
			}
			break;
	retry_frame:
			if (audio_lease) {
				stream_audio_read_release(s);
				audio_lease = 0;
			}
			f = NULL; // Still queue-owned; retry or let flush discard it.
		}
		if (audio_lease) {
			stream_audio_read_release(s);
			audio_lease = 0;
		}
		if (!consumed) {
			f = NULL;
		}
		add_state_l(p, THREAD_STATE_RENDERING);

		if (!p->locked.run || !f || !f->android_handle) {
			goto endloop;
		}

		unsigned int flow_generation = p->render_generation;
		int flow_queue = 0, flow_free = 0, flow_out = 0, flow_paused = 0;
		if (trace_flow) {
			flow_queue = frame_q_count(&p->locked.venc_q);
			flow_free = frame_q_count(&p->locked.dec_q);
			flow_out = frame_q_count(&p->locked.out_q);
			flow_paused = s && (s->paused || s->paused_internal || s->seek_paused);
		}
		int do_render = 1;
		int render_error = 0;
		int presented = 0;
		unsigned int cadence_generation = p->speed_cadence.generation;
		INT64 cadence_calibration_offset = p->speed_cadence.calibration_offset_ns;
		timeline_state_t submitted_timeline = p->video_timeline;
		// Snapshot timing under the renderer lock. Diagnostics must not query
		// AudioTrack or change the clock being measured.
		INT64 diag_ref_ms = p->venc_ref_time;
		int diag_heard = p->venc_put_time;
		int diag_user_delay = s ? (int)(s->av_delay * p->video_timeline.inv_speed) : 0;
		double diag_interval_ms = p->video_frame_rate_num > 0 && p->video_timeline.speed > 0 ?
			1000.0 * p->video_frame_rate_den / (p->video_frame_rate_num * p->video_timeline.speed) : 0;
		if( !p->locked.run || has_state_l(p, THREAD_STATE_FLUSHING)) {
			do_render = 0;
		}

		pthread_mutex_unlock(&p->locked.mtx);

		if (do_render && !stale_epoch_drop) {
			INT64 now_ns = _get_monotonic_ns();
			// Preview deadlines are chosen at release, independent of audio and
			// manual delay. A positive timestamp bypasses libsfdec fallback timing.
			if (render_preview)
				render_ts_ns = now_ns;
			INT64 lateness_ns = now_ns - render_ts_ns;
			const INT64 k_late_drop_threshold_ns = ANDROID_SYNC_LATE_DROP_NS;

			if (mode2_preroll_interval_ns > 0 && lateness_ns > mode2_preroll_interval_ns) {
				// Qualification can outlive queued frames. Check the final deadline
				// at submission, too: do not display a frame whose entire interval
				// has elapsed, even if the heard-clock preroll check admitted it.
				render_error = video_flow_render(p->sfdec, (sfbuf_t *)f->android_handle, 0, 0, trace_flow, &flow_call_ns);
				DBGSI serprintf("android_sync: mode2 seek deadline preroll frame=%d lateness_us=%lld epoch=%d\n",
					f->time, (long long)(lateness_ns / 1000), f->epoch);
			} else if (lateness_ns > k_late_drop_threshold_ns) {
				// Drop/release buffer immediately without rendering to catch up
				render_error = video_flow_render(p->sfdec, (sfbuf_t *)f->android_handle, 0, 0, trace_flow, &flow_call_ns);
				p->dropped++;
				DBGSI serprintf("android_sync: late frame drop f_time=%d lateness=%lldms dropped=%d\n",
					f->time, lateness_ns / 1000000LL, p->dropped);
			} else {
				DBGCV3 CLOG("render ->");
				int start = time_update_time();
				// Timed rendering (asap=0) using render_ts_ns computed under the lock
				render_error = video_flow_render(p->sfdec, (sfbuf_t *)f->android_handle, 1, render_ts_ns, trace_flow, &flow_call_ns);
				presented = !render_error;
				if (presented) {
					// Count successful submissions independently of logging. A gap
					// in this sequence identifies missing diagnostic records.
					p->render_submit_seq++;
					// Retain frame timing at level 1 without per-publication tracing.
					DBGSI serprintf_record("video_render_diag: frame=%d epoch=%d deadline_ns=%lld submit_ns=%lld interval_ms=%.3f anchor_age_ms=%lld phase_ms=%lld render_seq=%llu speed_correction_us=%lld preview=%d\n",
						f->time, f->epoch, (long long)render_ts_ns, (long long)now_ns,
						diag_interval_ms, (long long)(now_ns / NSEC_PER_MSEC - diag_ref_ms),
						(long long)f->time - diag_heard -
						(render_ts_ns / NSEC_PER_MSEC - diag_ref_ms) + diag_user_delay,
						(unsigned long long)p->render_submit_seq, (long long)(speed_correction_ns / 1000), render_preview);
				}
				int took = time_update_time() - start;
				p->dropped = 0;
				DBGCV CLOG("\t\t\t\t\t\t\trender %8d/%8d  took %3d", f->time, f->blit_time, took );
				DBGCV3 CLOG("render <-");
			}
		} else {
			render_error = video_flow_render(p->sfdec, (sfbuf_t *)f->android_handle, 0, 0, trace_flow, &flow_call_ns);
		}

		if (trace_flow)
			video_flow_diag_update(&flow_diag, "render", flow_generation,
				_get_monotonic_ns(), flow_call_ns, flow_wait_ns, presented,
				f->time, flow_queue, flow_free, flow_out, flow_paused);

		pthread_mutex_lock(&p->locked.mtx);
		if (render_error) {
			p->locked.error = 1;
			pthread_cond_broadcast(&p->locked.cond);
		}
		if (presented && !render_preview) {
			if (mode2_preroll_interval_ns > 0 &&
				p->render_generation == mode2_preroll_generation &&
				p->mode2_seek_start_epoch == f->epoch) {
				p->mode2_seek_preroll = 0;
			}
			speed_cadence_commit(&p->speed_cadence, cadence_generation,
				submitted_timeline, f->epoch, f->media_time, f->media_time_valid,
				render_ts_ns, speed_correction_ns, cadence_calibration_offset);
			p->presentation_end_ns = MAX(p->presentation_end_ns,
				render_ts_ns + (INT64)MAX(f->duration, 0) * NSEC_PER_MSEC);
		}
	endloop:
		if (audio_lease) stream_audio_read_release(s);
		if (f) {
			frame_q_put(&p->locked.get_q, f);
		}
		rm_state_l(p, THREAD_STATE_RENDERING);
	}
	rm_state_l(p, THREAD_STATE_RENDERING);
	pthread_mutex_unlock(&p->locked.mtx);
	CLOG("terminated");
	return NULL;
}

static void apply_rotation(priv_t *p, int rotation, int32_t width, int32_t height, int32_t *out_width, int32_t *out_height) {

	if (android_window_set_buffers_rotation(p->surface_handle, rotation) != 0)
		CLOG("android_window_set_buffers_rotation failed");

	if (rotation == 90 || rotation == 270) {
		*out_width = height;
		*out_height = width;
	} else {
		*out_width = width;
		*out_height = height;
	}
}

static void *videodec_thread(void *ctx)
{
	priv_t *p = (priv_t*) ctx;
	sfdec_read_out_t read_out;
	video_flow_diag_t flow_diag = {0};

	pthread_mutex_lock(&p->locked.mtx);

	while (p->locked.run && !p->locked.error) {
		int trace_flow = 0;
		DBGSI trace_flow = 1;
		if (!trace_flow)
			memset(&flow_diag, 0, sizeof(flow_diag));
		INT64 flow_wait_ns = 0;
		int time = -1;

		sfbuf_t *sfbuf = NULL;
		VIDEO_FRAME *f = NULL;
		// decode frame

		// NOTE: run/error must gate the whole wait, not just the "no frame yet"
		// branch: videodec_close() sets FLUSHING together with run=0 and never
		// clears FLUSHING again before joining this thread. If this thread is
		// parked here (e.g. stopped right away, before any frame arrived), a
		// loop condition of the form "FLUSHING || (run && ...)" would keep
		// waiting forever on FLUSHING alone, since nothing broadcasts the cond
		// again once run drops to 0 - deadlocking videodec_close()'s
		// pthread_join() forever (ANR). Requiring run/!error unconditionally
		// lets the close path fall through here with f==NULL, be caught by the
		// "!f" check below, and unwind via the outer run-checked loop.
		while (p->locked.run && !p->locked.error &&
		       (has_state_l(p, THREAD_STATE_FLUSHING) || p->output_eos || !(f = frame_q_get(&p->locked.dec_q)))) {
			rm_state_l(p, THREAD_STATE_READING);
			INT64 wait_start_ns = trace_flow ? _get_monotonic_ns() : 0;
			pthread_cond_wait(&p->locked.cond, &p->locked.mtx);
			if (trace_flow)
				flow_wait_ns += _get_monotonic_ns() - wait_start_ns;
		}
		add_state_l(p, THREAD_STATE_READING);

		if (!f) {
DBGCV CLOG("stop thread");
			continue;
		}

		unsigned int flow_generation = p->render_generation;
		int flow_queue = 0, flow_free = 0, flow_out = 0, flow_paused = 0;
		if (trace_flow) {
			STREAM *s = p->dec->ctx;
			flow_queue = frame_q_count(&p->locked.venc_q);
			flow_free = frame_q_count(&p->locked.dec_q);
			flow_out = frame_q_count(&p->locked.out_q);
			flow_paused = s && (s->paused || s->paused_internal || s->seek_paused);
		}
		pthread_mutex_unlock(&p->locked.mtx);

		if (frame_release(p->sfdec, f)) {
			pthread_mutex_lock(&p->locked.mtx);
			p->locked.error = 1;
			frame_q_put_head(&p->locked.dec_q, f);
			pthread_cond_broadcast(&p->locked.cond);
			continue;
		}

DBGCV3 CLOG("sfdec_read, ->");
		static int last;
		int start = time_update_time();
		int wait  = start - last;
		     last = start;

		INT64 flow_call_start_ns = trace_flow ? _get_monotonic_ns() : 0;
		int ret = sfdec_read(p->sfdec, -1, &read_out);
		if (trace_flow) {
			INT64 now_ns = _get_monotonic_ns();
			int output = ret >= 0 && (read_out.flag & SFDEC_READ_BUF) && read_out.buf.sfbuf;
			video_flow_diag_update(&flow_diag, "decode", flow_generation,
				now_ns, now_ns - flow_call_start_ns, flow_wait_ns, output,
				output ? (int)(read_out.buf.time_us / 1000) : -1,
				flow_queue, flow_free, flow_out, flow_paused);
		}

		int took = time_update_time() - start;

		pthread_mutex_lock(&p->locked.mtx);

		if (ret == -1) {
			p->locked.error = 1;
DBGCV3 CLOG("sfdec_read <- error");
		}
		if (read_out.flag & SFDEC_READ_INVALID) {
DBGCV3 CLOG("sfdec_read <- invalid");
		}
		if (read_out.flag & SFDEC_READ_BUF) {
			sfbuf = read_out.buf.sfbuf;
			time = read_out.buf.time_us / 1000;
DBGCV3 CLOG("sfdec_read <- sfbuf: %p, time_ms: %8d", sfbuf, time);
		}
		if (read_out.flag & SFDEC_READ_SIZE) {
			if (read_out.size.width >= 0 && read_out.size.height >= 0) {
				apply_rotation(p, p->locked.rotation,
					read_out.size.width, read_out.size.height,
					&p->locked.width, &p->locked.height);
				p->locked.interlaced = read_out.size.interlaced;
			}
DBGCV3 CLOG("sfdec_read <- size %dx%d (%d)", read_out.size.width, read_out.size.height, read_out.size.interlaced);
		}

		// queueInputBuffer may return after this output becomes available.
		// Wait for the accepted-input metadata before consuming its timestamp.
		while (has_state_l(p, THREAD_STATE_WRITING))
			pthread_cond_wait(&p->locked.cond, &p->locked.mtx);
		if ((read_out.flag & SFDEC_READ_EOS) && !has_state_l(p, THREAD_STATE_FLUSHING))
			p->output_eos = 1;
		if (!sfbuf || has_state_l(p, THREAD_STATE_FLUSHING)) {
			if( sfbuf ) {
				sfdec_buf_discard(p->sfdec, sfbuf);
			}
			frame_q_put_head(&p->locked.dec_q, f);
			continue;
		}
		p->startup_watchdog.output_seen = 1;
		int out_time;
		int out_type;
		int out_ID;

		int fifo_time = -1;
		if( p->repair_decode_order_pts ) {
			fifo_time = XDM_ts_get( &p->XDM_ctx );
			// A picture is never shown before its own decoding time. Skipping older
			// entries also realigns the queue when the decoder omits pictures, as
			// it does with the leading B-frames after a seek.
			while( p->pts_is_dts && p->pts_input_monotonic && fifo_time != -1 && fifo_time < time )
				fifo_time = XDM_ts_get( &p->XDM_ctx );
			// The last B-picture can consume the final DTS before MediaCodec
			// releases the delayed reference on drain. Extend the timeline once
			// by the last input interval, in media time.
			if( p->pts_is_dts && p->pts_input_monotonic && p->input_eos && fifo_time == -1 &&
			    p->vc1_last_display == p->pts_input_last && time >= 0 && time <= p->vc1_last_display &&
			    p->vc1_frame_ms > 0 && p->vc1_frame_ms <= VIDEO_PTS_MAX_SPAN_MS &&
			    p->vc1_last_display <= INT_MAX - p->vc1_frame_ms )
				fifo_time = p->vc1_last_display + p->vc1_frame_ms;
		}
		if( p->repair_decode_order_pts &&
		    p->pts_input_seen > p->pts_reorder_depth &&
		    p->pts_input_monotonic && fifo_time != -1 ) {
			out_time = fifo_time;
			if( p->pts_is_dts )
				p->vc1_last_display = out_time;
			video_pts_reset(&p->output_pts);
			if( !p->pts_repair_logged ) {
				CLOG("decode-order PTS repair active: depth=%d seen=%d decoder_ts=%d fifo_ts=%d",
					p->pts_reorder_depth,
					p->pts_input_seen, time, fifo_time);
				p->pts_repair_logged = 1;
			}
		} else if( p->reorder_pts ) {
			// Keep the raw codec timestamp for XDM metadata lookup below.
			out_time = video_pts_output(&p->output_pts, time);
			if (out_time != time) {
				if (!p->pts_repair_logged) {
					CLOG("MediaCodec output PTS recovery active: raw=%d display=%d", time, out_time);
					p->pts_repair_logged = 1;
				}
				DBGCV3 CLOG("output PTS: raw=%d display=%d", time, out_time);
			}
		} else {
			// no reordering, just use the ts_ queue
			out_time = p->repair_decode_order_pts ? fifo_time : XDM_ts_get( &p->XDM_ctx );
		}
		ret = XDM_id_get( &p->XDM_ctx, time, &out_type, &out_ID );

		f->media_time = out_time;
		f->media_time_valid = out_time != -1;
		f->time = out_time == -1 ? -1 : RST_TO_TS_TIME(out_time, int);
		f->user_ID = out_ID;
		f->type    = out_type;

		f->width      = p->locked.width;
		f->height     = p->locked.height;
		f->interlaced = p->locked.interlaced;

		f->android_handle = sfbuf;
DBGCV CLOG("\t\t\tout %8d/%8d  tim %3d  wait %3d", time, f->time, took, wait );
		frame_q_put(&p->locked.out_q, f);
	}
	rm_state_l(p, THREAD_STATE_READING);
	pthread_mutex_unlock(&p->locked.mtx);
	CLOG("terminated");
	return NULL;
}

static int videodec_close(STREAM_DEC_VIDEO *dec);

static int videodec_open(STREAM_DEC_VIDEO *dec, VIDEO_PROPERTIES *video, void *ctx, int *pneed_flush, int *pneed_reorder)
{
	priv_t *p = (priv_t *) dec->priv;
	sfdec_codec_t sfdec_codec;
	sfdec_flags_t flags = 0;
	int width, height;
	void *extradata = NULL;
	size_t extradata_size = 0;
	int pts_reorder = 0;
	int input_size = -1;
	CLOG("open: format=%d %dx%d subfmt=%d profile=%d level=%d rotation=%d",
		video ? video->format : -1,
		video ? video->width : -1,
		video ? video->height : -1,
		video ? video->subfmt : -1,
		video ? video->profile : -1,
		video ? video->level : -1,
		video ? video->rotation : -1);

	int hw_type = device_get_hw_type();
	if (video->format == VIDEO_FORMAT_H264 && video->sps.valid && video->profile >= H264_PROFILE_HIGH10) {
		// Do not hard-block Hi10 here: some devices can still decode via MediaCodec.
		// If decoder instantiation/start fails, stream_open_video_dec will fall back.
		CLOG("Hi10P input detected (profile=%d): try sfdec2 and fallback on runtime failure", video->profile);
	}

	dec->ctx = ctx;
	p->dec = dec;
	p->video_frame_rate_num = video->frame_rate_num;
	p->video_frame_rate_den = video->frame_rate_den;
	p->video_timeline = timeline_snapshot();
	p->sched_start_off_ns = 0;
	p->sched_start_mono_ns = 0;
	p->sched_last_off_ns = 0;
	p->sched_last_mono_ns = 0;
	p->sched_late = 0;
	p->sched_debt_ns = 0;

	p->reorder_pts = video->reorder_pts;

	if (hw_type == HW_TYPE_OMAP4 || hw_type == HW_TYPE_ARCHOS_OMAP4) {
		/*
		 * HACK:
		 * On omap4, sfdec send an error with num_frames > 32
		 * sfdec can't be recovered from that error, so don't try it.
		 */
		int num_frames;
		int ref_by_sps = video->sps.num_ref_frames;
		int ref_by_res = (video->width && video->height)
			? MIN(16, 32768 / ((video->width / 16) * (video->height / 16)))
			: 16;

		if( ref_by_sps ) {
			num_frames = MAX( ref_by_res, 2 * ref_by_sps) + 3;
		} else {
			num_frames = ref_by_res * 2;
		}
		if (num_frames > 32 /* NUM_BUFFER_SLOTS */) {
			CLOG("too much frames for OMXCodec/MediaCodec on TI: abort");
			return 1;
		}
	}

	if (video->extraDataSize) {
		extradata      = video->extraData;
		extradata_size = video->extraDataSize;
	} else if (video->extraData2 && video->extraDataSize2 && video->extraData2) {
		extradata      = video->extraData2;
		extradata_size = video->extraDataSize2;
	}
	if (video->format == VIDEO_FORMAT_WMV3 || video->format == VIDEO_FORMAT_VC1) {
                int rcv_size = 0;
                extradata      = WMV_get_rcv_header(video, &rcv_size);
                extradata_size = rcv_size;
	}

	// Match the ordinary AV1 path: sequence headers travel in the AV1 packets,
	// not in the HEVC-style codec-config buffers used by the generic DV path.
	if (video->format == VIDEO_FORMAT_DOLBY_VISION && video->codec_id == AV_CODEC_ID_AV1) {
		extradata = NULL;
		extradata_size = 0;
	}

	int effective_format = video->format;
	int effective_fourcc = video->fourcc;
	switch (effective_format) {
		case VIDEO_FORMAT_DOLBY_VISION:
			sfdec_codec = SFDEC_VIDEO_DOLBY_VISION;
			break;
		case VIDEO_FORMAT_H264:
			sfdec_codec = SFDEC_VIDEO_AVC;
			break;
		case VIDEO_FORMAT_HEVC:
			sfdec_codec = SFDEC_VIDEO_HEVC;
			break;
		case VIDEO_FORMAT_MPG4:
			sfdec_codec = SFDEC_VIDEO_MPEG4;
			break;
		case VIDEO_FORMAT_H263:
			sfdec_codec = SFDEC_VIDEO_H263;
			break;
		case VIDEO_FORMAT_VP6:
		case VIDEO_FORMAT_VP7:
		case VIDEO_FORMAT_VP8:
			sfdec_codec = SFDEC_VIDEO_VP8;
			break;
		case VIDEO_FORMAT_VP9:
			sfdec_codec = SFDEC_VIDEO_VP9;
			break;
		case VIDEO_FORMAT_AV1:
			sfdec_codec = SFDEC_VIDEO_AV1;
			break;
		case VIDEO_FORMAT_MPEG:
			sfdec_codec = SFDEC_VIDEO_MPEG2;
			break;
		case VIDEO_FORMAT_WMV1:
		case VIDEO_FORMAT_WMV2:
		case VIDEO_FORMAT_WMV3:
		case VIDEO_FORMAT_WMV3B:
			sfdec_codec = SFDEC_VIDEO_WMV;
			break;
		case VIDEO_FORMAT_VC1:
			// Amlogic Codec2 declares its decoder as video/vc1 only.
			sfdec_codec = !acodecs_is_type_supported("video/x-ms-wmv", 0) &&
				acodecs_is_type_supported("video/vc1", 0) ? SFDEC_VIDEO_VC1 : SFDEC_VIDEO_WMV;
			break;
		default:
			CLOG("open reject: unsupported format=%d subfmt=%d profile=%d", effective_format, video->subfmt, video->profile);
			return 1;
		}

	// force AVCDecoder usage, better perf than rk OMX decoder
	if ((hw_type == HW_TYPE_RK30 ||
	     hw_type == HW_TYPE_RK29) && video->rotation == 0)
		flags |= SFDEC_FLAG_SWDEC;

	if (ctx)
		p->surface_handle = stream_get_surface_handle((STREAM *)ctx);

	if (sfdec_force_hw == 0)
		flags |= SFDEC_FLAG_SWDEC;

	int adaptive_mode = acodecs_get_adaptive_playback_mode();
	if (adaptive_mode > 0)
		flags |= SFDEC_FLAG_ADAPTIVE_ON;
	else if (adaptive_mode < 0)
		flags |= SFDEC_FLAG_ADAPTIVE_OFF;

    const char *decoder_name = NULL;
    const char *selection_mime = NULL;
    int selection_profile = 0, candidate_index = 0;
    double selection_rate = video->scale > 0 ? (double)video->rate / video->scale : 0;
    if (effective_format == VIDEO_FORMAT_DOLBY_VISION) {
        selection_mime = "video/dolby-vision";
        selection_profile = video->dv_profile;
    } else if (video->dv_bitstream_profile && !(flags & SFDEC_FLAG_SWDEC)) {
        // DV base codecs have known bit-depth/profile requirements. Keep the
        // established selection path for unrelated codecs and explicit SW mode.
        if (effective_format == VIDEO_FORMAT_HEVC) {
            selection_mime = "video/hevc"; selection_profile = 2; // Main10
        } else if (effective_format == VIDEO_FORMAT_AV1) {
            selection_mime = "video/av01"; selection_profile = 2; // Main10
        } else if (effective_format == VIDEO_FORMAT_H264) {
            selection_mime = "video/avc"; selection_profile = 8; // High
        }
    }
    if (selection_mime)
        decoder_name = acodecs_get_video_decoder(selection_mime, selection_profile,
            video->width, video->height, selection_rate, candidate_index);
    if (effective_format == VIDEO_FORMAT_DOLBY_VISION) {
		serprintf("Dolby Vision decoder selection: requested_profile=%d resolved_decoder=%s hdr_primaries=%d hdr_trc=%d hdr_space=%d hdr_range=%d\n",
		          video->dv_profile,
		          decoder_name ? decoder_name : "(default)",
		          video->color_primaries,
		          video->color_trc,
		          video->color_space,
		          video->color_range);
        if (!decoder_name && acodecs_get_dovi_mode() != 2) {
            CLOG("no matching Dolby Vision decoder for profile=%d", video->dv_profile);
            goto err;
        }
    }

#ifdef CONFIG_LIBDOVI
	// Profile 5 (no usable base layer) on its HEVC base codec: without GPU
	// reshaping the colors are wrong, see Video/doc/DOVI.md.
	if (sfdec_codec == SFDEC_VIDEO_HEVC && !(flags & SFDEC_FLAG_SWDEC) &&
	    video_dovi_colors_unsupported(video)) {
		int display_hdr = acodecs_get_display_hdr_capabilities();
		flags |= SFDEC_FLAG_DOVI_RESHAPE;
		// Displays without HDR10 get tone mapped SDR (unknown: keep PQ).
		if (display_hdr >= 0 && !(display_hdr & 1))
			flags |= SFDEC_FLAG_DOVI_SDR;
	}
#endif

retry_decoder_candidate:
	width = video->width;
	height = video->height;
	int dovi_profile = effective_format == VIDEO_FORMAT_DOLBY_VISION ? video->dv_profile : 0;
	p->sfdec = sfdec_new(SFDEC_TYPE_MEDIACODEC,
			sfdec_codec,
			flags,
			&width, &height, video->rotation,
			video->duration * 1000, input_size,
			p->surface_handle,
			extradata, extradata_size,
			&pts_reorder, decoder_name, video->frame_rate_den, video->frame_rate_num,
			video->color_primaries, video->color_trc, video->color_space, video->color_range,
            video->hdr_static_info, video->hdr_static_info_size, dovi_profile);
	apply_rotation(p, video->rotation, width, height, &width, &height);

	if (!p->sfdec) {
		CLOG("sfdec_new failed codec=%d flags=0x%x decoder_name=%s w=%d h=%d",
			sfdec_codec, flags, decoder_name ? decoder_name : "(default)", width, height);
		if (effective_format == VIDEO_FORMAT_DOLBY_VISION) {
			serprintf("Dolby Vision decoder init failed: requested_profile=%d resolved_decoder=%s codec=%d flags=0x%x\n",
			          video->dv_profile,
			          decoder_name ? decoder_name : "(default)",
			          sfdec_codec,
			          flags);
		}
		goto next_decoder_candidate;
	}

	if (p->reorder_pts && (pts_force_reorder || pts_reorder)) {
		STREAM *s = dec->ctx;
		if( s && s->ro_ctx) {
			CLOG("pts_reorder");
			pts_ro_run(s->ro_ctx);
			p->reorder_pts = 0;
		}
	}
	// Some malformed HEVC streams declare B-frame reordering but carry decode-order
	// PTS (missing composition offsets). Preserve submitted timestamps in a FIFO so
	// they can replace non-monotonic MediaCodec output timestamps for that case.
	// With reordered input, use the same output checks as other codecs.
	p->pts_reorder_depth = video->reorder_depth;
	// Matroska VC-1 normally has decode-order timestamps only, so reference
	// pictures leave the decoder with a timestamp that is too early.
	p->pts_is_dts = effective_format == VIDEO_FORMAT_VC1;
	p->repair_decode_order_pts = (effective_format == VIDEO_FORMAT_HEVC || p->pts_is_dts) &&
		p->pts_reorder_depth > 0;
	p->pts_input_monotonic = 1;
	p->pts_input_seen = 0;
	p->pts_input_last = INT_MIN;
	p->vc1_last_display = -1;
	p->vc1_frame_ms = 0;
	p->pts_repair_logged = 0;
	video_pts_reset(&p->output_pts);
	p->input_eos = p->output_eos = 0;
	video_startup_watchdog_reset(&p->startup_watchdog, video->dv_bitstream_profile != 0);
	p->presentation_end_ns = 0;
	if( p->repair_decode_order_pts ) {
		CLOG("decode-order PTS repair armed: depth=%d", p->pts_reorder_depth);
	}
	int dovi_output = sfdec_dovi_active(p->sfdec);
	p->dovi_reshape = dovi_output != 0;
	p->dovi_nal_unit_size = video->dv_nal_unit_size;
	p->dovi_rpu_errors = 0;
	if (p->dovi_reshape && !p->dovi_state &&
	    !(p->dovi_state = amalloc(sizeof(*p->dovi_state))))
		p->dovi_reshape = 0;
	if (p->dovi_state)
		video_dovi_reshape_reset(p->dovi_state);
	video->dv_reshape_active = p->dovi_reshape;
	if (flags & SFDEC_FLAG_DOVI_RESHAPE)
		serprintf("Dolby Vision GPU reshaping: %s nal_unit_size=%d output=%s\n",
		          p->dovi_reshape ? "active" : "unavailable", p->dovi_nal_unit_size,
		          dovi_output == SFDEC_DOVI_SDR ? "SDR" : dovi_output ? "PQ" : "none");

	if (sfdec_start(p->sfdec) != 0) {
		CLOG("sfdec_start failed codec=%d flags=0x%x decoder_name=%s",
			sfdec_codec, flags, decoder_name ? decoder_name : "(default)");
		goto next_decoder_candidate;
	}

	if (decoder_name) {
		afree((void *)decoder_name);
		decoder_name = NULL;
	}

	p->num_frames = sfdec_max_frames;
	if (stream_alloc_frames( &p->frames, video->width, video->height, video->colorspace, STREAM_MEM_ANDROID, &p->num_frames) != 0) {
		CLOG("stream_alloc_frames failed");
		goto err;
	}
	frame_q_init(&p->locked.dec_q, "dec_q");
	frame_q_init(&p->locked.out_q, "out_q");
	frame_q_init(&p->locked.venc_q, "venc_q");
	frame_q_init(&p->locked.get_q, "get_q");

	pthread_mutex_init(&p->locked.mtx, NULL);
	pthread_condattr_t cond_attr;
	pthread_condattr_init(&cond_attr);
#ifndef __APPLE__
	pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
#endif
	pthread_cond_init(&p->locked.cond, &cond_attr);
	pthread_condattr_destroy(&cond_attr);
	p->locked.width = width;
	p->locked.height = height;
	p->locked.rotation = video->rotation;
	p->locked.run = 1;
	p->prev_paused = 0;
	p->pcm_startup_fast_owned = 0;
	p->pcm_startup_fast_blocked = 0;
	p->pause_start_ms = 0;
	p->pause_armed = 0;
	p->pcm_resume_pending = 0;
	p->pcm_resume_sample_stage = 0;
	p->mode1_phase_valid = 0;
	p->mode1_phase_frozen = 0;
	p->mode1_seek_pending = 0;
	p->mode1_resume_pending = 0;
	p->mode1_resume_slew = 0;
	p->mode1_sample_wall_ms = 0;
	p->render_offset_ns = -1;
	p->slew_active = 0;
	p->mode2_dynamic_fast_slew = 0;
	p->mode2_dynamic_settle_frames = 0;
	p->mode2_slew_frame_handle = NULL;
	p->mode2_slew_frame_time = INT_MIN;
	p->mode2_slew_frame_epoch = INT_MIN;
	p->pcm_startup_slew = 0;
	p->pcm_seek_startup_slew = 0;
	p->pcm_resume_slew = 0;
	p->pcm_resume_calibration_active = 0;
	p->pcm_startup_slew_frame_handle = NULL;
	p->pcm_startup_slew_frame_time = INT_MIN;
	p->pcm_startup_slew_frame_epoch = INT_MIN;
	p->target_offset_ns = 0;
	p->pending_reanchor = 0;
	p->pending_seek_reanchor = 0;
	p->last_seek_epoch = 0;
	p->last_audio_resume_pending = 0;
	p->snap_origin_time = 0;
	p->snap_origin_epoch = INT_MIN;
	speed_cadence_reset(&p->speed_cadence);
	p->hold_audio_active = 0;
	p->hold_audio_until_ms = 0;
	p->hold_audio_start_ms = 0;
	p->hold_audio_applied_ms = 0;
	STREAM *sctx = (STREAM *)dec->ctx;
	p->passthrough_cached = _is_passthrough(sctx);
	p->grace_until_ms = 0;
	p->last_user_av_delay = sctx ? sctx->av_delay : 0;
	p->effective_av_delay_ms = (sctx && sctx->av_delay > 0) ? sctx->av_delay : 0;

	VIDEO_PROPERTIES opened_video = *video;
	opened_video.format = effective_format;
	opened_video.fourcc = effective_fourcc;
	opened_video.colorspace = AV_IMAGE_HW;
	dec->video = &dec->_video;
	memcpy(dec->video, &opened_video, sizeof(VIDEO_PROPERTIES));

	XDM_id_flush( &p->XDM_ctx );
	XDM_ts_flush( &p->XDM_ctx );

	dec->is_open = 1;

	if (pthread_create(&p->dec_thread, 0, videodec_thread, p)) {
		videodec_close(dec);
		return 1;
	}
	p->dec_thread_started = 1;
	if (pthread_create(&p->sink_thread, 0, videosink_thread, p)) {
		videodec_close(dec);
		return 1;
	}
	p->sink_thread_started = 1;

	if( pneed_flush )
		*pneed_flush = 1;
	if( pneed_reorder )
		*pneed_reorder = 0;

	return 0;
next_decoder_candidate:
    if (p->sfdec) {
        sfdec_delete(p->sfdec);
        p->sfdec = NULL;
    }
    if (decoder_name && selection_mime && ++candidate_index < 16) {
        afree((void *)decoder_name);
        decoder_name = acodecs_get_video_decoder(selection_mime, selection_profile,
            video->width, video->height, selection_rate, candidate_index);
        if (decoder_name) {
            CLOG("retry hardware decoder candidate %d: %s", candidate_index, decoder_name);
            goto retry_decoder_candidate;
        }
    }
err:
	CLOG("open failed: format=%d %dx%d subfmt=%d profile=%d", video->format, video->width, video->height, video->subfmt, video->profile);
	if (decoder_name) afree((void *)decoder_name);
	if (p->sfdec) {
		sfdec_delete(p->sfdec);
		p->sfdec = NULL;
	}
	stream_free_frames(&(p->frames), p->num_frames);
	return 1;
}

static int videodec_close(STREAM_DEC_VIDEO *dec)
{
	if (!dec->is_open)
		return 1;
	CLOG();
	if (dec->priv) {
		int i;
		priv_t *p = (priv_t *) dec->priv;

DBGCV CLOG("sfdec_stop_input");
		sfdec_stop_input(p->sfdec);

DBGCV CLOG("stop thread");
		pthread_mutex_lock(&p->locked.mtx);
		p->locked.run = 0;
		add_state_l(p, THREAD_STATE_FLUSHING);

		pthread_cond_broadcast(&p->locked.cond);
		while (p->locked.state & (THREAD_STATE_READING|THREAD_STATE_WRITING|THREAD_STATE_RENDERING)) {
			pthread_cond_wait(&p->locked.cond, &p->locked.mtx);
		}
		pthread_mutex_unlock(&p->locked.mtx);

		int codec_flushed = sfdec_flush(p->sfdec) == 0;

		if (p->dec_thread_started) pthread_join(p->dec_thread, NULL);
		if (p->sink_thread_started) pthread_join(p->sink_thread, NULL);
		p->dec_thread_started = p->sink_thread_started = 0;

DBGCV CLOG("stop thread done");

		for (i = 0; i < p->num_frames; ++i) {
			if( codec_flushed ) {
				frame_discard_after_flush(p->sfdec, p->frames[i]);
			} else {
				frame_release(p->sfdec, p->frames[i]);
			}
		}

		sfdec_stop(p->sfdec);

		sfdec_delete(p->sfdec);
		p->sfdec = NULL;
		afree(p->dovi_state);
		p->dovi_state = NULL;
		p->dovi_reshape = 0;

		pthread_mutex_destroy(&p->locked.mtx);
		pthread_cond_destroy(&p->locked.cond);

		dec->is_open = 0;

		stream_free_frames(&(p->frames), p->num_frames);
		p->num_frames = 0;
	}

	STREAM *s = dec->ctx;
	if( s && s->ro_ctx) {
		pts_ro_stop(s->ro_ctx);
	}

 	return 0;
}

static int videodec_dec_in(STREAM_DEC_VIDEO *dec, VIDEO_FRAME **data_frame, int *pdecoded, int *ptime)
{
	priv_t *p = (priv_t *) dec->priv;
	VIDEO_FRAME *d = *data_frame;
	ssize_t ret;
	int error;

	if (pdecoded)
		*pdecoded = 0;

	if (ptime)
		*ptime = 0;

	error = videodec_get_error(p);
	if (error) {
CLOG("error!");
		return error;
	}

	pthread_mutex_lock(&p->locked.mtx);
	if( !p->locked.run || has_state_l(p, THREAD_STATE_FLUSHING) ) {
		pthread_mutex_unlock(&p->locked.mtx);
		return 0;
	}
	add_state_l(p, THREAD_STATE_WRITING);
	pthread_mutex_unlock(&p->locked.mtx);

	// MediaCodec must reorder original PTS, not values mapped at different
	// speeds while older access units were still buffered in the decoder.
	int media_time = d->media_time_valid ? d->media_time :
		(d->time == -1 ? -1 : TS_TO_RST_TIME(d->time, int));
	if (p->dovi_reshape && media_time != -1) {
		// The frame keeps the previous parameters when its RPU is missing.
		const unsigned char *rpu = NULL, *au = d->data[0];
		int rpu_size = 0;
		// MediaCodec input may already be Annex B although the container
		// (and dv_nal_unit_size) uses hvcC length prefixes.
		int annexb = d->size > 4 && au[0] == 0 && au[1] == 0 &&
		    (au[2] == 1 || (au[2] == 0 && au[3] == 1));
		int flush_gen = __atomic_load_n(&p->dovi_flush_gen, __ATOMIC_ACQUIRE);
		if (p->dovi_state_gen != flush_gen) {
			video_dovi_reshape_reset(p->dovi_state);
			p->dovi_state_gen = flush_gen;
		}
		if (video_dovi_find_hevc_nal(au, d->size, annexb ? 0 : p->dovi_nal_unit_size, VIDEO_DOVI_NAL_RPU,
		                             &rpu, &rpu_size) &&
		    video_dovi_reshape_update(p->dovi_state, rpu, rpu_size) == 0)
			sfdec_dovi_frame(p->sfdec, (int64_t)media_time * 1000, &p->dovi_state->params,
			                 sizeof(p->dovi_state->params));
		else if (p->dovi_rpu_errors++ == 0)
			serprintf("Dolby Vision GPU reshaping: no usable RPU at %d ms\n", media_time);
	}
	ret = sfdec_send_input(p->sfdec, d->data[0], d->size, (int64_t)media_time * 1000, d->type == I_VOP ? 1 : 0, 0);
	pthread_mutex_lock(&p->locked.mtx);
	if (ret < 0 || (ret > 0 && ret != d->size)) {
		p->locked.error = 1;
		pthread_cond_broadcast(&p->locked.cond);
	}
	if( ret == d->size && ret > 0 ) {
DBGCV CLOG("%c %8d: %d/%d", frame_type(d->type), d->time, ret, d->size);
		XDM_id_put( &p->XDM_ctx,  media_time, d->type, d->user_ID );
		if( p->repair_decode_order_pts ) {
			if( p->pts_input_seen > 0 && media_time < p->pts_input_last ) {
				p->pts_input_monotonic = 0;
			}
			if( p->pts_is_dts && p->pts_input_seen > 0 && p->pts_input_monotonic && p->pts_input_last >= 0 )
				p->vc1_frame_ms = media_time - p->pts_input_last;
			p->pts_input_last = media_time;
			p->pts_input_seen++;
		}
		if( !p->reorder_pts || p->repair_decode_order_pts ) {
			XDM_ts_put( &p->XDM_ctx, media_time );
		}
		if (p->reorder_pts)
			video_pts_submit(&p->output_pts, media_time);
	}
	videodec_check_startup_l(p, ret == d->size && ret > 0, ret == 0, 0);
	rm_state_l(p, THREAD_STATE_WRITING);
	pthread_mutex_unlock(&p->locked.mtx);
	if (pdecoded) {
		*pdecoded = ret > 0 ? ret : 0;
	}
//CLOG("<- decoded: %d", ret);
	return ret < 0 || (ret > 0 && ret != d->size) ? 1 : 0;
}

static int videodec_put_out(STREAM_DEC_VIDEO *dec, VIDEO_FRAME **pin_frame)
{
	priv_t *p = (priv_t*)dec->priv;
	int error;

	error = videodec_get_error(p);
	if (error)
		return error;
	if (pin_frame) {
		pthread_mutex_lock(&p->locked.mtx);
		frame_q_put(&p->locked.dec_q, *pin_frame);
		pthread_cond_broadcast(&p->locked.cond);
		pthread_mutex_unlock(&p->locked.mtx);
		*pin_frame = NULL;
	}

	return 0;
}

static int videodec_get_out(STREAM_DEC_VIDEO *dec, VIDEO_FRAME **pout_frame)
{
	priv_t *p = (priv_t*)dec->priv;
	int error;

	error = videodec_get_error(p);
	if (error)
		return error;
	pthread_mutex_lock(&p->locked.mtx);
	*pout_frame = frame_q_get(&p->locked.out_q);
	pthread_mutex_unlock(&p->locked.mtx);
	if (*pout_frame) {
		VIDEO_FRAME *f = *pout_frame;
		if (f->media_time_valid)
			f->time = RST_TO_TS_TIME(f->media_time, int);
		f->valid = 1;
	}
	return 0;
}

static int videodec_drain(STREAM_DEC_VIDEO *dec, VIDEO_FRAME **in,
	VIDEO_FRAME **out, int *done)
{
	priv_t *p = dec->priv;
	pthread_mutex_lock(&p->locked.mtx);
	if (!p->input_eos && !p->locked.error && p->locked.run &&
	    !has_state_l(p, THREAD_STATE_FLUSHING)) {
		add_state_l(p, THREAD_STATE_WRITING);
		pthread_mutex_unlock(&p->locked.mtx);
		int ret = sfdec_send_eos(p->sfdec);
		pthread_mutex_lock(&p->locked.mtx);
		if (ret < 0) p->locked.error = 1;
		else if (ret > 0) p->input_eos = 1;
		rm_state_l(p, THREAD_STATE_WRITING);
	}
	*done = p->output_eos && !frame_q_count(&p->locked.out_q);
	if (!*done) videodec_check_startup_l(p, 0, 0, 1);
	int ret = p->locked.error;
	pthread_mutex_unlock(&p->locked.mtx);
	return ret;
}

static int videodec_flush(STREAM_DEC_VIDEO *dec)
{
	int i;
	priv_t *p = (priv_t*)dec->priv;

DBGCV	CLOG();

	pthread_mutex_lock(&p->locked.mtx);
	p->mode2_cold_entry_until_ms = 0;
	p->render_generation++;
	p->render_offset_ns = -1;
	memset(&p->pcm_drift_history, 0, sizeof(p->pcm_drift_history));
	p->pcm_startup_fast_owned = 0;
	p->slew_active = 0;
	p->mode2_dynamic_fast_slew = 0;
	p->mode2_dynamic_settle_frames = 0;
	p->mode2_slew_frame_handle = NULL;
	p->mode2_slew_frame_time = INT_MIN;
	p->mode2_slew_frame_epoch = INT_MIN;
	p->pcm_startup_slew = 0;
	p->pcm_seek_startup_slew = 0;
	p->pcm_resume_slew = 0;
	p->pcm_resume_calibration_active = 0;
	p->pcm_startup_slew_frame_handle = NULL;
	p->pcm_startup_slew_frame_time = INT_MIN;
	p->pcm_startup_slew_frame_epoch = INT_MIN;
	p->target_offset_ns = 0;
	p->pending_reanchor = 0;
	p->pending_seek_reanchor = 0;
	p->last_seek_epoch = 0;
	p->last_audio_resume_pending = 0;
	p->snap_origin_time = 0;
	p->snap_origin_epoch = INT_MIN;
	speed_cadence_reset(&p->speed_cadence);
	p->hold_audio_active = 0;
	p->hold_audio_until_ms = 0;
	p->hold_audio_start_ms = 0;
	p->hold_audio_applied_ms = 0;

	add_state_l(p, THREAD_STATE_FLUSHING);
	p->pcm_resume_pending = 0;
	video_startup_watchdog_reset(&p->startup_watchdog, p->startup_watchdog.enabled);
	p->pcm_resume_sample_stage = 0;
	int keep_mode1_phase = p->s && p->s->seek_paused &&
		mode1_phase_matches_audio_l(p, p->s);
	p->mode1_phase_valid = keep_mode1_phase;
	p->mode1_phase_frozen = keep_mode1_phase;
	p->mode1_resume_pending = keep_mode1_phase;
	p->mode1_seek_pending = keep_mode1_phase;
	p->mode1_resume_slew = 0;
	p->mode1_sample_wall_ms = 0;
	while (p->locked.state & (THREAD_STATE_READING|THREAD_STATE_WRITING|THREAD_STATE_RENDERING)) {
		pthread_cond_wait(&p->locked.cond, &p->locked.mtx);
	}

	XDM_id_flush( &p->XDM_ctx );
	XDM_ts_flush( &p->XDM_ctx );
	p->pts_input_monotonic = 1;
	p->pts_input_seen = 0;
	p->pts_input_last = INT_MIN;
	p->vc1_last_display = -1;
	p->vc1_frame_ms = 0;
	p->pts_repair_logged = 0;
	video_pts_reset(&p->output_pts);
	__atomic_add_fetch(&p->dovi_flush_gen, 1, __ATOMIC_RELEASE);
	int codec_flushed = sfdec_flush(p->sfdec) == 0;
	if (!codec_flushed) p->locked.error = 1;
	p->input_eos = p->output_eos = 0;
	p->presentation_end_ns = 0;
	sfdec_seek_reset( p->sfdec );
DBGCV CLOG("MediaCodec seek reset");

	for (i = 0; i < p->num_frames; ++i) {
		if( codec_flushed ) {
			frame_discard_after_flush(p->sfdec, p->frames[i]);
		} else {
			frame_release(p->sfdec, p->frames[i]);
		}
		// No pre-flush output may masquerade as a decoded/presented frame.
		p->frames[i]->valid = 0;
		p->frames[i]->time = -1;
		p->frames[i]->media_time_valid = 0;
	}

	// Keep ownership and sink accounting intact: unconsumed decoder output
	// returns to the decoder, while submitted presentation frames return via
	// the sink's get queue. Never re-enqueue the whole frame array: some of its
	// containers belong to the engine's decode/display queues.
	VIDEO_FRAME *frame;
	while( (frame = frame_q_get(&p->locked.out_q)) ) {
		frame_q_put(&p->locked.dec_q, frame);
	}
	while( (frame = frame_q_get(&p->locked.venc_q)) ) {
		frame_q_put(&p->locked.get_q, frame);
	}
	// Empty containers retained by the decoder will only receive post-flush
	// output. Tag them now; they need not pass through put_out() again first.
	STREAM *s = dec->ctx;
	if (codec_flushed && s) {
		for (frame = frame_q_peek(&p->locked.dec_q); frame; frame = frame->next)
			frame->epoch = s->seek_epoch;
	}

	rm_state_l(p, THREAD_STATE_FLUSHING);

	pthread_mutex_unlock(&p->locked.mtx);

	return codec_flushed ? 0 : 1;
}

static int videodec_get_rc(STREAM_DEC_VIDEO *dec, STREAM_RC *rc)
{
	if( !rc )
		return 1;
	priv_t *p = (priv_t*)dec->priv;

	memset(rc, 0, sizeof(STREAM_RC));
	
	rc->num_frames = p->num_frames;

	rc->cpu_type   = SFDEC_MEDIACODEC;
	return 0;
}

static STREAM_SINK_VIDEO *videodec_get_sink(STREAM_DEC_VIDEO *dec)
{
	priv_t *p = (priv_t*)dec->priv;

	return videosink_new(p);
}

static int videodec_destroy(STREAM_DEC_VIDEO *dec)
{
	if (dec) {
		afree(dec->priv);
		afree(dec);
	}
	return 0;
} 

static int videodec_set_playback_speed(struct STREAM_DEC_VIDEO *dec, int den, int num) {
	priv_t *p = (priv_t*)dec->priv;
	// This is only a platform hint. Scheduler cadence/snap changes belong to
	// videosink_put_time(), alongside the committed timeline and audio anchor.
	int rc = sfdec_set_playback_speed(p->sfdec, den, num);
	DBGSI serprintf("sfdec2: set_playback_speed den=%d num=%d rc=%d\n", den, num, rc);
	return rc;
}


static STREAM_DEC_VIDEO *new_dec(void)
{ 
	static char name[] = "sfdec2";
	STREAM_DEC_VIDEO *dec = (STREAM_DEC_VIDEO *)acalloc(1, sizeof(STREAM_DEC_VIDEO));
	
	if (!dec)
		return NULL;

	dec->name	= name;
	dec->destroy	= videodec_destroy;
	dec->open	= videodec_open;
	dec->close	= videodec_close;
	dec->dec_in	= videodec_dec_in;
	dec->put_out	= videodec_put_out;
	dec->get_out	= videodec_get_out;
	dec->flush	= videodec_flush;
	dec->drain = videodec_drain;
	dec->get_rc	= videodec_get_rc;
	dec->get_sink	= videodec_get_sink;
	dec->async	= 1;
    dec->set_playback_speed = videodec_set_playback_speed;

	if (!(dec->priv = acalloc(1, sizeof(priv_t)))) {
		CLOG("cannot alloc priv");
		afree(dec);
		return NULL;
	}

	return dec;
}

static void sfdec2_reset_sync_state_on_seek_locked( STREAM *s )
{
	if( !s || !s->video_sink || !s->video_sink->priv )
		return;
	if( !s->video_sink->name || strcmp( s->video_sink->name, "sfdec2" ) != 0 )
		return;

	priv_t *p = (priv_t*) s->video_sink->priv;
	pthread_mutex_lock( &p->locked.mtx );
	p->mode2_cold_entry_until_ms = 0;
	p->render_generation++;
	p->at_clock_active = 0;
	p->at_clock_handoff_pending = 0;
	p->venc_put_time = 0;
	p->venc_ref_time = 0;
	p->sched_start_off_ns = 0;
	p->sched_start_mono_ns = 0;
	p->sched_last_off_ns = 0;
	p->sched_last_mono_ns = 0;
	p->sched_late = 0;
	p->sched_debt_ns = 0;

	// Reset android_sync timeline offsets
	p->pcm_resume_pending = 0;
	p->pcm_resume_sample_stage = 0;
	int keep_mode1_phase = s->seek_paused && mode1_phase_matches_audio_l(p, s);
	p->mode1_phase_valid = keep_mode1_phase;
	p->mode1_phase_frozen = keep_mode1_phase;
	p->mode1_resume_pending = keep_mode1_phase;
	p->mode1_seek_pending = keep_mode1_phase;
	p->mode1_resume_slew = 0;
	p->mode1_sample_wall_ms = 0;
	p->render_offset_ns = -1;
	memset(&p->pcm_drift_history, 0, sizeof(p->pcm_drift_history));
	p->pcm_startup_fast_owned = 0;
	p->render_offset_from_audio = 0;
	p->slew_active = 0;
	p->mode2_dynamic_fast_slew = 0;
	p->mode2_dynamic_settle_frames = 0;
	p->mode2_slew_frame_handle = NULL;
	p->mode2_slew_frame_time = INT_MIN;
	p->mode2_slew_frame_epoch = INT_MIN;
	p->pcm_startup_slew = 0;
	p->pcm_seek_startup_slew = 0;
	p->pcm_seek_startup_speed_epoch = s->audio_speed_diag_epoch;
	p->pcm_resume_slew = 0;
	p->pcm_resume_calibration_active = 0;
	p->pcm_startup_slew_frame_handle = NULL;
	p->pcm_startup_slew_frame_time = INT_MIN;
	p->pcm_startup_slew_frame_epoch = INT_MIN;
	p->target_offset_ns = 0;
	p->pending_reanchor = 0;
	p->pending_seek_reanchor = 1;
	p->last_seek_epoch = 0;
	p->last_audio_resume_pending = 0;
	p->snap_origin_time = 0;
	p->snap_origin_epoch = INT_MIN;
	speed_cadence_reset(&p->speed_cadence);
	p->grace_until_ms = 0;
	p->hold_audio_active = 0;
	p->hold_audio_until_ms = 0;
	p->hold_audio_start_ms = 0;
	p->hold_audio_applied_ms = 0;
	// A seek establishes a new render timeline even while playback remains
	// paused. Resume must only preserve time elapsed since that new timeline,
	// not add the full pre-seek pause duration to it.
	if( p->pause_armed ) {
		p->pause_start_ms = atime64();
		DBGSI serprintf("android_sync: pause baseline rebased after seek at %lld\n",
			(long long)p->pause_start_ms);
	}

	p->last_user_av_delay = s->av_delay;
	p->effective_av_delay_ms = s->av_delay > 0 ? s->av_delay : 0;
	pthread_mutex_unlock( &p->locked.mtx );
}

static void sfdec2_android_sync_on_pause_locked( STREAM *s, int paused )
{
	if( !s || !s->video_sink || !s->video_sink->priv )
		return;
	if( !s->video_sink->name || strcmp( s->video_sink->name, "sfdec2" ) != 0 )
		return;
	// The sink's private state is owned by the decoder. An open-error cleanup
	// must not let a stale sink reach this hook after that decoder was destroyed.
	if( !s->video_dec || !s->video_dec->is_open ||
	    !s->video_dec->name || strcmp( s->video_dec->name, "sfdec2" ) != 0 ||
	    s->video_dec->priv != s->video_sink->priv )
		return;

	int passthrough = s->audio_sink && s->audio_sink->get_passthrough ?
		s->audio_sink->get_passthrough(s) : 0;
	int preserves_output = audio_interface_pause_preserves_output(s->audio_ctx);
	int mode1_preserves_output = passthrough == 1 && preserves_output;
	priv_t *p = (priv_t*) s->video_sink->priv;
	pthread_mutex_lock( &p->locked.mtx );
	int preserve_mode1_phase = mode1_preserves_output &&
		mode1_phase_matches_audio_l(p, s) && p->render_offset_ns != -1 &&
		p->render_offset_from_audio && !s->seek_paused &&
		!s->audio_start_pending && !p->pending_seek_reanchor && !p->mode1_seek_pending;
	int preserve_pcm_slew = !passthrough && preserves_output &&
		p->pcm_resume_slew && p->pcm_startup_slew && pcm_resume_matches_audio_l(p, s);
	if( paused ) {
		video_startup_watchdog_suspend(&p->startup_watchdog);
		p->mode2_cold_entry_until_ms = 0;
		p->pcm_drift.samples = 0;
		memset(&p->pcm_drift_history, 0, sizeof(p->pcm_drift_history));
		p->pcm_startup_fast_owned = 0;
		p->pcm_startup_fast_blocked = 1;
		p->at_clock_handoff_pending = 0;
		p->pcm_resume_sample_stage = 0;
		p->pcm_resume_calibration_active = 0;
		speed_cadence_reset(&p->speed_cadence);
		if( preserve_mode1_phase ) {
			if( !p->mode1_phase_frozen ) {
				// Do not let a partial startup-refinement window become resume
				// evidence. Later interrupted resume windows remain preserved.
				p->mode1_sample_wall_ms = 0;
				p->mode1_phase_frozen = 1;
			}
			p->mode1_resume_pending = 1;
		} else {
			p->mode1_sample_wall_ms = 0;
		}
		if( p->mode1_resume_slew ) {
			// Freeze an already measured correction while paused. Apply its
			// residual at resume, before producers release new video frames.
			// Discard it if a seek or output change has invalidated its phase.
			if( !preserve_mode1_phase )
				p->mode1_resume_slew = 0;
			p->slew_active = 0;
		}

		p->pcm_resume_pending = 0;
		// Freeze a measured resume target instead of cancelling convergence
		// on each tap. Cold-start and invalidated corrections are still reset.
		if( p->pcm_startup_slew ) {
			p->slew_active = 0;
			p->pending_reanchor = 0;
		}
		if( preserve_pcm_slew ) {
			p->render_generation++;
		} else {
			p->pcm_startup_slew = 0;
			p->pcm_seek_startup_slew = 0;
			p->pcm_resume_slew = 0;
		}
		p->pcm_startup_slew_frame_handle = NULL;
		p->pcm_startup_slew_frame_time = INT_MIN;
		p->pcm_startup_slew_frame_epoch = INT_MIN;
		int active = (s->audio_time > 0 || s->video_time > 0);
		if( !active ) {
			p->pause_start_ms = 0;
			p->pause_armed = 0;
			pthread_mutex_unlock( &p->locked.mtx );
			return;
		}
		p->pause_start_ms = atime64();
		p->pause_armed = 1;
		DBGSI serprintf("android_sync: pause start at %lld\n", (long long)p->pause_start_ms);
		pthread_mutex_unlock( &p->locked.mtx );
		return;
	}

	if( !p->pause_armed ) {
		DBGSI serprintf("android_sync: resume shift skipped (pause not armed)\n");
		p->pause_start_ms = 0;
		pthread_mutex_unlock( &p->locked.mtx );
		return;
	}

	DBGSI serprintf("android_sync: resume check audio_time=%d video_time=%d diff=%d\n",
		s->audio_time, s->video_time, s->video_time - s->audio_time);
	DBGSI serprintf("android_sync: resume state offset=%lld pending=%d seek_epoch=%d\n",
		(long long)p->render_offset_ns, p->pending_reanchor, s->seek_epoch);
	if( !passthrough && s->audio && s->audio->valid &&
		!s->seek_paused && !s->audio_start_pending && !p->pending_seek_reanchor ) {
		p->pcm_resume_pending = 1;
	}

	// If audio_time is stale vs video_time, invalidate audio timing and re-anchor on first post-resume audio.
	if( s->audio_time >= 0 && s->video_time >= 0 && (s->video_time - s->audio_time) > 500 ) {
		DBGSI serprintf("android_sync: resume invalidates stale audio_time (a=%d v=%d)\n",
			s->audio_time, s->video_time);
		s->audio_time = -1;
		s->sync_a_time = -1;
		p->render_offset_ns = -1;
		p->render_offset_from_audio = 0;
		p->mode1_phase_valid = 0;
		p->mode1_phase_frozen = 0;
		p->mode1_seek_pending = 0;
		p->mode1_resume_pending = 0;
		p->mode1_sample_wall_ms = 0;
		if( p->mode1_resume_slew ) {
			p->mode1_resume_slew = 0;
			p->slew_active = 0;
		}
		if( p->pcm_resume_slew ) {
			p->pcm_resume_slew = 0;
			p->pcm_startup_slew = 0;
			p->pcm_seek_startup_slew = 0;
			p->slew_active = 0;
		}
		p->pause_start_ms = 0;
		p->pause_armed = 0;
		pthread_mutex_unlock( &p->locked.mtx );
		return;
	}

	if( p->pcm_resume_slew ) {
		if( preserve_pcm_slew ) {
			int frame_ms = s->video && s->video->msPerFrame > 0 ? s->video->msPerFrame : 33;
			INT64 limit = MIN(100000000LL,
				(INT64)(frame_ms * p->video_timeline.inv_speed * 2000000.0));
			INT64 pause_ns = p->pause_start_ms > 0 ?
				MAX(0LL, atime64() - p->pause_start_ms) * 1000000LL : 0;
			INT64 residual = p->target_offset_ns - p->render_offset_ns;
			// The pause shift below must cover any backward correction, even
			// for a tap shorter than two frames. Retain the rest for the slew.
			INT64 correction = MAX(-MIN(limit, pause_ns), MIN(limit, residual));
			p->render_offset_ns += correction;
			p->render_generation++;
			p->pcm_resume_slew = p->target_offset_ns != p->render_offset_ns;
			p->pcm_startup_slew = p->pcm_resume_slew;
			p->pcm_seek_startup_slew = 0;
			p->slew_active = p->pcm_resume_slew;
			DBGSI serprintf("android_sync: PCM resume applies paused correction=%lldus remaining=%lldus\n",
				(long long)(correction / 1000), (long long)((residual - correction) / 1000));
		} else {
			p->pcm_resume_slew = 0;
			p->pcm_startup_slew = 0;
			p->pcm_seek_startup_slew = 0;
			p->slew_active = 0;
		}
	}

	if( p->mode1_resume_slew ) {
		if( preserve_mode1_phase ) {
			// Recover measured phase at the resume boundary, rather than
			// repeatedly cancelling it. Bound the step to two video frames
			// (at most 100ms); larger residuals keep the normal per-frame slew.
			int frame_ms = s->video && s->video->msPerFrame > 0 ? s->video->msPerFrame : 33;
			INT64 limit = MIN(100000000LL, (INT64)frame_ms * 2000000LL);
			INT64 residual = p->target_offset_ns - p->render_offset_ns;
			INT64 correction = MAX(-limit, MIN(limit, residual));
			p->render_offset_ns += correction;
			p->render_generation++;
			p->mode1_resume_slew = p->target_offset_ns != p->render_offset_ns;
			p->slew_active = p->mode1_resume_slew;
			DBGSI serprintf("android_sync: mode1 resume applies paused correction=%lldus remaining=%lldus\n",
				(long long)(correction / 1000), (long long)((residual - correction) / 1000));
		} else {
			p->mode1_resume_slew = 0;
			p->slew_active = 0;
		}
	}
	if( !preserve_mode1_phase )
		p->mode1_sample_wall_ms = 0;

	// Shift render_offset_ns by paused duration to avoid fast catch-up on resume.
	if( p->pause_start_ms > 0 && p->render_offset_ns != -1 ) {
		int64_t resume_ms = atime64();
		int64_t pause_ms = resume_ms - p->pause_start_ms;
		if( pause_ms > 0 ) {
			p->render_offset_ns += (int64_t)pause_ms * 1000000LL;
			// Keep an in-flight correction relative to the shifted timeline.
			// Otherwise its old target slews the preserved offset back toward
			// the pre-pause wall clock.
			p->target_offset_ns += (int64_t)pause_ms * 1000000LL;
			if( preserve_mode1_phase && p->mode1_sample_wall_ms > 0 ) {
				// Preserve running time and accepted media already observed. A
				// sequence of short play intervals must not restart the refill
				// window forever. Move its wall reference and minimum together
				// so time spent paused cannot qualify as queue-refill evidence.
				p->mode1_sample_wall_ms += pause_ms;
				p->mode1_sample_offset_ns += pause_ms * 1000000LL;
				p->mode1_sample_crossed_pause = 1;
			}
			if( p->venc_ref_time > 0 ) {
				// put_time drift is measured from venc_ref_time. Exclude the
				// same paused wall interval from that reference, otherwise the
				// first resumed write can classify a long pause as hard drift
				// and undo the preserved Mode 2 renderer phase.
				int64_t paused_ref_start = MAX( p->pause_start_ms, p->venc_ref_time );
				int64_t ref_pause_ms = resume_ms - paused_ref_start;
				if( ref_pause_ms > 0 ) {
					p->venc_ref_time += ref_pause_ms;
				}
			}
			if( p->last_mode2_dynamic_active ) {
				// The first compressed writes after play refill AudioTrack and can
				// move heard time by tens of milliseconds. Finish that explicit
				// resume transition promptly instead of leaving the steady 0.2ms
				// path to modulate video cadence for several seconds.
				p->mode2_dynamic_slew = 1;
				p->mode2_dynamic_fast_slew = 1;
				p->mode2_dynamic_settle_frames = 0;
				p->mode2_slew_frame_handle = NULL;
				p->mode2_slew_frame_time = INT_MIN;
				p->mode2_slew_frame_epoch = INT_MIN;
			}
			DBGSI serprintf("android_sync: resume shift offset by %lldms -> %lld\n",
				(long long)pause_ms, (long long)p->render_offset_ns);
		}
	} else {
		DBGSI serprintf("android_sync: resume shift skipped (pause_start=%lld offset=%lld)\n",
			(long long)p->pause_start_ms, (long long)p->render_offset_ns);
	}
	p->pause_start_ms = 0;
	p->pause_armed = 0;
	pthread_mutex_unlock( &p->locked.mtx );
}

#define OMXC_REGISTER( format, mangler ) \
STREAM_REGISTER_DEC_VIDEO( format, 0, MAXW, MAXH, SFDEC_MEDIACODEC, new_dec, "sfdec2", mangler );

#ifdef CONFIG_OMX_MPEG2
//OMXC_REGISTER( VIDEO_FORMAT_MPEG, &stream_video_mangler_MPEG2 );
#endif
#ifdef CONFIG_OMX_MPEG4
OMXC_REGISTER( VIDEO_FORMAT_MPG4, NULL );
#endif
#ifdef CONFIG_OMX_H264
OMXC_REGISTER( VIDEO_FORMAT_H264, &stream_video_mangler_H264 );
#endif
#ifdef CONFIG_OMX_HEVC
OMXC_REGISTER( VIDEO_FORMAT_HEVC, NULL );
OMXC_REGISTER( VIDEO_FORMAT_DOLBY_VISION, NULL );
#endif
#ifdef CONFIG_OMX_WMV
OMXC_REGISTER( VIDEO_FORMAT_WMV3, NULL );
OMXC_REGISTER( VIDEO_FORMAT_VC1, NULL );
#endif
#ifdef CONFIG_OMX_RV3040
//OMXC_REGISTER( VIDEO_FORMAT_RV40, NULL );
//OMXC_REGISTER( VIDEO_FORMAT_RV30, NULL );
#endif
#ifdef CONFIG_OMX_VP6
//OMXC_REGISTER( VIDEO_FORMAT_VP6, NULL );
#endif
#ifdef CONFIG_OMX_VP7
//OMXC_REGISTER( VIDEO_FORMAT_VP7, NULL );
#endif
#ifdef CONFIG_OMX_VP8
OMXC_REGISTER( VIDEO_FORMAT_VP8, NULL );
#endif
#ifdef CONFIG_OMX_VP9
OMXC_REGISTER( VIDEO_FORMAT_VP9, NULL );
OMXC_REGISTER( VIDEO_FORMAT_AV1, NULL );
#endif

#ifdef DEBUG_MSG
static STREAM_REG_DEC_VIDEO reg_mpeg2 = { VIDEO_FORMAT_MPEG, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", &stream_video_mangler_MPEG2 };
static STREAM_REG_DEC_VIDEO reg_mpeg4 = { VIDEO_FORMAT_MPG4, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_h264  = { VIDEO_FORMAT_H264, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", &stream_video_mangler_H264 };
static STREAM_REG_DEC_VIDEO reg_hevc  = { VIDEO_FORMAT_HEVC, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_wmv3  = { VIDEO_FORMAT_WMV3, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_vc1   = { VIDEO_FORMAT_VC1,  0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_rv4   = { VIDEO_FORMAT_RV40, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_rv3   = { VIDEO_FORMAT_RV30, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_vp8   = { VIDEO_FORMAT_VP8, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_vp9   = { VIDEO_FORMAT_VP9, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };
static STREAM_REG_DEC_VIDEO reg_av1   = { VIDEO_FORMAT_AV1, 0, MAXW, MAXH, 0, DSP3, new_dec, "sfdec", NULL };

static void _reg_sfc() 
{
serprintf("register OMX for VIDEO_FORMAT_MPEG\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_MPEG );
	stream_register_dec_video( &reg_mpeg2 );
serprintf("register OMX for VIDEO_FORMAT_MPG4\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_MPG4 );
	stream_register_dec_video( &reg_mpeg4 );
serprintf("register OMX for VIDEO_FORMAT_H264\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_H264 );
	stream_register_dec_video( &reg_h264 );
serprintf("register OMX for VIDEO_FORMAT_HEVC\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_HEVC );
	stream_register_dec_video( &reg_hevc );
serprintf("register OMX for VIDEO_FORMAT_WMV3\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_WMV3 );
	stream_register_dec_video( &reg_wmv3 );
serprintf("register OMX for VIDEO_FORMAT_VC1\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_VC1 );
	stream_register_dec_video( &reg_vc1 );
serprintf("register OMX for VIDEO_FORMAT_RV40\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_RV40 );
	stream_register_dec_video( &reg_rv4 );
serprintf("register OMX for VIDEO_FORMAT_RV30\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_RV30 );
	stream_register_dec_video( &reg_rv3 );
serprintf("register OMX for VIDEO_FORMAT_VP8\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_VP8 );
	stream_register_dec_video( &reg_vp8 );
serprintf("register OMX for VIDEO_FORMAT_VP9\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_VP9 );
	stream_register_dec_video( &reg_vp9 );
serprintf("register OMX for VIDEO_FORMAT_AV1\r\n");
	stream_unregister_dec_video( VIDEO_FORMAT_AV1 );
	stream_register_dec_video( &reg_av1 );
}

DECLARE_DEBUG_COMMAND_VOID( "regsfcc", _reg_sfc );
#endif

/* The private scheduler mutex cannot protect the lifetime of the sink itself.
 * All external entry points first exclude sink close/delete. */
void sfdec2_refresh_sched_anchor(STREAM *s)
{
	if (!s) return;
	pthread_mutex_lock(&s->video_sink_mutex);
	if (s->video_sink && s->video_sink->is_open)
		sfdec2_refresh_sched_anchor_locked(s);
	pthread_mutex_unlock(&s->video_sink_mutex);
}

int sfdec2_request_pcm_startup_correction(STREAM *s, int heard_ts, INT64 sample_ns)
{
	if (!s) return 0;
	int applied = 0;
	pthread_mutex_lock(&s->video_sink_mutex);
	if (s->video_sink && s->video_sink->is_open)
		applied = sfdec2_request_pcm_startup_correction_locked(s, heard_ts, sample_ns);
	pthread_mutex_unlock(&s->video_sink_mutex);
	return applied;
}

void sfdec2_reset_sync_state_on_seek(STREAM *s)
{
	if (!s) return;
	pthread_mutex_lock(&s->video_sink_mutex);
	if (s->video_sink && s->video_sink->is_open)
		sfdec2_reset_sync_state_on_seek_locked(s);
	pthread_mutex_unlock(&s->video_sink_mutex);
}

void sfdec2_android_sync_on_pause(STREAM *s, int paused)
{
	if (!s) return;
	pthread_mutex_lock(&s->video_sink_mutex);
	if (s->video_sink && s->video_sink->is_open)
		sfdec2_android_sync_on_pause_locked(s, paused);
	pthread_mutex_unlock(&s->video_sink_mutex);
}

#endif

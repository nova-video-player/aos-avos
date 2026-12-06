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

#include "app_av.h"
#include "avos_mp.h"
#include "avos_mp_priv.h"
#include "browse.h"
#include "debug.h"
#include "device_config.h"
#include "global.h"
#include "ac3_recode.h"
#include "image.h"
#include "stream.h"
#include "util.h"
#include "sub_engine_registry.h"

extern int libavos_get_ac3_recoding_enabled(void);

#define DBG if(Debug[DBG_VIDEO_PLAYER])
#define DBG2 if(Debug[DBG_VIDEO_PLAYER] > 1)

#define MPLOG(fmt, ...) serprintf("%p|%s: " fmt "\n", mp, __FUNCTION__, ##__VA_ARGS__)

// Subtitle engine clock. Returns the engine's own timeline (see the TIMING CONTRACT in sub_format.h):
// RST ms (real stream / media time -- the domain of the UI seek bar, stream_get_time_default()) with
// the user's subtitle delay applied, or -1 when there is no valid clock yet.
//
// s->video_time / s->audio_time are TS (time-scaled: ts = rst / speed), so they are mapped back
// through the timeline anchor -- reading them raw made external cues drift at any speed other than 1x.
// subtitle_offset is in rst ms, so it is subtracted here, in rst, exactly once (the same expression
// stream_parser_ffmpeg.c's _subtitle_switch_time() uses).
//
// EXTERNAL TEXT tracks (srt/vtt/smi/sub/mpl2/ass) are fed with their raw file times, and the user's
// subtitle ratio (Player.setSubtitleRatio: 1 = 25025/24000, 2 = 24000/25025) is applied HERE, to the
// clock: a cue whose scaled start is t*n/d is shown once (rst - delay) >= t*n/d, i.e. once
// (rst - delay) * d/n >= t. That is the same visibility rule the old per-cue scaling gave, but it is
// live (a change takes effect immediately, no re-feed) and it covers ASS, which cannot be scaled cue
// by cue. Internal tracks carry no ratio, and external BITMAP tracks (VobSub/PGS) are scaled at
// lookup time in stream_sub_ext_get_gfx_data(), so neither is touched here.
static int64_t engine_clock_cb(void *ctx) {
	STREAM *s = (STREAM *)ctx;
	if (!s) return -1;

	int ts = (s->video && s->video->valid) ? s->video_time : s->audio_time;
	if (ts < 0) return -1;  // stream_sync_init() / seek reset: no clock yet

	int64_t t = TS_TO_RST_TIME(ts, int64_t) - s->subtitle_offset;
	if (t < 0) t = 0;

	const int n = s->subtitle_ratio_n, d = s->subtitle_ratio_d;
	if (n > 0 && d > 0 && n != d &&
	    s->subtitle && s->subtitle->valid && s->subtitle->ext && !s->subtitle->gfx)
		t = t * d / n;

	return t;
}

static int stream_buffer_size = 24;

struct avos_mp_video {
	STREAM *s;
	int abort;
	int last_seekable;
	int last_pauseable;
	int last_duration;
	int buffered_pos;
	int width;
	int height;
	int aspect_n;
	int aspect_d;
	int sub_enabled;
};

static void send_state_msg(avos_mp_t *mp, avos_mp_video_t *video)
{
	if (!video->last_seekable)
		avos_mp_sendevent(mp, MEDIA_INFO, MEDIA_INFO_NOT_SEEKABLE, 0);
}

static void send_stream_error(avos_mp_t *mp, avos_mp_video_t *video)
{
	const char *msg = video->s->video_error_qualifier == VEQ_SEE_DESCRIPTION ? video->s->video_error_desc : NULL;
	/*
	 * error < 1000: generic error,
	 * error >= 1000: avos error,
	 * so, add 1000 to avos specific error
	 */
	avos_mp_sendevent_msg(mp, MEDIA_ERROR, MEDIA_ERROR_VE_NO_ERROR + video->s->video_error,
	    MEDIA_ERROR_VEQ_NONE + video->s->video_error_qualifier, msg);
}

static void send_metadata(avos_mp_t *mp, avos_mp_video_t *video, int notify)
{
	int decoder = MP_DECODER_ANY;

	if (video->s->video_dec) {
		switch (video->s->video_dec->cpu) {
			case STREAM_CPU_ARM2:
				decoder = MP_DECODER_HW_OMX;
				break;
			case STREAM_CPU_DSP2:
				decoder = MP_DECODER_HW_SFDEC_OMXCODEC;
				break;
			case STREAM_CPU_DSP3:
				decoder = MP_DECODER_HW_SFDEC_MEDIACODEC;
				break;
			case STREAM_CPU_DSP4:
				decoder = MP_DECODER_HW_OMXPLUS;
				break;
			default:
				decoder = MP_DECODER_SW;
				break;
		}
	}
	int changed = avos_mp_fillmetadata(mp,
	    TYPE_VID,
	    video->s->size,
	    &video->s->tag,
	    &video->s->av,
	    NULL,
	    video->last_duration,
	    video->last_seekable,
	    video->last_pauseable,
	    decoder);
	if (changed && notify) {
		MPLOG("changed");
		avos_mp_sendevent(mp, MEDIA_INFO, MEDIA_INFO_METADATA_UPDATE, 0);
	}
}

static int is_stream_seekable(avos_mp_t *mp, avos_mp_video_t *video)
{
	int new_seekable;

	new_seekable = stream_seekable(video->s);
	if (new_seekable != video->last_seekable) {
		DBG MPLOG("stream: seekable state changed: %d", new_seekable);
		video->last_seekable = new_seekable;
		send_state_msg(mp, video);
	}
	return new_seekable;
}

static int is_stream_pauseable(avos_mp_t *mp, avos_mp_video_t *video)
{
	int new_pauseable;

	new_pauseable = stream_pauseable(video->s);
	if (new_pauseable != video->last_pauseable) {
		DBG MPLOG("stream: pauseable state changed: %d", new_pauseable);
		video->last_pauseable = new_pauseable;
		send_state_msg(mp, video);
	}
	return new_pauseable;
}

static void stream_msg_cb(STREAM *s, STREAM_MESSAGE message)
{
	avos_mp_t *mp = (avos_mp_t *)stream_get_user_ctx(s);
	avos_mp_video_t *video = avos_mp_getvideo(mp);
	VIDEO_PROPERTIES *vp;

	DBG MPLOG("%d", message);
	switch (message) {
	case STREAM_AUDIO_OUTPUT_AC3_RECODE:
		avos_mp_sendevent(mp, MEDIA_INFO, MEDIA_INFO_AUDIO_OUTPUT_COMPRESSED, AC3_RECODE_MAX_DELAY_MS);
		break;
	case STREAM_AUDIO_OUTPUT_PCM:
	case STREAM_AUDIO_OUTPUT_COMPRESSED:
		avos_mp_sendevent(mp, MEDIA_INFO, MEDIA_INFO_AUDIO_OUTPUT_COMPRESSED,
			message == STREAM_AUDIO_OUTPUT_COMPRESSED);
		break;
	case STREAM_VIDEO_PROPS_CHANGED:
		vp = &video->s->av.video[0];
		if (video->aspect_n != vp->aspect_n || video->aspect_d != vp->aspect_d) {
			video->aspect_n = vp->aspect_n;
			video->aspect_d = vp->aspect_d;
			avos_mp_sendevent(mp, MEDIA_SET_VIDEO_ASPECT, video->aspect_n, video->aspect_d);
		}
		if (video->width != vp->width || video->height != vp->height) {
			video->width = vp->width;
			video->height = vp->interlaced == VIDEO_INTERLACED_ONE_FIELD ? vp->height * 2 : vp->height;
			avos_mp_sendevent(mp, MEDIA_SET_VIDEO_SIZE, video->width, video->height);
		}
		break;
	case STREAM_AUDIO_PROPS_CHANGED:
	case STREAM_SUB_PROPS_CHANGED:
	case STREAM_DECODER_CHANGED:
		send_metadata(mp, video, 1);
		break;
	default:
		break;
	}

}
static void stream_stop_handler(STREAM *s)
{
	avos_mp_t *mp = (avos_mp_t *)stream_get_user_ctx(s);
	avos_mp_video_t *video = avos_mp_getvideo(mp);

	DBG MPLOG();
	if (!video)
		return;
	if (video->s->video_error != VE_NO_ERROR) {
		send_stream_error(mp, video);
	} else {
		avos_mp_sendevent(mp, MEDIA_PLAYBACK_COMPLETE, 0, 0);
	}
}

static int stream_abort_handler(void *ctx)
{
	avos_mp_t *mp = (avos_mp_t *)stream_get_user_ctx((STREAM *) ctx);
	avos_mp_video_t *video = avos_mp_getvideo(mp);
	return !video || __atomic_load_n(&video->abort, __ATOMIC_ACQUIRE);
}

static void stream_progress_handler(STREAM *s, int total, int progress)
{
	avos_mp_t *mp = (avos_mp_t *)stream_get_user_ctx(s);
	avos_mp_sendevent(mp, MEDIA_BUFFERING_UPDATE, 100 * progress / total, 0);
}

STREAM_SINK_VIDEO *stream_sink_video_FAKE_new(void);

avos_mp_video_t *avos_mp_video_create()
{
	return acalloc(1, sizeof(avos_mp_video_t));
}

int avos_mp_video_destroy(avos_mp_video_t **video)
{
	afree(*video);
	*video = NULL;
	return AVOS_ERR_OK;
}

int avos_mp_video_open(avos_mp_t *mp, avos_mp_video_t *video, STREAM_URL *src, int etype, void *surface_handle, int starttime)
{
	int _flags = STREAM_PAUSED;
	VIDEO_PROPERTIES *vp;
	const char *subtitle_path = device_config_get_subtitlepath();
	int decoder = device_config_get_decoder();

	if (!(video->s = stream_new())) {
		MPLOG("error: stream_new");
		return AVOS_ERR;
	}
	stream_set_user_ctx(video->s, mp);
	if (!is_local_file(src->url)) {
		_flags |= STREAM_FILE_NONLOCAL;
		/* NETWORK_ROOT is fuse, don't send buffered position when video come from fuse */
		if (strstr(src->url, NETWORK_ROOT) == NULL)
			video->buffered_pos = 1;
		else
			_flags |= STREAM_MULTI;
	} else {
		_flags |= STREAM_MULTI;
	}
	if (_flags & STREAM_FILE_NONLOCAL) {
		stream_set_buffer_size(video->s, get_default_stream_buffer_size()); // use less memory for NONLOCAL playback
	} else if ( !device_has_hdd() ) {
		stream_set_buffer_size(video->s, get_default_stream_buffer_size()); // use less memory for S units
	}

	if (subtitle_path) {
		const char *sub_urls[] = { subtitle_path, NULL };
		stream_set_subtitle_url(video->s, sub_urls);
	}
	switch (decoder) {
		case MP_DECODER_ANY:
			stream_set_cpu_priority(video->s, STREAM_CPU_ANY);
			break;
		case MP_DECODER_SW:
			stream_set_cpu_priority(video->s, STREAM_CPU_ARM);
			break;
		case MP_DECODER_HW_OMX:
			stream_set_cpu_priority(video->s, STREAM_CPU_ARM2);
			break;
		case MP_DECODER_HW_OMXPLUS:
			stream_set_cpu_priority(video->s, STREAM_CPU_DSP4);
			break;
		case MP_DECODER_HW_SFDEC_OMXCODEC:
			stream_set_cpu_priority(video->s, STREAM_CPU_DSP2);
			break;
		case MP_DECODER_HW_SFDEC_MEDIACODEC:
			stream_set_cpu_priority(video->s, STREAM_CPU_DSP3);
			break;

	}

	stream_set_max_video_dimensions(video->s, VIDEO_MAX_WIDTH, VIDEO_MAX_HEIGHT);
	stream_set_message_cb(video->s, stream_msg_cb);
	stream_set_stop_handler(video->s, stream_stop_handler);
	stream_set_abort_handler(video->s, stream_abort_handler);
	stream_set_progress_handler(video->s, stream_progress_handler);
	stream_set_audio_filter_level(video->s, 0, 0 );
	if (starttime) {
		stream_set_start_time(video->s, starttime);
	}

	stream_set_surface_handle(video->s, surface_handle);

	if (stream_open(video->s, src, etype, _flags)) {
		MPLOG("stream_open() failed: %d", video->s->video_error);
		if (video->s->video_error == VE_NO_ERROR)
			video->s->video_error = VE_ERROR;
		goto stream_err;
	}

	AV_set_state(AV_PLAYING, TYPE_VID, 0, video->s, NULL);
	if (stream_start(video->s)) {
		MPLOG("stream_start() failed");
		if (video->s->video_error == VE_NO_ERROR)
			video->s->video_error = VE_ERROR;
		goto stream_err;
	}

	video->last_seekable = stream_seekable(video->s);
	video->last_pauseable = stream_pauseable(video->s);
	stream_get_current_time(video->s, &video->last_duration);

	vp = &video->s->av.video[0];
	video->aspect_n = vp->aspect_n;
	video->aspect_d = vp->aspect_d;
	avos_mp_sendevent(mp, MEDIA_SET_VIDEO_ASPECT, video->aspect_n, video->aspect_d);
	video->width = vp->width;
	video->height = vp->interlaced == VIDEO_INTERLACED_ONE_FIELD ? vp->height * 2 : vp->height;
	avos_mp_sendevent(mp, MEDIA_SET_VIDEO_SIZE, video->width, video->height);

	is_stream_seekable(mp, video);
	is_stream_pauseable(mp, video);
	send_metadata(mp, video, 0);
	send_state_msg(mp, video);

	stream_set_volume(video->s, 100, 100);
	// Acquire a reference-counted handle to whatever SUB_ENGINE Java currently
	// has published. Unlike the old raw g_sub_engine copy, this is guaranteed
	// safe to hold for the STREAM's entire lifetime: nativeDestroy() on the
	// Java side cannot free the underlying engine while this STREAM (or any
	// other acquirer) still holds a reference -- see sub_engine_registry.h.
	// Must be matched by exactly one sub_engine_registry_release() in
	// avos_mp_video_close() below.
	video->s->sub_engine = (void*)sub_engine_registry_acquire();

	// Use the isolated instance
	if (video->s->sub_engine) {
		sub_engine_start((SUB_ENGINE*)video->s->sub_engine, engine_clock_cb, video->s);
	}

	return AVOS_ERR_OK;
stream_err:
	// The command worker reports failure after checking for cancellation.
	return AVOS_ERR;
}

// Return true when the stream error is handled, including silent user aborts.
// Called by the open completion path while close/cancellation is excluded.
int avos_mp_video_report_open_error(avos_mp_t *mp, avos_mp_video_t *video)
{
	if (!video->s || video->s->video_error == VE_NO_ERROR)
		return 0;
	if (video->s->video_error != VE_USER_ABORT) {
		send_metadata(mp, video, 0);
		send_stream_error(mp, video);
	}
	return 1;
}

int avos_mp_video_close(avos_mp_t *mp, avos_mp_video_t *video)
{
	MPLOG();

	// Capture the engine pointer BEFORE stream_delete() below frees/nulls
	// video->s -- stream_delete(&video->s) invalidates video->s itself, so
	// reading video->s->sub_engine after that call is either a no-op (if it
	// nulls the pointer, silently skipping sub_engine_close_track() and
	// leaking the active backend -- SSA's ass_track/ass_renderer/ass_library
	// and its style backups, or GFX's cached current_frame) or a
	// use-after-free (if it doesn't). Snapshotting it here removes the
	// dependency on video->s surviving past stream_delete() entirely.
	SUB_ENGINE *sub_engine = (video->s && video->s->sub_engine) ? (SUB_ENGINE*)video->s->sub_engine : NULL;

	// Stop the subtitle engine clock FIRST: its clock_ctx is the raw STREAM*
	// (video->s) that stream_delete() frees below, so the render thread must
	// stop dereferencing it (via engine_clock_cb) before that happens.
	if (sub_engine) sub_engine_stop(sub_engine);
	if (video->s) {
		AV_set_state(AV_STOPPED, 0, 0, NULL, NULL);
		stream_stop(video->s);
		stream_delete(&video->s);
	}
	// Close the subtitle track only AFTER the stream -- and its background
	// subtitle-decode thread (stream_sub_dec_thread in stream_subtitle.c) --
	// is fully torn down. Closing it earlier (right after sub_engine_stop, as
	// the first pass at this fix did) left a window where that thread could
	// still be mid-loop and call back into sub_engine_open_track()/feed()
	// with this video's own subtitle data, re-populating the (still-referenced)
	// engine's active track right after we'd just cleared it -- so the next video
	// could still inherit stale state. Waiting until the stream (and its
	// thread) is actually gone removes that window. We use the snapshotted
	// sub_engine pointer here (not video->s->sub_engine) since video->s is
	// no longer valid at this point.
	if (sub_engine) sub_engine_close_track(sub_engine);

	// Release the reference acquired in avos_mp_video_open(). Must happen
	// last, after every other use of `sub_engine` above. If nativeDestroy() on
	// the Java side already retracted this engine (it does not wait), this is
	// the release that drops the last reference and runs the deferred destroy,
	// on this thread. Safe to call with sub_engine == NULL.
	sub_engine_registry_release(sub_engine);

	return AVOS_ERR_OK;
}

int avos_mp_video_abort(avos_mp_t *mp, avos_mp_video_t *video)
{
	__atomic_store_n(&video->abort, 1, __ATOMIC_RELEASE);
	return AVOS_ERR_OK;
}

void stream_un_pause_from_jni( STREAM *s, int was_paused );

int avos_mp_video_start(avos_mp_t *mp, avos_mp_video_t *video)
{
	// NEW: Unpause the subtitle engine
	if (video->s && video->s->sub_engine) sub_engine_set_paused((SUB_ENGINE*)video->s->sub_engine, 0);
	if (stream_is_paused(video->s))
		stream_un_pause_from_jni(video->s, 0);
	else if (!is_stream_pauseable(mp, video))
		stream_audio_unmute(video->s);
	return AVOS_ERR_OK;
}

int avos_mp_video_pause(avos_mp_t *mp, avos_mp_video_t *video)
{
	// NEW: Pause the subtitle engine
	if (video->s && video->s->sub_engine) sub_engine_set_paused((SUB_ENGINE*)video->s->sub_engine, 1);
	if (is_stream_pauseable(mp, video))
		stream_pause(video->s);
	else
		stream_audio_mute(video->s);
	return AVOS_ERR_OK;
}

int avos_mp_video_isplaying(avos_mp_t *mp, avos_mp_video_t *video, int *ret)
{
	*ret = !stream_is_paused(video->s);
	return AVOS_ERR_OK;
}

int avos_mp_video_seek(avos_mp_t *mp, avos_mp_video_t *video, uint32_t pos)
{
	if (is_stream_seekable(mp, video)) {
		int wind_start, stream_total = 0, dir;

		wind_start = stream_get_current_pos(video->s, &stream_total);
		dir = pos >= wind_start ? STREAM_SEEK_FORWARD : STREAM_SEEK_BACKWARD;
		serprintf("avos_mp_video:avos_mp_video_seek current_pos=%d to pos=%d direction=%d\n", wind_start, pos, dir);
		stream_seek_pos(video->s, pos, dir, STREAM_SEEK_RELAXED );
	}
	return AVOS_ERR_OK;
}

void avos_mp_video_supersede_seek_preview(avos_mp_video_t *video)
{
	if (video && video->s)
		stream_seek_preview_supersede(video->s);
}

int avos_mp_video_getpos(avos_mp_t *mp, avos_mp_video_t *video, uint32_t *ret)
{
	*ret = stream_get_current_time(video->s, &video->last_duration);
	is_stream_seekable(mp, video);
	is_stream_pauseable(mp, video);
	if (video->last_duration == 0) {
		int total, pos;
		pos = stream_get_current_pos(video->s, &total);
		avos_mp_sendevent(mp, MEDIA_RELATIVE_POSITION_UPDATE,
		    (uint32_t) ((double)(pos/(double)total) * 1000), 0);
	} else if (video->buffered_pos) {
		avos_mp_sendevent(mp, MEDIA_BUFFERING_UPDATE,
		    100 * stream_get_buffered_pos(video->s, NULL) / video->last_duration, 0);
	}
	return AVOS_ERR_OK;
}

int avos_mp_video_getduration(avos_mp_t *mp, avos_mp_video_t *video, uint32_t *ret)
{
	stream_get_current_time(video->s, &video->last_duration);
	*ret = video->last_duration;
	return AVOS_ERR_OK;
}

int avos_mp_video_getaudiosessionid(avos_mp_t *mp, avos_mp_video_t *video, uint32_t *ret)
{
	*ret = stream_get_audio_session_id(video->s);
	return AVOS_ERR_OK;
}

int avos_mp_video_setaudiotrack(avos_mp_t *mp, avos_mp_video_t *video, int track, int *ret)
{
	*ret = stream_set_audio_stream(video->s, track) == 0 ? 1 : 0;

	if (*ret && stream_get_current_audio_stream(video->s) != track)
		*ret = 0;
	return AVOS_ERR_OK;
}

int avos_mp_video_refreshaudiooutput(avos_mp_t *mp, avos_mp_video_t *video)
{
	return stream_refresh_audio_stream(video->s) == 0 ? AVOS_ERR_OK : AVOS_ERR;
}

int avos_mp_video_checksubtitles(avos_mp_t *mp, avos_mp_video_t *video)
{
	return stream_check_subtitles(video->s) == 0 ? AVOS_ERR_OK : AVOS_ERR;
}

int avos_mp_video_setsubtitletrack(avos_mp_t *mp, avos_mp_video_t *video, int track, int *ret)
{
	// Locked snapshot of av.subs_max (subtitle_table_lock, stream.h) --
	// stream_set_subtitle_stream() rechecks this itself, so a value gone
	// stale by then is still caught there.
	int subs_max;
	pthread_mutex_lock( &video->s->subtitle_table_lock );
	subs_max = video->s->av.subs_max;
	pthread_mutex_unlock( &video->s->subtitle_table_lock );

	if (track < 0 || track >= subs_max) {
		video->sub_enabled = 0;
		*ret = 1;
		// Clear the screen and keep it cleared: closing the engine backend is
		// not enough, the subtitle decode thread would reopen and feed the
		// selected track on its next pass (e.g. after the startup seek).
		stream_disable_subtitles(video->s);
	} else {
		if (video->sub_enabled && track == video->s->av.subs &&
		    video->s->subtitle->valid && !video->s->subtitle->ext) {
			*ret = 1;
			return AVOS_ERR_OK;
		}
		video->sub_enabled = 1;
		*ret = stream_set_subtitle_stream(video->s, track) == 0 ? 1 : 0;
		// DO NOT open the track here! stream_subtitle.c will natively open it
		// when the first packet arrives. (Closing the *previous* track is no
		// longer deferred, though -- stream_set_subtitle_stream() now closes
		// the old engine backend itself before returning, instead of leaving
		// it active until the new track's first packet shows up.)
	}
	return AVOS_ERR_OK;
}

int avos_mp_video_setsubtitledelay(avos_mp_t *mp, avos_mp_video_t *video, int delay)
{
	stream_set_subtitle_offset(video->s, delay);
	return AVOS_ERR_OK;
}

int avos_mp_video_setsubtitleratio(avos_mp_t *mp, avos_mp_video_t *video, uint32_t n, uint32_t d)
{
	stream_set_subtitle_ratio(video->s, n, d);
	return AVOS_ERR_OK;
}

int avos_mp_video_setaudiofilter(avos_mp_t *mp, avos_mp_video_t *video, int n, int night_on)
{
	// Pass user's audio boost and night mode settings directly to the filter
	// The audio filter chain (compress -> AC3 -> AGC) handles AC3 recoding correctly
	return stream_set_audio_filter_level(video->s, n, night_on) == 0 ?
		AVOS_ERR_OK : AVOS_ERR;
}

int avos_mp_video_setavdelay(avos_mp_t *mp, avos_mp_video_t *video, int delay)
{
	return stream_set_av_delay(video->s, delay) == 0 ? AVOS_ERR_OK : AVOS_ERR;
}

int avos_mp_video_setavspeed(avos_mp_t *mp, avos_mp_video_t *video, float speed)
{
	return stream_set_av_speed(video->s, speed) == 0 ? AVOS_ERR_OK : AVOS_ERR;
}

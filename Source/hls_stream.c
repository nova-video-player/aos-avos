/*
 * Copyright 2026 Courville Software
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


#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/mem.h>

#include "hls_stream.h"
#include "stream_manifest.h"
#include "sub_tracks.h"

#define MAX_SUB_TRACKS 16

typedef struct {
	STREAM_MANIFEST *m;
	int              track;
} TrackRef;

struct HLS_STREAM {
	HLS_FETCH       *v, *a;          // a: the audio kept in files of its own, if any
	STREAM_MANIFEST *manifest;
	TrackRef         ref[MANIFEST_TRACKS];
	HLS_FETCH_PARAMS params;

	AVFormatContext *vctx, *actx;    // the demuxers of the first segments
	AVFormatContext *all;            // what the parser sees, with a
	int              audio_index;    // index of the audio stream in all
	int              audio_src;      // and in actx
	int              probed;

	AVPacket        *vp, *ap;        // next packet of each, when has_*
	int              has_v, has_a, done_v, done_a;
	int              need_floor;     // after a seek: audio before the first video packet is dropped
	int64_t          floor_us;

	// subtitle tracks of the manifest, given as streams after the others
	SUB_TRACK       *subs[MAX_SUB_TRACKS];
	int64_t          sub_start[MAX_SUB_TRACKS];   // cursor: where the last cue given began
	int              sub_done[MAX_SUB_TRACKS];    // and how many cues of that start were given
	int              nb_subs;
	int              sub_index;                   // index in all of the first one
	int64_t          sub_base_ms;                 // where the media starts, for times from the start
};

static void open_subs( HLS_STREAM *s, const SUB_SOURCE *sources, int nb )
{
	int i;

	for( i = 0; i < nb && s->nb_subs < MAX_SUB_TRACKS; i++ ) {
		SUB_TRACK *t = sub_track_open( &sources[i], s->params.http, s->params.interrupt, s->params.opaque );

		if( t ) {
			s->subs[s->nb_subs] = t;
			s->sub_start[s->nb_subs] = INT64_MIN;
			s->nb_subs++;
		}
	}
}

static HLS_MEDIA *track_load( void *opaque, int variant, int force )
{
	TrackRef *t = opaque;
	return t->m->load( t->m, t->track, variant, force );
}

static int track_filter( void *opaque, int variant, const HLS_SEGMENT *segment, uint8_t **data, size_t *size )
{
	TrackRef *t = opaque;
	return t->m->filter( t->m, t->track, variant, segment, data, size );
}

static int is_playlist( const char *url )
{
	return url && strcasestr( url, ".m3u8" );
}

HLS_STREAM *hls_stream_open( const char *url, const HLS_FETCH_PARAMS *params, const char **why_not )
{
	HLS_STREAM *s = av_mallocz( sizeof(*s) );
	STREAM_MANIFEST_IO io;
	int kind = stream_manifest_kind( url );
	SUB_SOURCE *sources = NULL;
	int nb_sources = 0;

	if( !s )
		return NULL;
	s->params = *params;
	if( kind == 0 ) {
		if( !is_playlist( url ) ) {
			av_free( s );
			if( why_not )
				*why_not = "not an adaptive stream";
			return NULL;
		}
		io.http = params->http;
		io.interrupt = params->interrupt;
		io.opaque = params->opaque;
		io.audio_track = params->audio_track;
		nb_sources = hls_subtitle_sources( url, &io, &sources );
		s->manifest = hls_manifest_open( url, &io, why_not );
		if( s->manifest ) {
			kind = 3;
			goto manifest;
		}
		if( params->fixed_bandwidth > 0 || params->audio_track > 0 ) {
			// a quality the user chose on a playlist the fetcher plays only when it is on the whole: FFmpeg's demuxer
			av_free( s );
			sub_sources_free( sources, nb_sources );
			if( why_not )
				*why_not = "a quality is chosen";
			return NULL;
		}
		s->v = hls_fetch_open( url, params, why_not );
		if( !s->v ) {
			av_free( s );
			sub_sources_free( sources, nb_sources );
			return NULL;
		}
		if( !hls_fetch_is_live( s->v ) )
			open_subs( s, sources, nb_sources );
		sub_sources_free( sources, nb_sources );
		return s;
	}
	io.http = params->http;
	io.interrupt = params->interrupt;
	io.opaque = params->opaque;
	io.audio_track = params->audio_track;
	s->manifest = kind == 1 ? dash_open( url, &io, why_not ) : smooth_open( url, &io, why_not );
	if( !s->manifest ) {
		av_free( s );
		return NULL;
	}
	if( kind == 1 && !s->manifest->live )
		open_subs( s, s->manifest->subs, s->manifest->nb_subs );
manifest:
	{
		STREAM_MANIFEST *m = s->manifest;
		int primary = m->tracks[MANIFEST_VIDEO] ? MANIFEST_VIDEO : MANIFEST_AUDIO;
		HLS_FETCH_SOURCE src;

		memset( &src, 0, sizeof(src) );
		s->ref[primary].m = m;
		s->ref[primary].track = primary;
		src.master = m->tracks[primary];
		src.load = track_load;
		src.filter = m->filter ? track_filter : NULL;
		src.opaque = &s->ref[primary];
		src.audio = primary == MANIFEST_AUDIO;
		src.start_ms = -1;
		s->v = hls_fetch_open_source( &src, params, why_not );
		if( !s->v )
			goto fail;
		if( primary == MANIFEST_VIDEO && m->tracks[MANIFEST_AUDIO] ) {
			s->ref[MANIFEST_AUDIO].m = m;
			s->ref[MANIFEST_AUDIO].track = MANIFEST_AUDIO;
			src.master = m->tracks[MANIFEST_AUDIO];
			src.opaque = &s->ref[MANIFEST_AUDIO];
			src.audio = 1;
			// a live stream starts where the video does
			src.start_ms = hls_fetch_is_live( s->v ) ? hls_fetch_start_ms( s->v ) : -1;
			s->a = hls_fetch_open_source( &src, params, why_not );
			if( !s->a )
				goto fail;
		}
	}
	if( kind == 3 && !hls_fetch_is_live( s->v ) )
		open_subs( s, sources, nb_sources );
	sub_sources_free( sources, nb_sources );
	return s;
fail:
	sub_sources_free( sources, nb_sources );
	hls_stream_close( &s );
	return NULL;
}

static int64_t packet_us( const AVFormatContext *ctx, const AVPacket *p )
{
	int64_t ts = p->dts != AV_NOPTS_VALUE ? p->dts : p->pts;
	if( ts == AV_NOPTS_VALUE )
		return AV_NOPTS_VALUE;
	return av_rescale_q( ts, ctx->streams[p->stream_index]->time_base, AV_TIME_BASE_Q );
}

static int copy_stream( AVFormatContext *to, const AVStream *from )
{
	AVStream *st = avformat_new_stream( to, NULL );
	int ret;

	if( !st )
		return AVERROR(ENOMEM);
	ret = avcodec_parameters_copy( st->codecpar, from->codecpar );
	if( ret < 0 )
		return ret;
	st->id = from->id;
	st->time_base = from->time_base;
	st->start_time = from->start_time;
	st->duration = from->duration;
	st->nb_frames = from->nb_frames;
	st->avg_frame_rate = from->avg_frame_rate;
	st->r_frame_rate = from->r_frame_rate;
	st->sample_aspect_ratio = from->sample_aspect_ratio;
	st->disposition = from->disposition;
	return av_dict_copy( &st->metadata, from->metadata, 0 );
}

static int open_second( HLS_STREAM *s, AVFormatContext *proto )
{
	AVDictionary *opts = NULL;
	int ret;

	s->actx = avformat_alloc_context();
	if( !s->actx )
		return AVERROR(ENOMEM);
	s->actx->interrupt_callback = proto->interrupt_callback;
	ret = hls_fetch_open_input( s->a, &s->actx, &opts );
	av_dict_free( &opts );
	if( ret < 0 )
		return ret;
	return avformat_find_stream_info( s->actx, NULL );
}

int hls_stream_open_input( HLS_STREAM *s, AVFormatContext **fmt, AVDictionary **options )
{
	AVFormatContext *all;
	unsigned i;
	int ret;

	if( !s->a && !s->nb_subs )
		return hls_fetch_open_input( s->v, fmt, options );
	s->vctx = *fmt;
	ret = hls_fetch_open_input( s->v, &s->vctx, options );
	if( ret < 0 ) {
		*fmt = NULL;
		s->vctx = NULL;
		return ret;
	}
	*fmt = NULL;
	ret = avformat_find_stream_info( s->vctx, NULL );
	if( ret < 0 )
		return ret;
	if( s->a ) {
		ret = open_second( s, s->vctx );
		if( ret < 0 )
			return ret;
	} else {
		s->done_a = 1;
	}
	// the parser gets one context with the streams of both. It has no demuxer of its own: what it
	// reads comes from hls_stream_read().
	all = avformat_alloc_context();
	if( !all )
		return AVERROR(ENOMEM);
	all->interrupt_callback = s->vctx->interrupt_callback;
	all->max_delay = s->vctx->max_delay;
	all->iformat = s->vctx->iformat;
	for( i = 0; i < s->vctx->nb_streams; i++ ) {
		ret = copy_stream( all, s->vctx->streams[i] );
		if( ret < 0 )
			goto fail;
	}
	s->audio_index = -1;
	for( i = 0; s->a && i < s->actx->nb_streams; i++ ) {
		if( s->actx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ) {
			s->audio_index = all->nb_streams;
			s->audio_src = i;
			ret = copy_stream( all, s->actx->streams[i] );
			if( ret < 0 )
				goto fail;
			// packets of this stream carry the index it has in actx
			s->actx->streams[i]->discard = AVDISCARD_DEFAULT;
			if( s->manifest && s->manifest->audio_language )
				av_dict_set( &all->streams[s->audio_index]->metadata, "language", s->manifest->audio_language, 0 );
			if( s->manifest && s->manifest->audio_title )
				av_dict_set( &all->streams[s->audio_index]->metadata, "title", s->manifest->audio_title, 0 );
			break;
		}
	}
	if( s->a && s->audio_index < 0 ) {
		ret = AVERROR_STREAM_NOT_FOUND;
		goto fail;
	}
	all->start_time = s->vctx->start_time;
	if( s->a && s->actx->start_time != AV_NOPTS_VALUE && (all->start_time == AV_NOPTS_VALUE || s->actx->start_time < all->start_time) )
		all->start_time = s->actx->start_time;
	all->duration = s->vctx->duration;
	all->bit_rate = s->vctx->bit_rate + (s->a ? s->actx->bit_rate : 0);
	// the subtitle tracks of the manifest: WebVTT cues, in milliseconds
	s->sub_index = all->nb_streams;
	for( i = 0; i < (unsigned)s->nb_subs; i++ ) {
		AVStream *st = avformat_new_stream( all, NULL );
		const char *language = sub_track_language( s->subs[i] ), *title = sub_track_title( s->subs[i] );

		if( !st ) {
			ret = AVERROR(ENOMEM);
			goto fail;
		}
		st->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
		st->codecpar->codec_id = AV_CODEC_ID_WEBVTT;
		st->time_base = (AVRational){ 1, 1000 };
		if( language )
			av_dict_set( &st->metadata, "language", language, 0 );
		if( title )
			av_dict_set( &st->metadata, "title", title, 0 );
	}
	s->sub_base_ms = all->start_time != AV_NOPTS_VALUE ? all->start_time / 1000 : 0;
	av_dict_copy( &all->metadata, s->vctx->metadata, 0 );
	s->all = all;
	s->probed = 1;
	s->need_floor = 0;
	s->floor_us = AV_NOPTS_VALUE;
	s->vp = av_packet_alloc();
	s->ap = av_packet_alloc();
	if( !s->vp || !s->ap )
		return AVERROR(ENOMEM);
	*fmt = all;
	return 0;
fail:
	avformat_free_context( all );
	return ret;
}

int hls_stream_probed( const HLS_STREAM *s )
{
	return s->probed;
}

void hls_stream_close_input( HLS_STREAM *s, AVFormatContext **fmt )
{
	if( !*fmt )
		return;
	if( s->probed && *fmt == s->all ) {
		// not a demuxer: it only describes the streams
		avformat_free_context( s->all );
		s->all = NULL;
		avformat_close_input( &s->vctx );
		avformat_close_input( &s->actx );
		*fmt = NULL;
		return;
	}
	avformat_close_input( fmt );
}

// Fills the next packet of the video side or the audio side. 0 when there is one or nothing more
// is coming, an error to give up.
static int fill_video( HLS_STREAM *s )
{
	int ret;

	if( s->has_v || s->done_v )
		return 0;
	ret = hls_fetch_read( s->v, s->vp );
	if( ret == AVERROR_EOF ) {
		s->done_v = 1;
		return 0;
	}
	if( ret < 0 )
		return ret;
	s->has_v = 1;
	return 0;
}

static int fill_audio( HLS_STREAM *s )
{
	while( !s->has_a && !s->done_a ) {
		int ret = hls_fetch_read( s->a, s->ap );
		if( ret < 0 ) {
			if( ret == AVERROR_EXIT )
				return ret;
			// the audio failed for good: the video goes on without it
			s->done_a = 1;
			return 0;
		}
		if( s->ap->stream_index != s->audio_src ) {
			av_packet_unref( s->ap );
			continue;
		}
		if( s->need_floor || s->floor_us != AV_NOPTS_VALUE ) {
			int64_t us = packet_us( s->actx, s->ap );
			if( s->floor_us != AV_NOPTS_VALUE && us != AV_NOPTS_VALUE && us < s->floor_us ) {
				av_packet_unref( s->ap );
				continue;
			}
		}
		s->has_a = 1;
	}
	return 0;
}

// Where a cue of a track starts on the timeline of the packets, in milliseconds
static int64_t cue_ms( const HLS_STREAM *s, const SUB_CUE *c )
{
	return c->absolute ? c->start_ms : c->start_ms + s->sub_base_ms;
}

// Gives the next cue that starts before the packet at before_us, as a packet. 0 when there is none.
static int give_subtitle( HLS_STREAM *s, int64_t before_us, AVPacket *packet )
{
	int i, best = -1;
	SUB_CUE cue, best_cue = { 0 };

	for( i = 0; i < s->nb_subs; i++ ) {
		int fresh = s->sub_start[i] == INT64_MIN;

		if( !sub_track_next( s->subs[i], fresh ? INT64_MIN + 1 : s->sub_start[i], fresh ? 0 : s->sub_done[i], &cue ) )
			continue;
		if( best < 0 || cue_ms( s, &cue ) < cue_ms( s, &best_cue ) ) {
			best = i;
			best_cue = cue;
		}
	}
	if( best < 0 )
		return 0;
	if( before_us != AV_NOPTS_VALUE && cue_ms( s, &best_cue ) * 1000 > before_us )
		return 0;
	if( av_new_packet( packet, strlen( best_cue.text ) ) < 0 )
		return 0;
	memcpy( packet->data, best_cue.text, packet->size );
	packet->stream_index = s->sub_index + best;
	packet->pts = packet->dts = cue_ms( s, &best_cue );
	packet->duration = best_cue.dur_ms;
	packet->flags |= AV_PKT_FLAG_KEY;
	if( s->sub_start[best] == best_cue.start_ms )
		s->sub_done[best]++;
	else {
		s->sub_start[best] = best_cue.start_ms;
		s->sub_done[best] = 1;
	}
	return 1;
}

int hls_stream_read( HLS_STREAM *s, AVPacket *packet )
{
	int ret;

	if( !s->probed )
		return hls_fetch_read( s->v, packet );
	ret = fill_video( s );
	if( ret < 0 )
		return ret;
	if( s->need_floor && s->has_v ) {
		s->floor_us = packet_us( s->vctx, s->vp );
		s->need_floor = 0;
	}
	if( s->need_floor && s->done_v )
		s->need_floor = 0;
	ret = fill_audio( s );
	if( ret < 0 )
		return ret;
	if( s->has_v && s->has_a ) {
		int64_t v = packet_us( s->vctx, s->vp ), a = packet_us( s->actx, s->ap );
		if( v != AV_NOPTS_VALUE && a != AV_NOPTS_VALUE && a < v )
			goto give_audio;
		goto give_video;
	}
	if( s->has_v )
		goto give_video;
	if( s->has_a )
		goto give_audio;
	return AVERROR_EOF;
give_video:
	if( s->nb_subs && give_subtitle( s, packet_us( s->vctx, s->vp ), packet ) )
		return 0;
	av_packet_move_ref( packet, s->vp );
	s->has_v = 0;
	return 0;
give_audio:
	if( s->nb_subs && give_subtitle( s, packet_us( s->actx, s->ap ), packet ) )
		return 0;
	av_packet_move_ref( packet, s->ap );
	packet->stream_index = s->audio_index;
	s->has_a = 0;
	return 0;
}

// Subtitles go on from the cue showing at ts_us
static void seek_subtitles( HLS_STREAM *s, int64_t ts_us )
{
	int i;

	for( i = 0; i < s->nb_subs; i++ ) {
		// the first cue not over at ts_us: the cursor is just before it
		int64_t start = INT64_MIN + 1;
		int done = 0;
		SUB_CUE cue;

		s->sub_start[i] = INT64_MIN;
		s->sub_done[i] = 0;
		while( sub_track_next( s->subs[i], start, done, &cue ) ) {
			if( (cue_ms( s, &cue ) + cue.dur_ms) * 1000 > ts_us )
				break;
			if( cue.start_ms == start ) {
				done++;
			} else {
				start = cue.start_ms;
				done = 1;
			}
			s->sub_start[i] = start;
			s->sub_done[i] = done;
		}
	}
}

int hls_stream_seek( HLS_STREAM *s, int64_t ts_us )
{
	int ret = hls_fetch_seek( s->v, ts_us );

	if( ret >= 0 && s->nb_subs )
		seek_subtitles( s, ts_us );
	if( ret >= 0 && s->probed && !s->a ) {
		// one stream and the subtitles: only the next video packet to drop
		if( s->has_v )
			av_packet_unref( s->vp );
		s->has_v = s->done_v = 0;
	}
	if( ret < 0 || !s->a )
		return ret;
	if( s->has_v )
		av_packet_unref( s->vp );
	if( s->has_a )
		av_packet_unref( s->ap );
	s->has_v = s->has_a = s->done_v = s->done_a = 0;
	s->floor_us = AV_NOPTS_VALUE;
	s->need_floor = 1;
	return hls_fetch_seek( s->a, ts_us );
}

int64_t hls_stream_duration_ms( const HLS_STREAM *s )
{
	return hls_fetch_duration_ms( s->v );
}

int hls_stream_is_live( const HLS_STREAM *s )
{
	return hls_fetch_is_live( s->v );
}

int hls_stream_switches( const HLS_STREAM *s )
{
	return hls_fetch_switches( s->v );
}

void hls_stream_close( HLS_STREAM **ps )
{
	HLS_STREAM *s = *ps;

	if( !s )
		return;
	*ps = NULL;
	// demuxers still open here (a failed open) go before the fetchers they read from
	avformat_close_input( &s->vctx );
	avformat_close_input( &s->actx );
	hls_fetch_close( &s->v );
	hls_fetch_close( &s->a );
	av_packet_free( &s->vp );
	av_packet_free( &s->ap );
	{
		int i;
		for( i = 0; i < s->nb_subs; i++ )
			sub_track_close( &s->subs[i] );
	}
	stream_manifest_free( s->manifest );
	av_free( s );
}

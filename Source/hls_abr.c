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

// ************************************************************
//
//	Adaptive quality for HLS
//
//	The variants of a master playlist cover the same timeline, and
//	FFmpeg starts fetching one, at the current position, as soon as
//	its streams and program are no longer discarded. Both are then read side by
//	side, lowest timestamp first. To switch:
//	- enable the new variant and drop what it delivers,
//	- from the next key frame of the new variant, hold its packets while
//	  the old one finishes its segment, then queue them after it, so
//	  that no frame is missing or played twice,
//	- unwant the old one when it has delivered up to that key frame.
//	  FFmpeg stops reading an unwanted variant at once, not at the end
//	  of its segment, so this cannot be done earlier.
//	The decoder is left open: it follows the new resolution from the
//	parameter sets in the stream.
//
//	That needs both to be read at once, which FFmpeg cannot do with
//	fragmented MP4: its MP4 reader does not resume once a variant has
//	been stopped, only a seek resets it. There the switch waits for the
//	current segment to be read out, which costs nothing as FFmpeg
//	already has it whole, then seeks the demuxer to the next one with
//	the new variant enabled instead. Live streams cannot be sought,
//	so live fragmented MP4 keeps the quality it opened with.
//
//	Segments of different variants have to start at the same times
//	with a key frame, as the HLS authoring rules require. Otherwise
//	the picture freezes for a moment at a switch.
//
// ************************************************************

#include "hls_abr.h"

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <stdlib.h>
#include <string.h>

#define MAX_RUNGS          16
#define MAX_AUDIO          8
#define MAX_HELD           512

// all in ms unless said otherwise
#define MIN_SWITCH_GAP     8000
#define RATE_WINDOW        10000
#define RATE_MIN_SPAN      4000
#define RATE_SHORT_SPAN    2000    // enough to tell that a low buffer is running out
#define RATE_STEP          250
#define RATE_POINTS        (RATE_WINDOW / RATE_STEP + 8)
#define IDLE_GAP           500     // not reading for longer means the player was not asking
#define FULL_MEMORY        500    // the queues are considered full this long after they were
#define LOW_BUFFER_MIN     4000
#define LOW_BUFFER_MAX     15000
#define PANIC_BUFFER       1500
#define UP_WAIT_MIN        15000
#define UP_WAIT_MAX        300000
#define UP_FAILED_WITHIN   40000
#define START_TIMEOUT      30000

// in microseconds
#define STALE_MARGIN       1000000
#define AUDIO_TAKEOVER     500000
#define SPLICE_HOLD        1000000  // the new variant has to be this far past its key frame
#define AUDIO_OVERLAP      60000000 // further back is a timestamp discontinuity, not an overlap
#define RESTART_MARGIN     100000   // how far before the key frame to seek, for reordered frames
#define SLOW_READ          100      // ms, a read that waited for the network
#define AUDIO_SEGMENT_END  50000    // audio frames do not end exactly where video segments do
#define OTHER_STREAMS      64
#define REPLACE_SPAN       1000000  // how far before the key frame to look for frames to replace

typedef struct {
	int     program;
	int     video;             // stream index
	int     audio[MAX_AUDIO];  // stream indices, in the order of the first variant's
	int64_t bandwidth;
	int     unusable;          // never delivered
} Rung;

enum {
	PHASE_PLAYING,   // one variant
	PHASE_WAITING,   // fragmented MP4: for the next segment before restarting
	PHASE_STARTING,  // the next one is enabled but has not delivered yet
	PHASE_JOINING,   // it delivers, waiting for its key frame
	PHASE_HOLDING,   // past the key frame, waiting for the old one to finish
};

struct HLS_ABR {
	AVFormatContext *fmt;
	Rung     rung[MAX_RUNGS];    // by increasing bandwidth, the last one is the variant opened
	int      nb_rungs;
	int      nb_audio;

	int      cur, next;          // rungs, next is -1 when not switching
	int      restart;            // fragmented MP4, switch by seeking
	int64_t  restart_pts;        // us, where the new variant takes over, or AV_NOPTS_VALUE

	// to tell where the current segment ends
	int64_t  key_last;           // us, dts of the last key frame kept
	int64_t  key_interval;       // us, 0 when not known
	int64_t  video_pts_max;      // us, of the frames kept
	int64_t  video_end, video_length;  // us, of the last one

	// what was read of the other streams, not to queue it twice after seeking
	int64_t  other_last[OTHER_STREAMS], other_floor[OTHER_STREAMS];
	int      phase;
	int      switched;           // the decoder may hold another variant's parameter sets
	int      old_released;       // the old variant is not fetched any more

	int      audio_src[MAX_AUDIO];
	int      audio_next[MAX_AUDIO];  // -1 when the track is not being taken over
	int64_t  audio_end[MAX_AUDIO];   // us, end of what was kept, AV_NOPTS_VALUE after a seek
	int      audio_taken[MAX_AUDIO]; // just taken over: skip what was already played

	AVPacket *held[MAX_HELD];    // of the new variant, in the order read
	int      nb_held, popped;

	int64_t  video_last;         // us, dts of the last video frame kept
	int64_t  splice_pts;         // us

	// measurements
	int64_t  wall[RATE_POINTS], media[RATE_POINTS];  // media in us
	int      first_point, nb_points;
	int64_t  last_call, last_full, last_switch, last_up, started;
	int64_t  stable_since;
	int      up_wait;
	int      peak_buffer;

	// fragmented MP4: FFmpeg reads a whole segment in one call, so the speed is what
	// those calls delivered for the time they took
	int64_t  burst_media;        // us, AV_NOPTS_VALUE before the first one
	int64_t  burst_us[2], burst_ms[2];
};

static int64_t packet_us( const HLS_ABR *abr, const AVPacket *packet, int64_t ts )
{
	if( ts == AV_NOPTS_VALUE )
		return AV_NOPTS_VALUE;
	return av_rescale_q( ts, abr->fmt->streams[packet->stream_index]->time_base, AV_TIME_BASE_Q );
}

// ************************************************************
//
//	Which variants can replace each other
//
// ************************************************************
static int64_t program_bandwidth( const AVProgram *program )
{
	AVDictionaryEntry *entry = av_dict_get( program->metadata, "variant_bitrate", NULL, 0 );
	return entry ? strtoll( entry->value, NULL, 10 ) : 0;
}

// Its video stream and audio streams. Returns the number of audio streams, or -1.
static int program_streams( AVFormatContext *fmt, int p, Rung *rung )
{
	const AVProgram *program = fmt->programs[p];
	int nb_audio = 0;
	unsigned int i;

	memset( rung, 0, sizeof( *rung ) );
	rung->program = p;
	rung->video = -1;
	rung->bandwidth = program_bandwidth( program );
	for( i = 0; i < program->nb_stream_indexes; i++ ) {
		int index = program->stream_index[i];
		const AVStream *st = fmt->streams[index];
		if( st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) ) {
			if( rung->video < 0 )
				rung->video = index;
		} else if( st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ) {
			if( nb_audio == MAX_AUDIO )
				return -1;
			rung->audio[nb_audio++] = index;
		}
	}
	return rung->video < 0 ? -1 : nb_audio;
}

// 0 for in-band parameter sets, else the size of the NAL length fields of avcC or hvcC
static int nal_length_size( const AVCodecParameters *par )
{
	if( par->codec_id == AV_CODEC_ID_H264 && par->extradata_size >= 7 && par->extradata[0] == 1 )
		return (par->extradata[4] & 3) + 1;
	if( par->codec_id == AV_CODEC_ID_HEVC && par->extradata_size >= 23 && par->extradata[0] == 1 )
		return (par->extradata[21] & 3) + 1;
	return 0;
}

static int has_dovi( const AVCodecParameters *par )
{
	return av_packet_side_data_get( par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF ) != NULL;
}

static int video_compatible( const AVStream *top, const AVStream *st )
{
	const AVCodecParameters *a = top->codecpar, *b = st->codecpar;
	AVRational sar_a = a->sample_aspect_ratio, sar_b = b->sample_aspect_ratio;

	if( a->codec_id != b->codec_id || b->width <= 0 || b->height <= 0 )
		return 0;
	// the decoder was set up for the first variant: never go beyond it
	if( b->width > a->width || b->height > a->height )
		return 0;
	if( a->format != b->format || a->color_trc != b->color_trc || a->color_primaries != b->color_primaries )
		return 0;
	if( has_dovi( a ) || has_dovi( b ) )
		return 0;
	if( nal_length_size( a ) != nal_length_size( b ) || av_cmp_q( top->time_base, st->time_base ) )
		return 0;
	// same shape on screen
	if( sar_a.num <= 0 || sar_a.den <= 0 )
		sar_a = (AVRational){ 1, 1 };
	if( sar_b.num <= 0 || sar_b.den <= 0 )
		sar_b = (AVRational){ 1, 1 };
	if( av_cmp_q( sar_a, sar_b ) )
		return 0;
	return llabs( (int64_t)a->width * b->height - (int64_t)b->width * a->height ) * 100 <=
		(int64_t)a->width * b->height * 3;
}

// The audio decoder is not reopened, so the parameters have to match.
static int audio_compatible( const AVStream *top, const AVStream *st )
{
	const AVCodecParameters *a = top->codecpar, *b = st->codecpar;
	const AVDictionaryEntry *la = av_dict_get( top->metadata, "language", NULL, 0 );
	const AVDictionaryEntry *lb = av_dict_get( st->metadata, "language", NULL, 0 );

	return a->codec_id == b->codec_id && a->profile == b->profile &&
		a->sample_rate == b->sample_rate && a->ch_layout.nb_channels == b->ch_layout.nb_channels &&
		a->extradata_size == b->extradata_size &&
		(!a->extradata_size || !memcmp( a->extradata, b->extradata, a->extradata_size )) &&
		!av_cmp_q( top->time_base, st->time_base ) &&
		!strcmp( la ? la->value : "", lb ? lb->value : "" );
}

static int compare_rungs( const void *a, const void *b )
{
	int64_t x = ((const Rung *)a)->bandwidth, y = ((const Rung *)b)->bandwidth;
	return x < y ? -1 : x > y;
}

// Which variants FFmpeg fetches: it stops a playlist at its next read once no program it belongs
// to is wanted. The streams of an unwanted variant are deliberately left alone: FFmpeg would
// also drop what its demuxers still hold if they were discarded.
static void fetch_only( HLS_ABR *abr, int r, int other )
{
	unsigned int p;
	for( p = 0; p < abr->fmt->nb_programs; p++ ) {
		int wanted = (int)p == abr->rung[r].program || (other >= 0 && (int)p == abr->rung[other].program);
		abr->fmt->programs[p]->discard = wanted ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
	}
}

HLS_ABR *hls_abr_open( AVFormatContext *fmt, int program )
{
	Rung top;
	HLS_ABR *abr;
	int nb_audio, k;
	unsigned int p;

	if( !fmt || strcmp( fmt->iformat->name, "hls" ) || program < 0 || (unsigned int)program >= fmt->nb_programs )
		return NULL;
	nb_audio = program_streams( fmt, program, &top );
	if( nb_audio < 0 || top.bandwidth <= 0 )
		return NULL;
	k = fmt->streams[top.video]->codecpar->codec_id;
	if( k != AV_CODEC_ID_H264 && k != AV_CODEC_ID_HEVC )
		return NULL;
	// avcC or hvcC means fragmented MP4, which is only switched by seeking
	if( nal_length_size( fmt->streams[top.video]->codecpar ) && (fmt->ctx_flags & AVFMTCTX_UNSEEKABLE) )
		return NULL;
	abr = av_mallocz( sizeof( *abr ) );
	if( !abr )
		return NULL;
	abr->fmt = fmt;
	abr->nb_audio = nb_audio;

	for( p = 0; p < fmt->nb_programs && abr->nb_rungs < MAX_RUNGS - 1; p++ ) {
		Rung rung;
		int i, usable;

		if( (int)p == program || program_streams( fmt, p, &rung ) != nb_audio )
			continue;
		if( rung.bandwidth <= 0 || rung.bandwidth >= top.bandwidth || rung.video == top.video )
			continue;
		usable = video_compatible( fmt->streams[top.video], fmt->streams[rung.video] );
		for( k = 0; usable && k < nb_audio; k++ ) {
			if( rung.audio[k] != top.audio[k] )
				usable = audio_compatible( fmt->streams[top.audio[k]], fmt->streams[rung.audio[k]] );
		}
		// redundant playlists of the same quality add nothing, and a switch is recognised
		// by the video stream
		for( i = 0; usable && i < abr->nb_rungs; i++ )
			usable = abr->rung[i].bandwidth != rung.bandwidth && abr->rung[i].video != rung.video;
		if( usable )
			abr->rung[abr->nb_rungs++] = rung;
	}
	if( !abr->nb_rungs ) {
		av_free( abr );
		return NULL;
	}
	qsort( abr->rung, abr->nb_rungs, sizeof( Rung ), compare_rungs );
	abr->rung[abr->nb_rungs++] = top;

	abr->cur = abr->nb_rungs - 1;
	abr->next = -1;
	abr->restart = nal_length_size( fmt->streams[top.video]->codecpar ) != 0;
	abr->restart_pts = AV_NOPTS_VALUE;
	abr->key_last = abr->video_pts_max = AV_NOPTS_VALUE;
	for( k = 0; k < OTHER_STREAMS; k++ )
		abr->other_last[k] = abr->other_floor[k] = AV_NOPTS_VALUE;
	for( k = 0; k < nb_audio; k++ ) {
		abr->audio_src[k] = top.audio[k];
		abr->audio_next[k] = -1;
		abr->audio_end[k] = AV_NOPTS_VALUE;
	}
	fetch_only( abr, abr->cur, -1 );
	abr->video_last = AV_NOPTS_VALUE;
	abr->last_switch = abr->last_up = INT64_MIN / 2;
	abr->last_full = INT64_MIN / 2;
	abr->stable_since = -1;
	abr->up_wait = UP_WAIT_MIN;
	abr->burst_media = AV_NOPTS_VALUE;
	return abr;
}

static void drop_held( HLS_ABR *abr )
{
	int i;
	for( i = abr->popped; i < abr->nb_held; i++ )
		av_packet_free( &abr->held[i] );
	abr->nb_held = abr->popped = 0;
}

void hls_abr_close( HLS_ABR **abr )
{
	if( *abr )
		drop_held( *abr );
	av_freep( abr );
}

int hls_abr_program( const HLS_ABR *abr )      { return abr->rung[abr->cur].program; }
int hls_abr_next_program( const HLS_ABR *abr ) { return abr->next < 0 ? -1 : abr->rung[abr->next].program; }
int hls_abr_nb_rungs( const HLS_ABR *abr )     { return abr->nb_rungs; }

// ************************************************************
//
//	Switching
//
// ************************************************************
static int rung_has_stream( const HLS_ABR *abr, int r, int stream )
{
	int k;
	if( abr->rung[r].video == stream )
		return 1;
	for( k = 0; k < abr->nb_audio; k++ ) {
		if( abr->rung[r].audio[k] == stream )
			return 1;
	}
	return 0;
}

static void enable_streams( HLS_ABR *abr, int r )
{
	int k;
	abr->fmt->streams[abr->rung[r].video]->discard = AVDISCARD_DEFAULT;
	for( k = 0; k < abr->nb_audio; k++ )
		abr->fmt->streams[abr->rung[r].audio[k]]->discard = AVDISCARD_DEFAULT;
}

static void reset_rate( HLS_ABR *abr )
{
	abr->nb_points = 0;
	abr->burst_media = AV_NOPTS_VALUE;
	memset( abr->burst_us, 0, sizeof( abr->burst_us ) );
	memset( abr->burst_ms, 0, sizeof( abr->burst_ms ) );
}

static void add_burst( HLS_ABR *abr, int read_ms )
{
	if( read_ms < SLOW_READ || abr->video_last == AV_NOPTS_VALUE )
		return;
	if( abr->burst_media != AV_NOPTS_VALUE && abr->video_last > abr->burst_media ) {
		abr->burst_us[1] = abr->burst_us[0];
		abr->burst_ms[1] = abr->burst_ms[0];
		abr->burst_us[0] = abr->video_last - abr->burst_media;
		abr->burst_ms[0] = read_ms;
	}
	abr->burst_media = abr->video_last;
}

// The last segment, or the last two when that is slower: quick to see a drop, slow to
// trust a faster network.
static double burst_rate( const HLS_ABR *abr )
{
	int64_t ms = abr->burst_ms[0] + abr->burst_ms[1];
	if( !ms )
		return -1;
	return FFMIN( abr->burst_us[0] / (abr->burst_ms[0] * 1000.0),
		(abr->burst_us[0] + abr->burst_us[1]) / (ms * 1000.0) );
}

static void start_switch( HLS_ABR *abr, int r, int64_t now_ms )
{
	int k;
	if( r > abr->cur )
		abr->last_up = now_ms;
	else if( now_ms - abr->last_up < UP_FAILED_WITHIN )
		abr->up_wait = FFMIN( abr->up_wait * 2, UP_WAIT_MAX );
	abr->next = r;
	abr->old_released = 0;
	abr->phase = PHASE_STARTING;
	abr->started = now_ms;
	abr->last_switch = now_ms;
	abr->stable_since = -1;
	if( abr->restart ) {
		abr->phase = PHASE_WAITING;
	} else {
		for( k = 0; k < abr->nb_audio; k++ )
			abr->audio_next[k] = abr->rung[r].audio[k] != abr->audio_src[k] ? abr->rung[r].audio[k] : -1;
		enable_streams( abr, r );
		fetch_only( abr, abr->cur, r );
	}
	reset_rate( abr );
}

// Fragmented MP4: everything before a segment boundary has been read from the old variant.
// Seek there with only the new one enabled: target is the timestamp to seek to, and the new
// variant takes over at its first key frame from pts. Returns 0 when seeking failed.
static int restart( HLS_ABR *abr, int64_t target, int64_t pts )
{
	const AVStream *video = abr->fmt->streams[abr->rung[abr->next].video];
	int k;

	enable_streams( abr, abr->next );
	fetch_only( abr, abr->next, -1 );
	if( av_seek_frame( abr->fmt, video->index,
			av_rescale_q( target, AV_TIME_BASE_Q, video->time_base ),
			AVSEEK_FLAG_ANY ) < 0 ) {
		fetch_only( abr, abr->cur, -1 );
		abr->rung[abr->next].unusable = 1;
		abr->next = -1;
		abr->phase = PHASE_PLAYING;
		return 0;
	}
	abr->restart_pts = pts;
	abr->phase = PHASE_JOINING;
	for( k = 0; k < abr->nb_audio; k++ ) {
		abr->audio_src[k] = abr->rung[abr->next].audio[k];
		abr->audio_taken[k] = 1;
	}
	for( k = 0; k < OTHER_STREAMS; k++ )
		abr->other_floor[k] = abr->other_last[k];
	return 1;
}

static void cancel_switch( HLS_ABR *abr )
{
	int k;
	fetch_only( abr, abr->cur, -1 );
	for( k = 0; k < abr->nb_audio; k++ )
		abr->audio_next[k] = -1;
	abr->next = -1;
	abr->phase = PHASE_PLAYING;
}

static void append_nal( uint8_t **out, const uint8_t *nal, int size, int length_size )
{
	int i;
	for( i = length_size - 1; i >= 0; i-- )
		*(*out)++ = (uint8_t)((uint32_t)size >> (8 * i));
	memcpy( *out, nal, size );
	*out += size;
}

// The parameter sets of avcC or hvcC, as length prefixed NAL units like the packets use.
// Returns their size, or -1 when the record is truncated. out may be NULL to get the size.
static int parameter_sets( const AVCodecParameters *par, int length_size, uint8_t *out )
{
	const uint8_t *p = par->extradata, *end = p + par->extradata_size;
	int hevc = par->codec_id == AV_CODEC_ID_HEVC;
	int arrays, a, total = 0;

	if( hevc ) {
		p += 22;
		arrays = *p++;
	} else {
		p += 5;
		arrays = 2;  // SPS then PPS
	}
	for( a = 0; a < arrays; a++ ) {
		int count, i;
		if( hevc ) {
			if( end - p < 3 )
				return -1;
			count = p[1] << 8 | p[2];
			p += 3;
		} else {
			if( end - p < 1 )
				return -1;
			count = a ? *p++ : *p++ & 0x1f;
		}
		for( i = 0; i < count; i++ ) {
			int size;
			if( end - p < 2 )
				return -1;
			size = p[0] << 8 | p[1];
			p += 2;
			if( end - p < size || (length_size < 4 && size >= 1 << (8 * length_size)) )
				return -1;
			if( out )
				append_nal( &out, p, size, length_size );
			total += length_size + size;
			p += size;
		}
	}
	return total;
}

// Unlike Annex B streams, avcC and hvcC ones carry the parameter sets out of band, where an
// open decoder does not see them.
static void add_parameter_sets( HLS_ABR *abr, AVPacket *packet )
{
	const AVCodecParameters *par = abr->fmt->streams[packet->stream_index]->codecpar;
	int length_size = nal_length_size( par );
	AVPacket *out;
	int size;

	if( !length_size )
		return;
	size = parameter_sets( par, length_size, NULL );
	if( size <= 0 || packet->size > INT32_MAX - size - AV_INPUT_BUFFER_PADDING_SIZE )
		return;
	out = av_packet_alloc();
	if( out && !av_new_packet( out, size + packet->size ) && !av_packet_copy_props( out, packet ) ) {
		parameter_sets( par, length_size, out->data );
		memcpy( out->data + size, packet->data, packet->size );
		av_packet_unref( packet );
		av_packet_move_ref( packet, out );
	}
	av_packet_free( &out );
}

static int hold( HLS_ABR *abr, AVPacket *packet )
{
	AVPacket *copy = av_packet_alloc();
	if( !copy )
		return HLS_ABR_DROP;
	av_packet_move_ref( copy, packet );
	abr->held[abr->nb_held++] = copy;
	return HLS_ABR_HOLD;
}

// The new variant becomes the one played.
static void take_over( HLS_ABR *abr )
{
	int k;
	abr->cur = abr->next;
	abr->next = -1;
	fetch_only( abr, abr->cur, -1 );
	abr->phase = PHASE_PLAYING;
	abr->switched = 1;
	abr->restart_pts = AV_NOPTS_VALUE;
	for( k = 0; k < abr->nb_audio; k++ ) {
		if( abr->audio_next[k] >= 0 ) {
			abr->audio_src[k] = abr->audio_next[k];
			abr->audio_next[k] = -1;
			abr->audio_taken[k] = 1;
		}
	}
	reset_rate( abr );
}

// Whether the packet of an audio track follows what was kept of it.
static int keep_audio( HLS_ABR *abr, const AVPacket *packet, int k )
{
	int64_t pts = packet_us( abr, packet, packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts );
	int64_t length = packet_us( abr, packet, packet->duration );

	if( pts == AV_NOPTS_VALUE )
		return 1;
	if( abr->audio_taken[k] && abr->audio_end[k] != AV_NOPTS_VALUE &&
	    pts < abr->audio_end[k] - length / 2 && pts > abr->audio_end[k] - AUDIO_OVERLAP )
		return 0;
	abr->audio_taken[k] = 0;
	abr->audio_end[k] = pts + length;
	return 1;
}

// What was kept of the variant being played.
static void note_video( HLS_ABR *abr, const AVPacket *packet, int64_t dts, int64_t pts )
{
	if( pts != AV_NOPTS_VALUE && (abr->video_pts_max == AV_NOPTS_VALUE || pts > abr->video_pts_max) )
		abr->video_pts_max = pts;
	if( dts == AV_NOPTS_VALUE )
		return;
	if( packet->flags & AV_PKT_FLAG_KEY ) {
		if( abr->key_last != AV_NOPTS_VALUE && dts > abr->key_last )
			abr->key_interval = dts - abr->key_last;
		abr->key_last = dts;
	}
	abr->video_length = packet_us( abr, packet, packet->duration );
	abr->video_end = dts + abr->video_length;
}

// Fragmented MP4: once the video and the audio that goes with it have both reached the next
// segment boundary, seek before FFmpeg starts fetching another segment of the old variant.
static void restart_at_segment_end( HLS_ABR *abr )
{
	int64_t boundary, start;
	int k;

	if( abr->phase != PHASE_WAITING || abr->key_last == AV_NOPTS_VALUE || !abr->key_interval ||
	    !abr->video_length )
		return;
	boundary = abr->key_last + abr->key_interval;
	if( llabs( abr->video_end - boundary ) > abr->video_length / 2 )
		return;
	for( k = 0; k < abr->nb_audio; k++ ) {
		if( abr->rung[abr->next].audio[k] != abr->audio_src[k] &&
		    (abr->audio_end[k] == AV_NOPTS_VALUE || abr->audio_end[k] < boundary - AUDIO_SEGMENT_END) )
			return;
	}
	// nothing to switch to after the last segment
	start = abr->fmt->start_time == AV_NOPTS_VALUE ? 0 : abr->fmt->start_time;
	if( abr->fmt->duration > 0 && boundary - start > abr->fmt->duration - AV_TIME_BASE / 2 )
		return;
	// The margin, for rounding and for frames the other variant reorders differently, means
	// FFmpeg also fetches the new variant's segment before this one. Its frames are dropped.
	restart( abr, boundary - RESTART_MARGIN, abr->video_pts_max + 1000 );
}

static int filter_video( HLS_ABR *abr, AVPacket *packet, int rung )
{
	int64_t dts = packet_us( abr, packet, packet->dts );
	int64_t pts = packet_us( abr, packet, packet->pts );
	// FFmpeg may still hold packets it read long ago from a variant it fetches again
	int stale = dts != AV_NOPTS_VALUE && abr->video_last != AV_NOPTS_VALUE &&
		dts < abr->video_last - STALE_MARGIN;

	if( pts == AV_NOPTS_VALUE )
		pts = dts;
	if( abr->phase == PHASE_WAITING && rung == abr->cur && (packet->flags & AV_PKT_FLAG_KEY) &&
	    pts != AV_NOPTS_VALUE && dts != AV_NOPTS_VALUE && restart( abr, dts - RESTART_MARGIN, pts ) )
		return HLS_ABR_DROP;
	// after seeking, the old variant is gone and what precedes the key frame was played
	if( abr->restart_pts != AV_NOPTS_VALUE ) {
		if( rung != abr->next || !(packet->flags & AV_PKT_FLAG_KEY) || pts < abr->restart_pts - 20000 )
			return HLS_ABR_DROP;
		take_over( abr );
		if( dts != AV_NOPTS_VALUE )
			abr->video_last = dts;
		note_video( abr, packet, dts, pts );
		add_parameter_sets( abr, packet );
		return HLS_ABR_KEEP;
	}
	if( abr->phase == PHASE_JOINING && rung == abr->next && (packet->flags & AV_PKT_FLAG_KEY) && !stale ) {
		abr->splice_pts = pts;
		abr->phase = PHASE_HOLDING;
		add_parameter_sets( abr, packet );
		return hold( abr, packet );
	}
	if( abr->phase == PHASE_HOLDING && rung == abr->next )
		return hold( abr, packet );
	if( rung != abr->cur )
		return HLS_ABR_DROP;
	// the new variant starts here
	if( abr->phase == PHASE_HOLDING && pts != AV_NOPTS_VALUE && pts >= abr->splice_pts )
		return HLS_ABR_DROP;
	if( dts != AV_NOPTS_VALUE )
		abr->video_last = dts;
	note_video( abr, packet, dts, pts );
	if( abr->switched && (packet->flags & AV_PKT_FLAG_KEY) )
		add_parameter_sets( abr, packet );
	return HLS_ABR_KEEP;
}

static int filter_audio( HLS_ABR *abr, AVPacket *packet, int k )
{
	if( packet->stream_index == abr->audio_next[k] && abr->phase == PHASE_HOLDING )
		return hold( abr, packet );
	if( packet->stream_index == abr->audio_next[k] && abr->phase == PHASE_JOINING ) {
		// the old audio is kept until the video is taken over, unless it stops early
		int64_t pts = packet_us( abr, packet, packet->pts );
		if( abr->audio_end[k] != AV_NOPTS_VALUE &&
		    (pts == AV_NOPTS_VALUE || pts <= abr->audio_end[k] + AUDIO_TAKEOVER) )
			return HLS_ABR_DROP;
		abr->audio_src[k] = abr->audio_next[k];
		abr->audio_next[k] = -1;
	}
	if( packet->stream_index != abr->audio_src[k] )
		return HLS_ABR_DROP;
	return keep_audio( abr, packet, k ) ? HLS_ABR_KEEP : HLS_ABR_DROP;
}

// Index of the audio track a stream belongs to, or -1.
static int audio_track( const HLS_ABR *abr, int stream )
{
	int r, k;
	for( k = 0; k < abr->nb_audio; k++ ) {
		for( r = 0; r < abr->nb_rungs; r++ ) {
			if( abr->rung[r].audio[k] == stream )
				return k;
		}
	}
	return -1;
}

static int video_rung( const HLS_ABR *abr, int stream )
{
	int r;
	for( r = 0; r < abr->nb_rungs; r++ ) {
		if( abr->rung[r].video == stream )
			return r;
	}
	return -1;
}

// Once the old variant has delivered everything before the new one's key frame, FFmpeg should
// not go on to fetch its next segment.
static void release_old( HLS_ABR *abr )
{
	int64_t length = abr->video_length ? abr->video_length : 40000;
	int k;

	if( abr->old_released || abr->video_pts_max == AV_NOPTS_VALUE ||
	    abr->video_pts_max + 2 * length < abr->splice_pts )
		return;
	for( k = 0; k < abr->nb_audio; k++ ) {
		if( abr->audio_next[k] >= 0 &&
		    (abr->audio_end[k] == AV_NOPTS_VALUE || abr->audio_end[k] < abr->splice_pts - AUDIO_SEGMENT_END) )
			return;
	}
	fetch_only( abr, abr->next, -1 );
	abr->old_released = 1;
}

int hls_abr_filter( HLS_ABR *abr, AVPacket *packet, int *stream )
{
	int index = packet->stream_index;
	int top = abr->nb_rungs - 1;
	int64_t dts = packet_us( abr, packet, packet->dts );
	int of_next, r, k, action;

	*stream = index;
	of_next = abr->next >= 0 && rung_has_stream( abr, abr->next, index ) &&
		!rung_has_stream( abr, abr->cur, index );

	// the new variant delivers. The old one is fetched on: FFmpeg stops reading a variant
	// nobody wants right away, not at the end of its segment.
	if( abr->phase == PHASE_STARTING && of_next && (dts == AV_NOPTS_VALUE ||
	    abr->video_last == AV_NOPTS_VALUE || dts >= abr->video_last - STALE_MARGIN) )
		abr->phase = PHASE_JOINING;

	if( (k = audio_track( abr, index )) >= 0 ) {
		*stream = abr->rung[top].audio[k];
		action = filter_audio( abr, packet, k );
	} else if( (r = video_rung( abr, index )) >= 0 ) {
		*stream = abr->rung[top].video;
		action = filter_video( abr, packet, r );
	} else if( index < OTHER_STREAMS && dts != AV_NOPTS_VALUE ) {
		if( abr->other_floor[index] != AV_NOPTS_VALUE && dts <= abr->other_floor[index] )
			return HLS_ABR_DROP;
		abr->other_floor[index] = AV_NOPTS_VALUE;
		abr->other_last[index] = dts;
		return HLS_ABR_KEEP;
	} else {
		return HLS_ABR_KEEP;
	}

	if( action == HLS_ABR_KEEP )
		restart_at_segment_end( abr );

	if( abr->phase == PHASE_HOLDING && !of_next )
		release_old( abr );

	// The demuxer reads both by increasing timestamp: this far past the key frame, the old
	// variant has nothing left from before it.
	if( abr->phase == PHASE_HOLDING && of_next && action == HLS_ABR_HOLD &&
	    ((dts != AV_NOPTS_VALUE && dts >= abr->splice_pts + SPLICE_HOLD) || abr->nb_held == MAX_HELD) ) {
		take_over( abr );
		return HLS_ABR_SPLICE;
	}
	return action;
}

int hls_abr_flush( HLS_ABR *abr )
{
	if( abr->phase != PHASE_HOLDING )
		return 0;
	take_over( abr );
	return 1;
}

int hls_abr_pop( HLS_ABR *abr, AVPacket *packet, int *stream )
{
	int top = abr->nb_rungs - 1;

	if( abr->phase == PHASE_HOLDING )
		return 0;
	while( abr->popped < abr->nb_held ) {
		AVPacket *held = abr->held[abr->popped++];
		int k = audio_track( abr, held->stream_index );
		int keep = k < 0 || keep_audio( abr, held, k );

		if( keep ) {
			*stream = k < 0 ? abr->rung[top].video : abr->rung[top].audio[k];
			if( k < 0 && held->dts != AV_NOPTS_VALUE )
				abr->video_last = packet_us( abr, held, held->dts );
			av_packet_move_ref( packet, held );
		}
		av_packet_free( &held );
		if( keep )
			return 1;
	}
	abr->nb_held = abr->popped = 0;
	return 0;
}

int hls_abr_replaced( const HLS_ABR *abr, const AVPacket *packet )
{
	int64_t dts = packet_us( abr, packet, packet->dts );
	int64_t pts = packet_us( abr, packet, packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts );

	// frames of the old variant that were read before the key frame of the new one was seen
	if( dts != AV_NOPTS_VALUE && dts < abr->splice_pts - REPLACE_SPAN )
		return -1;
	return pts != AV_NOPTS_VALUE && pts >= abr->splice_pts;
}

void hls_abr_seek( HLS_ABR *abr )
{
	int k;
	if( abr->phase == PHASE_STARTING || abr->phase == PHASE_WAITING ) {
		cancel_switch( abr );
	} else if( abr->phase != PHASE_PLAYING ) {
		// the old variant is gone already
		take_over( abr );
	}
	drop_held( abr );
	for( k = 0; k < abr->nb_audio; k++ ) {
		abr->audio_src[k] = abr->rung[abr->cur].audio[k];
		abr->audio_next[k] = -1;
		abr->audio_end[k] = AV_NOPTS_VALUE;
		abr->audio_taken[k] = 0;
	}
	abr->video_last = AV_NOPTS_VALUE;
	abr->key_last = abr->video_pts_max = AV_NOPTS_VALUE;
	for( k = 0; k < OTHER_STREAMS; k++ )
		abr->other_last[k] = abr->other_floor[k] = AV_NOPTS_VALUE;
	abr->stable_since = -1;
	abr->last_call = 0;
	reset_rate( abr );
}

// ************************************************************
//
//	Choosing
//
//	Download speed is measured as media time received per elapsed
//	time: below 1 the current quality cannot be sustained.
//
// ************************************************************
static void add_point( HLS_ABR *abr, int64_t now_ms )
{
	int last;

	if( abr->video_last == AV_NOPTS_VALUE )
		return;
	if( abr->nb_points ) {
		last = (abr->first_point + abr->nb_points - 1) % RATE_POINTS;
		if( now_ms - abr->wall[last] < RATE_STEP )
			return;
	}
	while( abr->nb_points > 1 &&
	       (abr->nb_points == RATE_POINTS || now_ms - abr->wall[abr->first_point] > RATE_WINDOW) ) {
		abr->first_point = (abr->first_point + 1) % RATE_POINTS;
		abr->nb_points--;
	}
	last = (abr->first_point + abr->nb_points) % RATE_POINTS;
	abr->wall[last] = now_ms;
	abr->media[last] = abr->video_last;
	abr->nb_points++;
}

// Negative when not known.
static double rate( const HLS_ABR *abr, int64_t now_ms, int min_span )
{
	int64_t span;

	if( !abr->nb_points )
		return -1;
	span = now_ms - abr->wall[abr->first_point];
	if( span < min_span )
		return -1;
	return FFMAX( 0, abr->video_last - abr->media[abr->first_point] ) / (span * 1000.0);
}

static void choose( HLS_ABR *abr, int64_t now_ms, int buffered_ms )
{
	int full = now_ms - abr->last_full < FULL_MEMORY;
	double speed = abr->restart ? burst_rate( abr ) : full ? -1 : rate( abr, now_ms, RATE_MIN_SPAN );
	double short_speed = abr->restart ? speed : full ? -1 : rate( abr, now_ms, RATE_SHORT_SPAN );
	int64_t bandwidth = abr->rung[abr->cur].bandwidth;
	int low, r, i;

	abr->peak_buffer = FFMAX( abr->peak_buffer, buffered_ms );
	if( abr->phase != PHASE_PLAYING )
		return;
	// wait for the audio of the last switch
	for( i = 0; i < abr->nb_audio; i++ ) {
		if( abr->audio_next[i] >= 0 )
			return;
	}
	low = av_clip( abr->peak_buffer / 5 * 3, LOW_BUFFER_MIN, LOW_BUFFER_MAX );

	if( full || (buffered_ms >= FFMAX( low, abr->peak_buffer / 4 * 3 ) && !(speed >= 0 && speed < 0.75)) ) {
		if( abr->stable_since < 0 )
			abr->stable_since = now_ms;
	} else {
		abr->stable_since = -1;
	}

	if( short_speed >= 0 && short_speed < 0.9 && buffered_ms < low && abr->cur > 0 ) {
		// too slow: the best one that leaves some margin, at least one step down
		double budget = 0.8 * short_speed * bandwidth;
		if( now_ms - abr->last_switch < MIN_SWITCH_GAP && buffered_ms >= PANIC_BUFFER )
			return;
		for( r = abr->cur - 1; r > 0 && (abr->rung[r].bandwidth > budget || abr->rung[r].unusable); r-- )
			;
		if( !abr->rung[r].unusable )
			start_switch( abr, r, now_ms );
		return;
	}

	if( abr->cur == abr->nb_rungs - 1 || now_ms - abr->last_switch < MIN_SWITCH_GAP )
		return;
	r = abr->cur;
	if( speed >= 0 && buffered_ms >= low && now_ms - abr->last_switch >= abr->up_wait ) {
		// visibly faster than needed: go as high as the measure allows
		double budget = 0.7 * speed * bandwidth;
		for( i = abr->cur + 1; i < abr->nb_rungs && abr->rung[i].bandwidth <= budget; i++ ) {
			if( !abr->rung[i].unusable )
				r = i;
		}
	}
	if( r == abr->cur && abr->stable_since >= 0 && now_ms - abr->stable_since >= abr->up_wait ) {
		// no telling how fast the network is when not reading flat out: try one step
		for( r = abr->cur + 1; r < abr->nb_rungs - 1 && abr->rung[r].unusable; r++ )
			;
		if( abr->rung[r].unusable )
			r = abr->cur;
	}
	if( r != abr->cur )
		start_switch( abr, r, now_ms );
}

// Time during which the player did not ask for data says nothing about the network.
static void check_idle( HLS_ABR *abr, int64_t now_ms, int read_ms )
{
	if( abr->last_call && now_ms - read_ms - abr->last_call > IDLE_GAP ) {
		reset_rate( abr );
		abr->stable_since = -1;
		if( abr->phase == PHASE_STARTING || abr->phase == PHASE_WAITING )
			abr->started = now_ms;
	}
	abr->last_call = now_ms;
}

static void check_timeout( HLS_ABR *abr, int64_t now_ms )
{
	if( (abr->phase == PHASE_STARTING || abr->phase == PHASE_WAITING) && now_ms - abr->started > START_TIMEOUT ) {
		abr->rung[abr->next].unusable = 1;
		cancel_switch( abr );
	}
}

void hls_abr_update( HLS_ABR *abr, int64_t now_ms, int read_ms, int buffered_ms )
{
	check_idle( abr, now_ms, read_ms );
	check_timeout( abr, now_ms );
	if( abr->phase != PHASE_PLAYING )
		reset_rate( abr );
	else if( abr->restart )
		add_burst( abr, read_ms );
	else if( now_ms - abr->last_full < FULL_MEMORY )
		reset_rate( abr );
	else
		add_point( abr, now_ms );
	choose( abr, now_ms, buffered_ms );
}

void hls_abr_wait( HLS_ABR *abr, int64_t now_ms, int buffered_ms )
{
	check_idle( abr, now_ms, 0 );
	abr->last_full = now_ms;
	if( !abr->restart )
		reset_rate( abr );
	choose( abr, now_ms, buffered_ms );
}

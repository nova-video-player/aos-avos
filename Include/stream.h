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

#ifndef _STREAM_H
#define _STREAM_H

#include "av.h"
#include "frame_q.h"
#include "athread.h"
#include "id3tag.h"
#include "cbe.h"

#include "stream_common.h"
#include "stream_parser.h"
#include "stream_filter_audio.h"
#include "stream_rc.h"
#include "audio_interface.h"

// forward declare STREAM
struct STREAM;


#include "stream_io.h"
#include "stream_buffer.h"

#include <pthread.h>
#include <stdint.h>

#define STREAM_DEFAULT_BUFFER_SIZE 64
#define STREAM_LARGE_BUFFER_SIZE   128
#define STREAM_MAX_FRAMES 64
#define STREAM_PCM_DELAY_STABLE_STREAK 3
#define STREAM_ATEMPO_LEDGER_SIZE 64

// in sync with android/vendor/archos/frameworks/ArchosFrameworks/java/com/archos/frameworks/media/AvosPlayer.java
typedef enum
{
	STREAM_SPEED_NORMAL = 0,
	STREAM_SPEED_SLOW_2, 
	STREAM_SPEED_SLOW_4, 
	STREAM_SPEED_SLOW_8, 
	STREAM_SPEED_FAST_2, 
	STREAM_SPEED_FAST_4, 
	STREAM_SPEED_FAST_8, 
} STREAM_SPEED;

typedef enum
{
	STREAM_NO_ERROR    = 0,
	STREAM_ERROR       = 1, 
	// ...
	STREAM_ERROR_FATAL = 99, 
} STREAM_ERROR_TYPE;

typedef enum
{
	STREAM_PCM_REANCHOR_INACTIVE = 0,
	STREAM_PCM_REANCHOR_ARMED,
	STREAM_PCM_REANCHOR_APPLIED,
	STREAM_PCM_REANCHOR_EXPIRED,
} STREAM_PCM_REANCHOR_STATE;

// Empty-output frontier seed cause; NONE must remain false for pending checks.
typedef enum
{
	STREAM_MODE2_FRONTIER_NONE = 0,
	STREAM_MODE2_FRONTIER_RECREATE = 1,
	STREAM_MODE2_FRONTIER_SEEK = 2,
} STREAM_MODE2_FRONTIER_REASON;

typedef enum
{
	STREAM_COMPRESSED_FRAMING_UNKNOWN = 0,
	STREAM_COMPRESSED_FRAMING_IEC61937,
	STREAM_COMPRESSED_FRAMING_ANDROID_RAW,
} STREAM_COMPRESSED_FRAMING;

typedef enum
{
	STREAM_PRESENTATION_UNOBSERVED = 0,
	STREAM_PRESENTATION_INITIALIZING,
	STREAM_PRESENTATION_OBSERVED,
	STREAM_PRESENTATION_ADVANCING,
	STREAM_PRESENTATION_UNAVAILABLE,
	STREAM_PRESENTATION_REJECTED,
} STREAM_PRESENTATION_STATE;

#define STREAM_COMPRESSED_LEDGER_SIZE 256
typedef struct STREAM_COMPRESSED_LEDGER_ENTRY {
	UINT64	epoch;
	UINT64	sequence;
	UINT64	encoded_byte_start;
	UINT64	logical_sample_start;
	UINT32	encoded_bytes;
	UINT32	logical_samples;
	UINT32	logical_sample_rate;
	int	codec;
	int	framing;
	int64_t	submitted_wall_ms;
} STREAM_COMPRESSED_LEDGER_ENTRY;

typedef struct STREAM_COMPRESSED_LEDGER {
	STREAM_COMPRESSED_LEDGER_ENTRY entries[STREAM_COMPRESSED_LEDGER_SIZE];
	UINT64	epoch;
	UINT64	next_sequence;
	UINT64	total_encoded_bytes;
	UINT64	total_logical_samples;
	UINT64	discarded_encoded_bytes;
	UINT64	discarded_logical_samples;
	int	head;
	int	count;
} STREAM_COMPRESSED_LEDGER;

// Raw platform counters stay separate from the logical submission ledger until
// an observer has proved their unit and epoch relationship.
typedef struct STREAM_PRESENTATION_OBSERVATION {
	UINT64	epoch;
	UINT64	generation;
	int	state;
	UINT64	timestamp_frames;
	INT64	timestamp_ns;
	UINT64	playback_head_frames;
	int	source;
	int	rate;
	int	frame_size;
	int	buffer_size;
	int	format;
	UINT64	logical_samples;
	UINT64	encoded_bytes;
	int	latency_ms;
	int	fixed_latency_ms;
	int	underrun_count;
	int64_t	observed_wall_ms;
	int64_t	last_advance_wall_ms;
	int	direct_rate_hz;
	int	direct_rate_streak;
	int	direct_delay_ms;
	int	direct_heard_ts;
	int64_t	direct_heard_wall_ms;
	int	direct_stable_streak;
	int	direct_trusted;
	int64_t	direct_last_sample_wall_ms;
} STREAM_PRESENTATION_OBSERVATION;

typedef struct STREAM_ATEMPO_LEDGER_ENTRY {
	UINT64	output_frames_start;
	int	block_ts_start;
	int	block_nframes;
	int	rate;
	// Media/RST span of this output block, advanced from af_atempo media-consumed
	// deltas at reserve time. Keep both coordinates in microseconds so partial
	// AudioTrack writes cannot cumulatively discard sub-millisecond fractions.
	int64_t	block_rst_start_us;
	int64_t	block_rst_span_us;
	// Live Option-A media-frame delta (ns_in - ring) advanced into media_cursor for
	// this block, tracked separately because the RST span may be
	// sourced from the Option-B production map while media_cursor stays the A pointer.
	INT64	block_media_frames;
	// 1 when this block is an output-side manual-delay hold (inserted silence):
	// the playhead crosses its output frames but heard media time must not advance.
	int	block_is_hold;
} STREAM_ATEMPO_LEDGER_ENTRY;

// Deferred atempo video-commit checkpoint (one per speed step).
// Sonic may publish several effective-speed checkpoints during one blended
// transition. Keep as many checkpoints as the presentation ledger has blocks.
#define STREAM_ATEMPO_COMMIT_MAX STREAM_ATEMPO_LEDGER_SIZE
// Sentinel boundary: the ledger frame domain was invalidated (seek/flush/pause), so
// this checkpoint must NOT drain against the stale timeline map.  The commit poll
// applies it only once the new ledger is active and the playhead resolves state==0
// (so the RST anchor is the fresh ledger value, not the poisoned TS_TO_RST_TIME()).
#define STREAM_ATEMPO_COMMIT_BOUNDARY_DEFER (~0ULL)
typedef struct STREAM_ATEMPO_COMMIT {
	float	speed;        // clamped target speed
	float	prev_speed;   // mapping speed in effect before this checkpoint (diag)
	UINT64	boundary;     // ledger-domain output frame boundary
	int64_t	wall_ms;      // request time (timeout safety)
} STREAM_ATEMPO_COMMIT;

typedef enum
{
	STREAM_MEM_NRM = 0,
	STREAM_MEM_DMA,
	STREAM_MEM_DMA_CACHED,
	STREAM_MEM_TILER,
	STREAM_MEM_ION,
	STREAM_MEM_ANDROID,
	STREAM_MEM_CMA,
	STREAM_MEM_BYO,
} STREAM_MEM_TYPE;

enum
{
	CHUNK_FREE = 0,
	CHUNK_VALID,
};

#define STREAM_NO_PTS_VALUE          ((int32_t)UINT32_C(0x80000000))

typedef struct STREAM_CHUNK {
	int  	      	type;		// audio or video chunk
	
	unsigned int  	valid;		// 0: free, 1: valid
	unsigned int  	key;		// key frame
		
	int 		frm_type;	// (video) frame type
	UINT64 		pos;		// absolute position in stream
	UINT 		buf;		// address relative to buffer start
	int  		size;		// size of chunk
	int		payload_size;	// size of payload
	UINT 		frame;		// frame number of this chunk
	int 		time;		// presentation time in msec
	UINT 		audio_skip;	// audio time skip when playing this chunk
	UINT 		video_skip;	// video time skip when playing this chunk
	int		buf2;		// from buffer2?
	int		stream;		// number of stream this chunk is from
		
	UINT64		sample_ID;	// for CARDEA
} STREAM_CHUNK;

typedef struct STREAM_CHUNK_STORE {
	STREAM_CHUNK 	*c;
	int		read;
	int 		write;
	int		max;
} STREAM_CHUNK_STORE;

typedef struct CLEVER_BUFFER
{
	unsigned char 	*data;
	unsigned int  	size;
} CLEVER_BUFFER;

int  malloc_clever_buffer ( CLEVER_BUFFER *buffer, int size );
int  realloc_clever_buffer( CLEVER_BUFFER *buffer, int min_size );
void free_clever_buffer   ( CLEVER_BUFFER *buffer );

typedef struct STREAM_CDATA
{
	int  		valid;
	int  		type;
	int		frame;
	int		time;
	int             video_media_time; // original RST, before speed mapping
	int             video_media_time_valid;
	int		subtitle_duration; // container cue duration in TS ms; 0 if unknown
	int		size;
	int		key;
	int		video_skip;
	int		audio_skip;
	
	int 		frm_type;	// (video) frame type
	int  		offset;
	int		count;
	int		fields;
	int		ref_time;
	int		top;
	int		user_ID;
	int		crypt;
	
	// bits from coding extension
	int		tff;
	int		rff;
	int		pro;
	
	UINT64 		pos;
	
	AV_PROPERTIES	*changed;
	int		video_reopen;	// with changed: the video decoder is opened again even if the size and profile that the engine knows of are the same
} STREAM_CDATA;

// forward declare CBE
struct CBE;

//
// DEC_AUDIO
//

typedef int (*DEC_AUDIO_NEW )   ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_OPEN )  ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_RE_OPEN)( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_CLOSE)  ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_DECODE) ( AUDIO_PROPERTIES *audio, UCHAR *data, int size, AUDIO_FRAME *frame, int *decoded, int *time );
typedef int (*DEC_AUDIO_DRAIN)  ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_FLUSH)  ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_DELAY)  ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_GET_RC) ( AUDIO_PROPERTIES *audio, STREAM_RC *rc );
typedef int (*DEC_AUDIO_DELETE) ( AUDIO_PROPERTIES *audio );
typedef int (*DEC_AUDIO_IS_SUPPORTED) ( AUDIO_PROPERTIES *audio );

enum {
	STREAM_DEC_AUDIO_OK = 0,
	STREAM_DEC_AUDIO_ERROR = 1,
	STREAM_DEC_AUDIO_DRAINED = 2,
};

typedef struct STREAM_DEC_AUDIO {
	const char	  *name;
	DEC_AUDIO_NEW     new;
	DEC_AUDIO_OPEN    open;
	DEC_AUDIO_OPEN    re_open;
	DEC_AUDIO_CLOSE   close;
	DEC_AUDIO_DECODE  decode;
	DEC_AUDIO_DRAIN   drain;
	DEC_AUDIO_FLUSH   flush;
	DEC_AUDIO_DELAY   delay;
	DEC_AUDIO_GET_RC  get_rc;
	DEC_AUDIO_DELETE  delete;
	DEC_AUDIO_IS_SUPPORTED  is_supported;
} STREAM_DEC_AUDIO;

//
// SINK_AUDIO
//

typedef int (*SINK_AUDIO_OPEN )  ( struct STREAM *s );
typedef int (*SINK_AUDIO_CLOSE)  ( struct STREAM *s );
typedef int (*SINK_AUDIO_START )  ( struct STREAM *s );
typedef int (*SINK_AUDIO_STOP)  ( struct STREAM *s );
typedef int (*SINK_AUDIO_WRITE)  ( struct STREAM *s, AUDIO_FRAME *frame );
typedef int (*SINK_AUDIO_PRELOAD)( struct STREAM *s );
typedef int (*SINK_AUDIO_FLUSH)  ( struct STREAM *s );
typedef int (*SINK_AUDIO_END)    ( struct STREAM *s );
typedef int (*SINK_AUDIO_SYNC)   ( struct STREAM *s );
typedef int (*SINK_AUDIO_DELAY)  ( struct STREAM *s );
typedef int (*SINK_AUDIO_CAN_WR) ( struct STREAM *s, int len );
typedef int (*SINK_AUDIO_SET_PASS)( struct STREAM *s, int pass );
typedef int (*SINK_AUDIO_GET_PASS)( struct STREAM *s );
typedef int (*SINK_AUDIO_MUTE)   ( struct STREAM *s, int mute );
typedef int (*SINK_AUDIO_SET_VOL)( struct STREAM *s );
typedef int (*SINK_AUDIO_GET_SESSION_ID)( struct STREAM *s );

typedef struct STREAM_SINK_AUDIO {
	const char	    *name;
	SINK_AUDIO_OPEN     open;
	SINK_AUDIO_CLOSE    close;
	SINK_AUDIO_START    start;
	SINK_AUDIO_STOP     stop;
	SINK_AUDIO_WRITE    write;
	SINK_AUDIO_PRELOAD  preload;
	SINK_AUDIO_FLUSH    flush;
	SINK_AUDIO_END      end;
	SINK_AUDIO_SYNC     syncable;
	SINK_AUDIO_SYNC	    delay;
	SINK_AUDIO_CAN_WR   can_write;
	SINK_AUDIO_SET_PASS set_passthrough;
	SINK_AUDIO_GET_PASS get_passthrough;
	SINK_AUDIO_MUTE     mute;
	SINK_AUDIO_SET_VOL  set_vol;
	SINK_AUDIO_GET_SESSION_ID get_session_id;
} STREAM_SINK_AUDIO;

//
// DEC_VIDEO
//
#include "stream_dec_video.h"

//
// DEC_SUB
//
#include "stream_dec_sub.h"

//
// VIDEO_MANGLER
//
typedef int (*STREAM_VIDEO_INIT_MANGLER) ( struct STREAM *s, int time );
typedef int (*STREAM_VIDEO_PRE_MANGLER)  ( struct STREAM *s, struct CBE *cbe, STREAM_CDATA *cdata );
typedef int (*STREAM_VIDEO_POST_MANGLER) ( struct STREAM *s, VIDEO_FRAME  **p_frame );
typedef int (*STREAM_VIDEO_FLUSH_MANGLER)( struct STREAM *s );

typedef struct STREAM_VIDEO_MANGLER {
	const char	  		*name;
	STREAM_VIDEO_INIT_MANGLER	init;
	STREAM_VIDEO_PRE_MANGLER	pre;
	STREAM_VIDEO_POST_MANGLER	post;
	STREAM_VIDEO_FLUSH_MANGLER	flush;
} STREAM_VIDEO_MANGLER;

//
// SINK_VIDEO
//
#include "stream_sink_video.h"

//
// PARSER
//
typedef int (*PARSER_OPEN)           ( struct STREAM *s, int buffer_size, int flags );
typedef int (*PARSER_CLOSE)          ( struct STREAM *s );
typedef int (*PARSER_PAUSE)          ( struct STREAM *s, int pause );
typedef int (*PARSER_PARSE)          ( struct STREAM *s );
typedef int (*PARSER_PARSE_CHUNK)    ( struct STREAM *s, STREAM_CHUNK *sc );
typedef int (*PARSER_CALC_RATE)      ( struct STREAM *s );
typedef int (*PARSER_SET_AUDIO_STREAM)( struct STREAM *s, int audio_stream );
typedef int (*PARSER_GET_AUDIO_CDATA)( struct STREAM *s, CLEVER_BUFFER *buffer, STREAM_CDATA *cdata );
typedef int (*PARSER_GET_VIDEO_CDATA)( struct STREAM *s, struct CBE *cbe,       STREAM_CDATA *cdata );
typedef int (*PARSER_GET_SUBTITLE_CDATA)( struct STREAM *s, CLEVER_BUFFER *buffer, STREAM_CDATA *cdata );
typedef struct STREAM_CHUNK * 
         (*PARSER_PEEK_N_AUDIO_CHUNK)( struct STREAM *s, int n, UINT8 **data );
typedef int (*PARSER_SEEK_TIME)      ( struct STREAM *s, int time, int dir, int flags, int force_reload, STREAM_CHUNK *sc );
typedef int (*PARSER_SEEK_POS)       ( struct STREAM *s, int pos,  int dir, int flags, int force_reload, STREAM_CHUNK *sc );
typedef int (*PARSER_SEEK_BY_INDEX)  ( struct STREAM *s, int idx_size, void *idx_data, int force_reload, STREAM_CHUNK *sc );
typedef int (*PARSER_SEEKABLE)       ( struct STREAM *s );
typedef int (*PARSER_PAUSEABLE)      ( struct STREAM *s );
typedef int (*PARSER_GET_INDEX)      ( struct STREAM *s, int *time, void **data, int *size );
typedef int (*PARSER_START_NEXT)     ( struct STREAM *s );
typedef struct STREAM_PARSER_STATS *
            (*PARSER_GET_STATS)      ( struct STREAM *s, struct STREAM_PARSER_STATS *stats );
typedef int (*PARSER_GET_TIME)       ( struct STREAM *s, int *total );

typedef struct stream_parser_str {
	const char		*name;
	PARSER_OPEN  		open;
	PARSER_CLOSE  		close;
	PARSER_PAUSE  		pause;
	PARSER_PARSE  		parse;
	PARSER_PARSE_CHUNK  	parse_chunk;
	PARSER_SET_AUDIO_STREAM set_audio_stream;
	PARSER_CALC_RATE 	calc_rate;
	PARSER_GET_AUDIO_CDATA 	get_audio_cdata;
	PARSER_GET_VIDEO_CDATA 	get_video_cdata;
	PARSER_GET_SUBTITLE_CDATA get_subtitle_cdata;
	PARSER_PEEK_N_AUDIO_CHUNK peek_n_audio_chunk;
	PARSER_SEEK_TIME	seek_time;
	PARSER_SEEK_POS		seek_pos;
	PARSER_SEEK_BY_INDEX	seek_by_index;
	PARSER_SEEKABLE		seekable;
	PARSER_SEEKABLE		pauseable;
	PARSER_GET_INDEX	get_index;
	PARSER_START_NEXT	start_next;
	PARSER_GET_STATS	get_stats;
	PARSER_GET_TIME		get_time;
	// Optional subtitle-only queue reset. Parser and subtitle threads are idle;
	// s->subtitle already selects the new track. Must not seek or reset A/V.
	int (*reset_subtitle)(struct STREAM *s);
} STREAM_PARSER;

//
// DUMPER
//
typedef int (*DUMPER_OPEN)           ( struct STREAM *s, int buffer_size, int flags );
typedef int (*DUMPER_CLOSE)          ( struct STREAM *s );
typedef int (*DUMPER_WRITE)          ( struct STREAM *s, UCHAR *data, STREAM_CDATA *cdata );

typedef struct stream_dumper_str {
	const char		*name;
	DUMPER_OPEN  		open;
	DUMPER_CLOSE  		close;
	DUMPER_WRITE  		write;
} STREAM_DUMPER;

//
// CHAPTER
//
#define STREAM_MAX_CHAPTERS 256
typedef struct STREAM_CHAPTER 
{
	char		title[MAX_TAG_LENGTH + 1];
	
	UINT64 		start;
	UINT64		end;
} STREAM_CHAPTER;

#define STREAM_MAX_PARTS 99

#define CHUNK_CACHE_MAX 16

typedef struct STREAM_CHUNK_CACHE {
	int          use_cache;
	int          write;
	int          read;
	UCHAR       *data[CHUNK_CACHE_MAX];
	STREAM_CDATA cdata[CHUNK_CACHE_MAX];
} STREAM_CHUNK_CACHE;

typedef struct VCODEC_CTRL {
	unsigned char	*data;
	unsigned int	data_size;
	VIDEO_FRAME 	*decode_frame;
	volatile int	done;
	volatile int	decoded;
	
	int		time;	// for debugging
	int		time2;	// for debugging
} VCODEC_CTRL;

typedef void (*STOP_HANDLER)      ( struct STREAM *s );
typedef void (*PROGRESS_HANDLER)  ( struct STREAM *s, int total, int progress );
typedef void (*PER_FRAME_HANDLER) ( struct STREAM *s, VIDEO_FRAME *frame );

enum
{
	STREAM_SYNC_CDATA = 0,
	STREAM_SYNC_SAMPLES,
};

typedef enum {
	STREAM_AUDIO_PROPS_CHANGED = 1,
	STREAM_VIDEO_PROPS_CHANGED,
	STREAM_SUB_PROPS_CHANGED,
	STREAM_DECODER_CHANGED,
	STREAM_AUDIO_OUTPUT_PCM,
	STREAM_AUDIO_OUTPUT_COMPRESSED,
	STREAM_AUDIO_OUTPUT_AC3_RECODE,
} STREAM_MESSAGE;

typedef enum {
	STREAM_CPU_ANY  = 0,
	STREAM_CPU_ARM  = 1,
	STREAM_CPU_ARM2 = 2,
	STREAM_CPU_DSP2 = 3,
	STREAM_CPU_DSP3 = 4,
	STREAM_CPU_DSP4 = 5,
	STREAM_CPU_DSP  = STREAM_CPU_DSP4,
} STREAM_CPU;

typedef void (*STREAM_MESSAGE_CB) ( struct STREAM *s, STREAM_MESSAGE message );
typedef int  (*STREAM_ASK_AUDIO)  ( struct STREAM *s, AUDIO_PROPERTIES *audio, int *answer );
typedef int  (*STREAM_ASK_VIDEO)  ( struct STREAM *s, VIDEO_PROPERTIES *video, int *answer );

typedef void (*STREAM_PLAYER)     ( struct STREAM *s );

typedef struct STREAM {
	// ****************************************
	// these members must be the same in VIDEO!
	// ****************************************
	int 		_type;	
	int 		etype;
	int		audio_end;
	AUDIO_PROPERTIES *audio;
	AUDIO_PROPERTIES audio_sink_props;
	// ****************************************
	// end of common area
	// ****************************************

	int 		open;
	int		flags;
	int		start_time;	
	int		stop_time;
	int		start_pos;	// some streams have no known duration
	int		idx_size;	// size of index data entry
	unsigned char 	idx_data[64];	// for videos, index entry data to start stream from
	
	int		max_size;
	int		max_time;
	
	STOP_HANDLER 	stop;
	PROGRESS_HANDLER progress;
	int		do_progress;
	
	ABORT_HANDLER	user_abort;	// abort handler provided by the user
	ABORT_HANDLER	abort;		// internal abort handler
	int		aborted;	// remember that we are aborting!
	
	PER_FRAME_HANDLER per_frame;

	STREAM_MESSAGE_CB message_cb;
	STREAM_ASK_AUDIO ask_audio;
	STREAM_ASK_VIDEO ask_video;

	int		video_max_width;
	int		video_max_height;

	int 		audio_max_channels;
		
	STREAM_URL	src;
	char 		src_query[STREAM_MAX_PATH_LEN + 1];
	
	int		dump_audio_fd;
	int		dump_video_fd;
	int		dump_pcm_fd;
	
	// for multi segment recordings
	STREAM_PART	parts[STREAM_MAX_PARTS];
	int		num_parts;
	int		total_time;
	
	VIDEO_PROPERTIES *video;
	SUB_PROPERTIES   *subtitle;
	
	AV_PROPERTIES	av;
	
	STREAM_CHAPTER	*chapters[STREAM_MAX_CHAPTERS];
	int		num_chapters;
	
	int 		aspect_n;		// aspect ratio set by user
	int		aspect_d;		// aspect ratio set by user
	
	UINT64		size;
	
	int 		duration;
	int 		no_duration;		// this stream has no duration!
	
	int		frame_count;

	// for DVDs
	int 		vob;

	int 		sink_delay;		// delay between video and it's sink
	int 		sink_delay_count;	// delay between video and it's sink
	int		sync_mode;
	int		av_delay;		// user provided AV delay
	int		put_time_mode;		// video sink uses put_time pacing
	int		manual_audio_delay_target_ms;   // extra audio hold for negative av_delay
	int		manual_audio_delay_applied_ms;  // currently applied extra audio hold
	int		manual_audio_hold_pending_ms;   // wall-clock gap intentionally inserted before next burst (PCM silence)
	int		manual_delay_fmh_last;          // latest frame_minus_heard observed by the video scheduler
	int		manual_delay_fmh_baseline;      // frame_minus_heard snapshot at the last av_delay set
	int64_t		manual_delay_log_until_ms;      // atime64() until which to emit manual_delay_applied diagnostics
	// PCM accumulation buffer to coalesce tiny decoder output chunks.
	unsigned char	*pcm_accum_data;
	int		pcm_accum_size;
	int		pcm_accum_capacity;
	int		pcm_accum_format;
	int		pcm_accum_channels;
	int		pcm_accum_bits;
	int		pcm_accum_rate;
	// Decoded input retained while the old PCM format/filter finishes draining.
	unsigned char	*pcm_pending_data;
	int		pcm_pending_capacity;
	AUDIO_FRAME	pcm_pending_frame;
	int		audio_pcm_draining;

	int 		audio_time;
	int 		audio_ref_time;
	double		audio_ref_time_rst; // PCM sample origin, independent of speed mapping
	int 		audio_samples;
	int64_t		audio_time_remainder_us;
	UINT64		audio_pos;
	
	int 		video_time;
	UINT64		video_pos;
	int 		video_drop;
	
	int 		delay;
	int 		delay_valid;
	int 		delay_fb;
	int		last_good_delay_ms;
	int		last_good_delay_valid;
	int		last_good_atempo_delay_ms;
	int		last_good_candidate_ms;    // evidence candidate running average
	int		last_good_candidate_count; // consecutive samples in current candidate band
	
	int		delay_history[3];
	int		delay_history_count;

	int		av_delay_history[3];
	int		av_delay_history_count;

	pthread_mutex_t anchor_mutex;	// owns sink_ref_time/vid_ref_time and sink anchor publication
	int		sink_ref_time;
	int		vid_ref_time;
	int 		drop;
	int 		drop_count;
	int 		drop_B;
	int 		drop_P;

	int 		has_index;
	UCHAR		*index_buffer;
	
	int 		archos_dvr;

	int		data_rate;
	
	int 		vtime_parsed;
	int 		vcurrent_rate;
	int 		atime_parsed;
	int 		acurrent_rate;
	
	int 		time_parsed;
	int 		current_rate;

	int		crypt;
	void 		*crypt_key;

	DRM_CTX		drm_ctx;	

	DRM_PROPERTIES 	drm;		// for JANUS
	pthread_mutex_t drm_lock;

	STREAM_IO_SETUP io_setup;
	void		*io_setup_ctx;
	
	STREAM_IO_META  io_meta;
	void		*io_meta_ctx;
	
	pthread_t 	control_thread_handle;
	THREAD_STATE	control_tstate;
	
	pthread_t 	parser_thread_handle;
	int		parser_thread_started;
	THREAD_STATE	parser_tstate;
	volatile int	parser_interrupt;
	
	pthread_t 	sub_thread_handle;
	int		sub_thread_started;
	THREAD_STATE	sub_tstate;

	pthread_t 	engine_thread_handle;
	int		engine_thread_started;
	THREAD_STATE	engine_tstate;
	int		engine_yield;
	
	pthread_t 	audio_thread_handle;
	int		audio_thread_started;
	THREAD_STATE	audio_tstate;
	int		audio_yield;
	
	VCODEC_CTRL	vcodec;

	pthread_t 	codec_thread_handle;
	int		codec_thread_started;
	pthread_mutex_t codec_mutex;
	int		codec_run;
	pthread_cond_t	codec_code;
	
	pthread_mutex_t video_done_mutex;
	pthread_cond_t	video_done;
	
	volatile int	video_state; 
	
	int 	 	video_flush;
	int		video_output;
	
	int		buffer_size;
	int		buffer_flags;
	void		*buffer_opaque;
	
	STREAM_BUFFER	*buffer;
	STREAM_BUFFER	*buffer2;
	int		buffer_chunk;
		
	int 		error;
	int		audio_parse_end;	// parser has parsed complete file
	int		audio_decoder_draining;
	int		audio_ac3_draining;
	int		audio_atempo_draining;
	int		video_parse_end;	// parser has parsed complete file
	int             video_decoder_drained;
	int		video_end;		// video is at the end of file
	int		stream_end;		// stream is at it's end
	
	STREAM_CHUNK_STORE aud;
	STREAM_CHUNK_STORE vid;
	STREAM_CHUNK_STORE sub;

	void 		*ro_ctx;		// reorder context for stupid codecs

	STREAM_IO	*io;
	STREAM_IO	*io2;
	
	STREAM_PARSER	*parser;
	int		parser_open;
	int		parser_extern;		// parser is not opened/closed by us!
	int		parser_paused;
	int 		parser_error;
	int		parser_mindata_size;
	int		parser_flags;
	int		parser_halt;
	int		parser_audio_discon;
	int		parser_video_discon;
	pthread_mutex_t	parser_buffer_mutex;
	void		*parser_priv;		// private data for parser
	STREAM_PARSER	*real_parser;
	STREAM_GET_PART_NAME get_part_name;
	int		parser_parse_once;
	
	STREAM_PLAYER	player;
	
	void		*mangler_priv;		// private data for mangler

	STREAM_DUMPER	*video_dumper;
	STREAM_DUMPER	*audio_dumper;

	STREAM_DEC_AUDIO *audio_dec;
	STREAM_RC 	audio_rc;

	STREAM_FILTER_AUDIO *audio_filter;
	STREAM_FILTER_AUDIO *audio_filter_compress;  // Compression/boost filter
	STREAM_FILTER_AUDIO *audio_filter_ac3;       // AC3 encoding filter
	STREAM_FILTER_AUDIO *audio_filter_atempo;    // Audio speed control filter (FFmpeg atempo backend)
	STREAM_FILTER_AUDIO *audio_filter_sonic;     // Audio speed control filter (Sonic backend)
	STREAM_FILTER_AUDIO *audio_filter_jni;
	int             audio_filter_enabled;
	int             audio_filter_level;
	int             audio_filter_night_on;

	STREAM_SINK_AUDIO *audio_sink;
	int		audio_sink_open;
	// Renderer leases exclude replacement of the audio decoder/filter/sink.
	pthread_mutex_t audio_lifecycle_mutex;
	pthread_cond_t audio_lifecycle_cond;
	int audio_reconfiguring;
	unsigned int audio_lifecycle_generation;
	int audio_readers;
	pthread_mutex_t audio_sink_mutex;	// orders compressed transactions with AudioTrack pause/play
	int audio_pause_requested;	// atomic: lets a writer yield to the pause barrier
	int		audio_session_id;
	
	STREAM_DEC_VIDEO *video_dec;
	int		video_dec_open;
	int		video_speed_num;
	int		video_speed_den;
	STREAM_RC 	video_rc;
	
	STREAM_VIDEO_MANGLER   *video_mangler;
	
	STREAM_DEC_SUB *sub_dec;

	STREAM_SINK_VIDEO *video_sink;
	// Serializes speed callbacks with decoder creation/destruction.
	pthread_mutex_t video_control_mutex;
	pthread_mutex_t video_sink_mutex;
	int		video_sink_count;

	VIDEO_FRAME	*frames[STREAM_MAX_FRAMES];
	int		num_frames;
	
	FRAME_Q		decode_q;
	FRAME_Q 	disp_q; 
	FRAME_Q		locked_q;
	FRAME_Q		codec_q;
	
	VIDEO_FRAME 	*decode_frame; 

	VIDEO_FRAME 	*current_frame;
	VIDEO_FRAME 	*current_out_frame;
	 
	VIDEO_FRAME	*out_frame;
	
	int		use_sink_frames;
	int		vtime_post_sink;
	
	void (*output_frame_fn)( struct STREAM *s, VIDEO_FRAME *frame, VIDEO_FRAME **qframe );

	int 		seek;
	
	STREAM_CDATA	cdata_now;
	STREAM_CDATA 	cdata_next;
	struct CBE	*cbe;

	STREAM_CHUNK_CACHE cc;
	
	CLEVER_BUFFER	audio_now;
	unsigned char 	*video_now;
	int		video_now_size;
	
	// current audio chunk size and read offset
	int 		audio_buffer_size;
	unsigned char 	*audio_buffer;
	
	char 		*sub_url[SUB_TRACK_MAX + 1 + 1];  // current path in slot "0"
	VIDEO_FRAME 	*subtitle_frame; 
	int 		subtitle_offset;
	int		subtitle_ratio_n;		// allow to scale sub timestamps with a given ratio
	int		subtitle_ratio_d;
	void		*subtitle_priv;		// private data for subtitles
	// The subtitle tracks the manifest of an adaptive stream lists. The parser sets this while it
	// opens and clears it before it closes; stream_sub_ext.c writes the tracks as subtitle files
	// next to the video (once, on the discovery worker), so they take the pipeline of external files.
	int		manifest_sub_count;
	int64_t		manifest_sub_start_ms;	// where the media starts on the timeline of the stream
	const char	*(*manifest_sub_language)( void *ctx, int index );
	int		(*manifest_sub_write)( void *ctx, int index, int64_t media_start_ms, const char *path );
	void		*manifest_sub_ctx;
	char		*manifest_sub_dir;	// where they are written, NULL until then
	int		manifest_sub_written;
	// Set to 1 by _seek_init() (stream_video.c) whenever the active subtitle track is an
	// external, bulk-fed-once text track (SRT/VTT/ASS -- see _is_ext_text() in
	// stream_subtitle.c). sub_engine_flush() clears whatever cues/events the engine already
	// has loaded on every seek, but external text tracks are only ever bulk-fed ONCE at track
	// open (stream_sub_ext_feed_engine(), gated by subtitle_frame being NULL) -- a seek does
	// NOT free subtitle_frame, so nothing would otherwise re-trigger that feed, leaving the
	// engine permanently empty for that track post-seek. _get_next_ext_sub() checks this flag
	// once the seek completes, re-feeds if set, then clears it. Internal embedded text tracks
	// don't need this: they keep receiving fresh packets from the demuxer every frame via the
	// per-frame block in _get_next_int_sub(), so a flush there is naturally refilled by the
	// next packet with no separate re-feed step required.
	int		subtitle_ext_needs_refeed;

	// -------------------------------------------------------------------
	// External-subtitle lifetime guard (for _owner_acquire() / _release()).
	// Stored in STREAM, not SUB_PRIV, to protect the subtitle_priv pointer
	// itself. If embedded in SUB_PRIV, a race condition during teardown
	// (stream_sub_ext_close) could cause a use-after-free if the struct is
	// freed just before a caller acquires the lock. Tied to the STREAM
	// lifecycle: initialized in stream_init(), destroyed in stream_close().
	pthread_mutex_t	subtitle_owner_lock;
	pthread_cond_t	subtitle_owner_cond;
	int		subtitle_owner_refs;	// callers currently inside an _owner_acquire()/_owner_release() pair
	int		subtitle_owner_closing;	// set while THIS stream's current subtitle_priv is being torn down; blocks new acquires until reset

	// Guards the live subtitle track table as one unit: which slots exist
	// (av.subs_max), their content (av.sub[i]'s fields), and which one is
	// selected (av.subs, subtitle). One lock rather than two, since reads
	// like subtitle->valid need both the pointer and its target stable
	// together. Writers are stream_sub_ext.c's _add_menu_entries() and
	// stream_sub_ext_close(), both on the discovery-worker thread; readers
	// needing it are stream_set_subtitle_stream() and
	// avos_mp_video_setsubtitletrack() (JNI thread) -- stream_sub_dec_thread
	// doesn't need it, already covered by the sub_tstate idle rendezvous.
	//
	// Without this lock, a manual track switch (JNI thread) racing the
	// discovery worker's autoscan/rebuild could produce a torn (av.subs,
	// subtitle) snapshot, or get silently reverted by the rescan's
	// post-rebuild reselect.
	//
	// Lifecycle mirrors subtitle_owner_lock: init in stream_init(),
	// destroy in stream_delete() -- NOT stream_close() -- since the
	// discovery worker can still be mid-scan when stream_close() runs.
	// stream_stop()'s later stream_sub_ext_close() ->
	// stream_sub_ext_wait_for_discovery() is what guarantees it's done,
	// and that happens after stream_close() but before stream_delete().
	pthread_mutex_t	subtitle_table_lock;

	// Bumped by every writer of (av.subs, subtitle) under subtitle_table_lock.
	// _stream_check_subtitles_sync() snapshots this before its (potentially
	// slow) rescan and rechecks it before its post-rebuild reselect write;
	// if it moved, a manual switch happened mid-scan and the reselect is
	// skipped instead of reverting that fresher choice.
	uint64_t	subtitle_select_generation;
	
	// current subtitle chunk
	STREAM_CDATA	cdata_sub;
	CLEVER_BUFFER	sub_buffer;
	int		subtitle_changed;
	int		subtitle_replay; // rebuild current cue from retained packets after switch
	int		subtitle_disabled; // sticky "none" selection: demux enqueue and decode/feed paths stay idle until a track is selected again
	int subtitle_pending;
	
	int 		error_count;
	int 		video_error;
	int 		video_error_qualifier;
	char	 	video_error_desc[STREAM_MAX_PATH_LEN + 1];
	int 		audio_error_qualifier;

	int		paused;
	int64_t		pause_started_ms;          // start of the current playback pause
	int		pause_timing_valid;
	int		paused_internal;
	int		speed;
	int		seek_paused;
	int 		seek_epoch;
	int		muted;

	int		sync_audio;
	int		sync_video;
	int 		sync_v_time;
	int 		sync_a_time;
	int		audio_preload;
	int		audio_stuff_zero;
	int		audio_start_pending;
	int		audio_start_pts;
	int		audio_start_target_ts;
	int		audio_start_gap_hold;	// Mode 1 first PTS is intentionally ahead; preserve it and delay the first IEC burst
	pthread_mutex_t mode2_heard_mutex;	// owns the complete Mode 2 heard-clock epoch state below
	UINT64		mode2_heard_epoch;	// increments whenever the Mode 2 heard-clock state is reset
	int		mode2_heard_interp_valid;	// direct-mode2 continuous heard clock seeded from submitted frontier
	int		mode2_heard_interp_ts;	// last interpolated heard TS
	int64_t		mode2_heard_interp_wall_ms;	// monotonic wall sample for interpolation
	int		mode2_heard_interp_raw_ts;	// latest submitted heard endpoint
	int		mode2_heard_interp_delay_ms;	// selected delay used for the current epoch
	int64_t		mode2_heard_interp_last_log_ms;
	int		mode2_heard_prevideo_phase_active;	// explicit pause/seek phase remains authoritative until video sync starts
	STREAM_MODE2_FRONTIER_REASON mode2_heard_frontier_seed_pending; // preserved across sync resets
	int64_t		mode2_seek_refill_until_ms;	// bounded seek refill: writes are not presentation progress
	// Same-output seek-start calibration; owned by mode2_heard_mutex. The
	// observation is per seek, while a qualified relative correction may survive
	// another seek on this audio lifecycle. Never retain absolute media time.
	struct {
		int pending;
		int valid;
		int seek_epoch;
		int reused;
		int correction_ms;
		int seed_ts;
		int applied_ms;
		int delay_ms;
		int fixed_ms;
		int format;
		int rate;
		unsigned int generation;
		int64_t seed_wall_ms;
		int64_t measured_wall_ms;
	} mode2_seek_calibration;
	STREAM_COMPRESSED_LEDGER compressed_ledger;	// complete compressed units submitted in this clock epoch
	STREAM_PRESENTATION_OBSERVATION presentation_observation;	// validated Android presentation evidence
	int64_t		mode2_shadow_last_log_ms;
	int		mode2_dynamic_clock_active;	// trusted AudioTimestamp currently bounds the heard clock
	int		mode2_dynamic_clock_ready;	// measured frontier caught the monotonic phase; renderer may reanchor
	int		mode2_dynamic_clock_ts;
	int64_t		mode2_dynamic_clock_wall_ms;
	int		mode2_dynamic_clock_last_delay_ms;
	int64_t		mode2_dynamic_clock_grace_until_wall_ms;
	int64_t		mode2_dynamic_clock_last_log_ms;
	int64_t		ac3_recode_next_write_wall_ms;	// media-time wall cursor for AC3-recode burst pacing
	int		ac3_recode_delay_ms;        // content offset read by the PCM-to-AC3 encoder
	int		ac3_recode_iec_rejected;	// retain Mode 2 after IEC creation fails in this playback
	int		ac3_film_enabled;		// fixed film adaptation opted in at stream open
	int		ac3_atempo_started;		// audio worker retains buffered film PCM through a return to 1x
	int		ac3_recode_pacer_valid;	// 0 until the AC3-recode wall-clock pacer is seeded
	int		ac3_recode_pacer_max_lead_ms;	// bounded write-ahead reservoir to subtract from heard time

	int		play_n_video_frames;
	int		play_n_video_one;
	int		play_n_audio_frames;
	int		play_n_video_time;
	int		play_n_old_time;
	int		seek_audio_target_ts;
	int		seek_audio_drop;
	int		seek_video_target_ts;
	int		seek_video_drop;
	volatile int	seek_video_target_pending;	// audio waits until video preroll reaches the seek target
	volatile int	seek_video_ready_ts;	// first current-epoch video frame admitted after seek
	int		seek_force_video_drop;
	int		seek_skip_initial_play;
	int		seek_preview_refining;	// exact preview pass after the immediate keyframe preview
	int		seek_preview_superseded;	// atomically set when a newer async seek is queued
	// x86 aligns int64_t to 4 bytes by default; atomic access requires 8.
	int64_t		seek_preview_refine_deadline_ms __attribute__((aligned(8))); // wall-clock deadline for partial preview fallback
	int		seek_use_target_sync;
	int		seek_target_sync_time;
	int		seek_frame;
	int		seek_end_of_stream;	// last seek targeted at/after the duration; complete instead of replaying the tail
	int		warmup_video_frames;
	int		slideshow;	// this stream is a slideshow (fps < 1)
	int		audio_resume_pending;
	int		audio_resume_write_committed; // atomic: PCM accepted since resume preparation
	int		audio_resume_valid_pending;
	int		pcm_reanchor_state;
	int		pcm_reanchor_seek_epoch;
	int		pcm_reanchor_source;
	int		pcm_reanchor_delay_ms;
	int		pcm_startup_seed_delay_ms;
	int		pcm_startup_correction_pending;
	int		pcm_startup_correction_seek_epoch;
	int		pcm_startup_correction_speed_epoch;
	int		video_hold_for_delay;
	int		video_hold_for_resume_audio;
	int		audio_speed_diag_epoch;
	int		audio_speed_diag_writes_left;
	int		audio_speed_last_atempo_delay_ms;
	int		audio_speed_atempo_stable_count;
	int		audio_speed_last_atempo_state;
	int		audio_speed_stabilized_atempo_delay_ms;

	// AudioTrack PlaybackParams speed-epoch checkpoint.
	// Re-armed on every AT speed change (including return to 1.0).
	// Cleared on seek, flush, or stop.  Drives heard_ts from AT presented-frame
	// delta rather than from the write-burst clock (audio_time - last_good_delay_ms).
	int		at_speed_epoch_active;
	unsigned int	at_speed_epoch_generation;
	int		at_speed_epoch_transition;
	double		at_speed_epoch_heard_ts;        // fractional heard_ts (TS) at checkpoint
	float		at_speed_epoch_speed;           // applied speed at checkpoint
	UINT64		at_speed_epoch_presented_frames;// AT presented frame position at checkpoint
	int		at_speed_epoch_rate;            // AT sample rate at checkpoint
	UINT64		at_speed_epoch_frames_cached;   // last playhead sample read during epoch
	// Before the first speed change, pair the accepted PCM frontier with a
	// direct playhead sample. Protected by the checkpoint mutex as above.
	int		at_speed_epoch_seed_valid;
	int		at_speed_epoch_seed_audio_ts;
	int		at_speed_epoch_seed_heard_ts;
	UINT64		at_speed_epoch_seed_frames;
	int		at_speed_epoch_seed_rate;
	int		atempo_ledger_active;
	int		atempo_ledger_count;
	int		atempo_ledger_write;
	UINT64		atempo_ledger_output_frames;
	UINT64		atempo_ledger_base_written_frames;
	int64_t		atempo_ledger_next_ts_us;
	int64_t		atempo_ledger_last_log_ms;
	int64_t		atempo_ledger_dense_until_ms;
	// RST(media) baseline captured ONCE per ledger epoch (arm/seek/flush), NOT per
	// speed step.  The commit poll anchors the timeline to this filter-paced media
	// clock instead of the TS_TO_RST_TIME() projection, which lags the audible
	// playhead by the sink+wrapper+ring backlog.
	int		atempo_epoch_rst;               // RST(media) ms at ledger epoch
	// Running media/RST cursor advanced per reserve from af media-consumed deltas
	// (ns_in - ring).  next_rst_us is the RST(media) clock the ledger reports to
	// the commit poll.
	int64_t		atempo_ledger_next_rst_us;      // RST(media) us at next reserve
	INT64		atempo_ledger_media_cursor;     // last (ns_in - ring) media frame
	int		atempo_ledger_media_valid;      // media cursor initialised this epoch
	// Post-playhead sink latency in output frames, self-calibrated at 1.0x
	// against the legacy heard model.  Survives ledger re-arms (track property).
	int64_t		atempo_ledger_lat_frames;
	int		atempo_ledger_lat_samples;
	int		atempo_ledger_lat_valid;
	int64_t		atempo_ledger_lat_last_ms;
	// Calibration paired with sink_ref_time under anchor_mutex, consumed only
	// by the put_time callback at any software speed. Negative means unavailable.
	int		pcm_playhead_latency_us;
	// Last PCM clock publication before user delay, protected by pcm_clock_mutex
	// in stream_sync.c (also held for reference/bridge invalidation).
	// Used only to enter the calibrated playhead without a write-boundary jump.
	// Accepted-write mapping for the plain 1x PCM presentation clock.
	// All fields below are protected by pcm_clock_mutex in stream_sync.c.
	int pcm_written_valid;
	int pcm_written_ts;
	UINT64 pcm_written_frames;
	int pcm_written_rate;
	int pcm_written_seek_epoch;
	int pcm_written_speed_epoch;
	unsigned int pcm_written_audio_generation;
	unsigned int pcm_written_version;
	int pcm_presented_valid;
	int pcm_presented_ts;
	int		pcm_clock_ref_valid;
	int		pcm_clock_ref_ts;
	int64_t		pcm_clock_ref_wall_ms;
	int		pcm_clock_ref_seek_epoch;
	int		pcm_clock_ref_speed_epoch;
	unsigned int	pcm_clock_ref_audio_generation;
	int		pcm_clock_ref_av_delay;
	int		pcm_clock_ref_source;
	int		pcm_clock_ref_dbg_delay;
	double		pcm_clock_ref_rst_anchor;
	double		pcm_clock_ref_ts_anchor;
	double		pcm_clock_ref_speed;
	// Provisional timestamp-to-head continuity only; never calibration evidence.
	// Protected by the same short-held PCM lock, including renderer queries.
	int		pcm_head_bridge_active;
	int		pcm_head_bridge_estimated; // continuity only; never speed-commit evidence
	int		pcm_head_bridge_samples;
	int64_t		pcm_head_bridge_start_ms;
	int64_t		pcm_head_bridge_advance_ms;
	int		pcm_head_bridge_rate;
	UINT64		pcm_head_bridge_last_frames;
	int64_t		pcm_head_bridge_offset_ms;
	// Playhead-gated video commits shared by atempo and Sonic speed changes.
	// The filter switches speed immediately, but ~300-400ms of old-speed output
	// is still queued in the sink; switching the video timeline at write time
	// makes video and audible content advance at different media rates during
	// the drain, leaving a permanent offset of queue_ms * delta_speed per step.
	// Defer the video-side commit until the playhead crosses the output-frame
	// boundary where new-speed content begins.  Ramp steps can arrive faster
	// than the ~400ms drain gate, so checkpoints are held in an ordered FIFO
	// and promoted strictly in order (a single slot would collapse the ramp:
	// later arms overwrote earlier un-promoted commits, jumping the video
	// timeline straight to the final speed).
	STREAM_ATEMPO_COMMIT atempo_commit_q[STREAM_ATEMPO_COMMIT_MAX];
	int		atempo_commit_head;        // index of front (oldest) checkpoint
	int		atempo_commit_count;       // number of queued checkpoints
	STREAM_ATEMPO_LEDGER_ENTRY atempo_ledger[STREAM_ATEMPO_LEDGER_SIZE];

	ID3_TAG		tag;
	int		tag_new;
	
	APIC		apic;
	int		apic_new;
	
	audio_ctx_t	*audio_ctx;
	void 		*user_ctx;
	int		vol_l;
	int		vol_r;

	int		cpu_prio;
	
	int		fps_start;
	int		fps_count;
	void		*surface_handle;
	void *sub_engine;

} STREAM;
#define STREAM_POS_MAX 1000

//
//	PUBLIC STREAM PLAYER API
//
#define	STREAM_PAUSED			0x0001	// open the stream, but pause it immediately
#define	STREAM_THUMB			0x0002	// open the stream for thumbnail extraction
#define	STREAM_NO_AUDIO			0x0004	// play without sound even if there is audio
#define	STREAM_NO_INDEX			0x0008	// do not try to read the AVI/ASF index
#define	STREAM_LOOP			0x0010	// loop back to start at end of file
#define	STREAM_THUMB_PLAY		0x0020	// open the stream for thumbnail animation
#define	STREAM_NO_AUDIO_CODEC		0x0040	// do not encode/decode audio, just pass through the compressed data
#define	STREAM_NO_VIDEO_CODEC		0x0080	// do not encode/decode video, just pass through the compressed data
#define	STREAM_UNCUT			0x0100	// do not take editing into account when playin the stream
#define STREAM_LATE_INDEX		0x0200	// read index asynchrously to speed up video start time
#define	STREAM_MULTI			0x0400	// rec:  split the recorded stream into multiple segments if max file_size reached
					// play: play all segments of a multirecorded file
#define	STREAM_NO_VIDEO			0x0800	// play without video even if there is video
#define	STREAM_NO_DEINT			0x1000	// do not use deinterlacer
#define	STREAM_FILE_NONLOCAL		0x2000	// the file is not local, so there is no drive to sleep
#define	STREAM_THUMB_DRM		0x4000	// open the stream for thumbnail animation with drm
#define	STREAM_NOT_INTERLEAVED		0x8000	// force the parser to treat the file as not interleaved
#define	STREAM_NO_SUBTITLES		0x10000	// play without subtitles
#define	STREAM_TIMESHIFT		0x20000	// for live streams, write/read data from the HDD if we do not play fast enough
#define	STREAM_RESIZE_BUFFER 		0x40000	// allow to resize buffer
#define	STREAM_MPEG_SKIP_PSI_PREPARSE	0x80000	// skipping preparse MPEG PSI that come from RTSP
#define	STREAM_SUBTITLES_CLEAN_TAGS	0x100000 // clean html tags in subtitles

STREAM *stream_new( void );
int 	stream_delete( STREAM **s );
int 	stream_open    (STREAM 	        *s, 		// STREAM structure
			STREAM_URL	*src,
			int		etype,		// extended type
			int 		flags );	// see above flags definition
int 	stream_start( STREAM *s );
int 	stream_stop( STREAM *s );

enum {
	STREAM_SEEK_FORWARD = 0,
	STREAM_SEEK_BACKWARD,
};

enum {
	STREAM_SEEK_STRICT = 0,
	STREAM_SEEK_RELAXED,
};

int	stream_seekable  ( STREAM *s );
int	stream_pauseable ( STREAM *s );
int	stream_seek_time ( STREAM *s, int time,  int dir, int flags );
int	stream_seek_time_frame_accurate( STREAM *s, int time, int target_ts, int dir, int flags );
int	stream_seek_pos  ( STREAM *s, int pos,   int dir, int flags );
int	stream_seek_frame( STREAM *s, int frame, int dir, int force_reload );
void	stream_seek_preview_supersede( STREAM *s );
int	stream_set_speed( STREAM *s, STREAM_SPEED speed );
int	stream_set_audio_stream( STREAM *s, int audio_stream );
int	stream_refresh_audio_stream( STREAM *s );
int	stream_set_audio_filter_level( STREAM *s, int level, int night_on );
void	stream_set_audio_downmix( int downmix );
// Audio speed backend selection: 0 = FFmpeg atempo, 1 = AudioTrack PlaybackParams, 2 = Sonic
// Internal opt-in for fixed film adaptation before the AC3 encoder.
#define AUDIO_SPEED_AC3_FILM 3
void	stream_set_audio_speed_backend( int backend );
int	stream_filter_audio_atempo_get_ledger_stats( STREAM_FILTER_AUDIO *f, UINT64 *out_samples, int *fifo_samples, int *rate );
int stream_filter_audio_atempo_take_speed_commit(STREAM_FILTER_AUDIO *f, float *speed, UINT64 *boundary);
int stream_filter_audio_atempo_needs_format_drain(STREAM_FILTER_AUDIO *f, const AUDIO_FRAME *frame);
int stream_filter_audio_sonic_needs_format_drain(STREAM_FILTER_AUDIO *f, const AUDIO_FRAME *frame);
int	stream_filter_audio_atempo_get_audit_state( STREAM_FILTER_AUDIO *f, INT64 *ns_in, INT64 *ns_out, int *ring, int *rate );
int	stream_filter_audio_atempo_lookup_output_media( STREAM_FILTER_AUDIO *f, UINT64 out_start, int nframes, INT64 *media_span_frames, int *rate );
int	stream_check_subtitles( STREAM *s );
int	stream_set_subtitle_stream( STREAM *s, int sub_stream );
void	stream_disable_subtitles( STREAM *s );
void	stream_audio_mute    ( STREAM *s );
void	stream_audio_unmute  ( STREAM *s );
int	stream_audio_is_muted( STREAM *s );
int	stream_get_heard_audio_ts( STREAM *s, int fallback_ts );
double	stream_get_audiotrack_epoch_ts( STREAM *s, UINT64 frames, int rate, double fallback_ts );
int	stream_get_heard_audio_ts_renderer_locked( STREAM *s, int fallback_ts );
int	stream_atempo_ledger_lookup_rst( STREAM *s, UINT64 playhead, int playhead_rate, int *state );
int stream_atempo_presentation(STREAM *s, UINT64 *playhead, int *rate, int *ts, int *rst, int *state);
int	stream_get_anchor_delay_ms( STREAM *s, int allow_static );
int	stream_get_pcm_startup_seed_delay_ms( STREAM *s );
AUDIO_PROPERTIES *stream_audio_get_sink_props( STREAM *s );
void    stream_audio_copy_sink_from_source( STREAM *s );
void    stream_audio_sink_failed( STREAM *s, const char *reason );
int     stream_audio_read_acquire(STREAM *s);
void    stream_audio_read_release(STREAM *s);
void    stream_audio_reconfigure_begin(STREAM *s);
void    stream_audio_reconfigure_end(STREAM *s);
void    stream_audio_reset_ac3_passthrough_state(void);
void    stream_audio_wait_for_passthrough_idle(STREAM *s, const char *reason);
int	stream_pause    ( STREAM *s );
void	stream_un_pause ( STREAM *s, int was_paused );
#ifdef CONFIG_SFDEC
void    sfdec2_reset_sync_state_on_seek( STREAM *s );
void    sfdec2_android_sync_on_pause( STREAM *s, int paused );
void    sfdec2_refresh_sched_anchor( STREAM *s );
// Caller holds video_sink_mutex.
void    sfdec2_refresh_sched_anchor_locked( STREAM *s );
// sample_ns=0 retains the plain PCM/PlaybackParams renderer clock selection.
int     sfdec2_request_pcm_startup_correction( STREAM *s, int heard_ts, INT64 sample_ns );
#else
static inline void sfdec2_reset_sync_state_on_seek( STREAM *s ) {}
static inline void sfdec2_android_sync_on_pause( STREAM *s, int paused ) {}
static inline void sfdec2_refresh_sched_anchor( STREAM *s ) {}
static inline void sfdec2_refresh_sched_anchor_locked( STREAM *s ) {}
static inline int sfdec2_request_pcm_startup_correction( STREAM *s, int heard_ts, INT64 sample_ns ) { return 1; }
#endif
int	stream_is_paused( STREAM *s );
int     stream_get_current_speed( STREAM *s );
int     stream_get_current_time ( STREAM *s, int *total_time );
int     stream_get_buffered_time( STREAM *s, int *total_time );
int     stream_get_current_pos  ( STREAM *s, int *total_pos  );
int     stream_get_buffered_pos ( STREAM *s, int *total_pos  );
int     stream_get_current_audio_stream( STREAM *s  );
int	stream_get_audio_session_id( STREAM *s );	
VIDEO_FRAME *stream_get_current_frame( STREAM *s );
int	stream_resize( STREAM *s );
int	stream_redraw( STREAM *s );

int 	stream_set_stop_handler     ( STREAM *s, STOP_HANDLER stop           );
int 	stream_set_abort_handler    ( STREAM *s, ABORT_HANDLER abort         );
int	stream_set_progress_handler ( STREAM *s, PROGRESS_HANDLER progress   );
int	stream_set_per_frame_handler( STREAM *s, PER_FRAME_HANDLER per_frame );
int	stream_set_av_delay         ( STREAM *s, int av_delay );
int	stream_set_av_speed         ( STREAM *s, float av_speed );
void	stream_atempo_commit_poll   ( STREAM *s );
void stream_atempo_commit_finish(STREAM *s);
int stream_atempo_commit_queue(STREAM *s, float speed, UINT64 boundary);
int	stream_can_apply_av_speed   ( STREAM *s );

int 	stream_set_crypt( STREAM *s, int crypt, void *key );
void 	stream_set_size( STREAM *s, UINT64 size );
void 	stream_set_buffer_size( STREAM *s, int buffer_size );
void 	stream_set_buffer_flags( STREAM *s, int flags, void *opaque );
void 	stream_set_aspect_ratio( STREAM *s, int aspect_n, int aspect_d );
void 	stream_set_max_video_dimensions( STREAM *s, int max_width, int max_height );
void	stream_set_audio_max_channels( STREAM *s, int max_channels );
void 	stream_set_message_cb( STREAM *s, STREAM_MESSAGE_CB message_cb );
void 	stream_set_ask_audio( STREAM *s, STREAM_ASK_AUDIO ask );
void 	stream_set_ask_video( STREAM *s, STREAM_ASK_VIDEO ask );
void 	stream_set_drm_ctx( STREAM *s, DRM_CTX *drm_ctx );
void    stream_set_user_ctx( STREAM *s, void *ctx );
void   *stream_get_user_ctx( STREAM *s);
int 	stream_get_tag_state( STREAM *s, int *tag_new, int *apic_new );
int 	stream_get_tag      ( STREAM *s, ID3_TAG *tag, APIC *apic    );
int	stream_get_chapter  ( STREAM *s, int num, STREAM_CHAPTER *chapter );
void 	stream_set_subtitle_offset( STREAM *s, int offset );
void	stream_set_subtitle_ratio( STREAM *s, int n, int d );
void	stream_set_subtitle_url( STREAM *s, const char **url_list );
int 	stream_set_abort( STREAM *s );
int	stream_set_volume( STREAM *s, int vol_l, int vol_r );
void	stream_set_surface_handle( STREAM *s, void *surface_handle );
void	*stream_get_surface_handle( STREAM *s );
void    stream_set_start_time( STREAM *s, int time );
void    stream_set_stop_time ( STREAM *s, int time );
void    stream_set_video_sink( STREAM *s, STREAM_SINK_VIDEO *sink );
void    stream_set_audio_sink( STREAM *s, STREAM_SINK_AUDIO *sink );
STREAM_SINK_VIDEO *stream_get_video_sink( STREAM *s );
STREAM_SINK_AUDIO *stream_get_audio_sink( STREAM *s );

int 	stream_get_index( STREAM *s, int *time, void **data, int *size );

int	stream_get_part_name( char *part_name, const char *full_path, int part_num );
int	stream_is_part_name ( const char *full_path, const char *ext );
void	stream_set_cpu_priority( STREAM *s, int cpu_prio );

//
//	INTERNAL API
//

// to cope with video frames size (can be HUGE, needs to be increased with resolution increase)
// history 2019 *2 again for H264 4K peak rates -> 1024 * 1536 * 4, 2015 *2 for H265 4K -> 1024 * 1536 * 2, 2011 1024 * 1024 -> 1024 * 1536 for HD frames
#define VIDEO_MINDATA_SIZE		(1024 * 1536 * 4)
#define VIDEO_OVERLAP_SIZE		VIDEO_MINDATA_SIZE

int 	stream_init ( STREAM *s );
int 	stream_close( STREAM *s );
int	stream_drive_sleep( STREAM *s );
int 	stream_check_parts( const char *full_path );
int 	stream_parse_parts( STREAM *s );
int 	stream_set_error( STREAM *s, int error );
int 	stream_get_error( STREAM *s );
void 	stream_show_flags( int flags );
void 	stream_show_props( STREAM *s );
void 	stream_show_short_props( STREAM *s );
void 	stream_show_rc( STREAM_RC *rc );

void 	*stream_audio_dec_thread( void *data );

void 	stream_audio_flush( STREAM *s );
void	stream_audio_prepare_resume( STREAM *s );

int	stream_sync_video( STREAM *s, int video_time );
int	stream_sync_audio( STREAM *s, int audio_time );

int 	stream_lock_frame       ( STREAM *s, void *tag );
VIDEO_FRAME *stream_unlock_frame( STREAM *s, void *tag );
VIDEO_FRAME *stream_get_frame   ( STREAM *s, void *tag );

static inline UINT64 stream_get_size( STREAM *s )
{
	return s->size;
}

// Returns the currently active audio speed control filter (atempo or Sonic),
// whichever backend is open. NULL when audio speed is disabled or backend is
// AudioTrack PlaybackParams. atempo and sonic filters are mutually exclusive:
// only one is ever open at a time (see stream_open_audio_filter()).
// Both backends expose output/media accounting and speed checkpoints through
// the vtable. Only the legacy FFmpeg audit accessor remains atempo-specific.
static inline STREAM_FILTER_AUDIO *stream_get_audio_speed_filter( STREAM *s )
{
	if( s->audio_filter_atempo ) return s->audio_filter_atempo;
	if( s->audio_filter_sonic )  return s->audio_filter_sonic;
	return NULL;
}

static inline int stream_speed_output_state(STREAM *s, UINT64 *frames, int *queued, int *rate)
{
	STREAM_FILTER_AUDIO *f = stream_get_audio_speed_filter(s);
	return f && f->get_output_state && f->get_output_state(f, frames, queued, rate);
}

static inline int stream_speed_take_commit(STREAM *s, float *speed, UINT64 *boundary)
{
	STREAM_FILTER_AUDIO *f = stream_get_audio_speed_filter(s);
	return f && f->take_speed_commit && f->take_speed_commit(f, speed, boundary);
}

static inline int stream_speed_output_media(STREAM *s, UINT64 start, int frames, INT64 *media, int *rate)
{
	STREAM_FILTER_AUDIO *f = stream_get_audio_speed_filter(s);
	return f && f->lookup_output_media && f->lookup_output_media(f, start, frames, media, rate);
}
int     stream_get_time_default( STREAM *s, int *total_time );

int 	stream_get_total_rate( STREAM *s );
int 	stream_abort( STREAM *s );
void 	stream_CDATA_from_SC( STREAM_CDATA *cdata, STREAM_CHUNK *sc );
void 	stream_yield( void );
void 	stream_yield_RT( void );
int  	stream_add_chapter( STREAM *s, UINT64 start, UINT64 end, const char *title );
void    stream_set_audio_name( AUDIO_PROPERTIES *audio, int track_num );
void    stream_set_subtitle_name( SUB_PROPERTIES *subtitle, int track_num );
int     stream_put_chunk_cache( STREAM_CHUNK_CACHE *cc, CBE *cbe, STREAM_CDATA *cdata );
int     stream_get_chunk_cache( STREAM_CHUNK_CACHE *cc, CBE *cbe, STREAM_CDATA *cdata );

STREAM_SINK_VIDEO *stream_get_default_video_sink( STREAM *s );
STREAM_SINK_AUDIO *stream_get_default_audio_sink( void );

//
// STREAM BUFFER
//
static inline int stream_buffer_chunk( STREAM *s )
{
	return s->buffer_chunk;
}

static inline void stream_set_buffer_chunk( STREAM *s, int size )
{
	s->buffer_chunk = size / 512 * 512;
}

static inline UINT64 pad_to_buffer_chunk( STREAM *s, UINT64 size )
{
	UINT64 STREAM_BUFFER_CHUNK = stream_buffer_chunk( s );
	return ((size + STREAM_BUFFER_CHUNK - 1 ) / STREAM_BUFFER_CHUNK) * STREAM_BUFFER_CHUNK;
}

enum {
	BUFFER_RDWR = 0,
	BUFFER_SLEEP,
	BUFFER_NO_SLEEP,
};

int  	stream_buffer_open	( STREAM_BUFFER *buffer, STREAM *s, STREAM_IO *io, 
				  int buffer_size, int overlap_size, UINT64 start, UINT64 end, UINT32 flags, const char *tag );
int 	stream_buffer_split	( STREAM_BUFFER *buffer, STREAM *s, STREAM_IO *io, 
				  int buffer_size, int overlap_size, UINT64 start, UINT64 end, UINT32 flags, const char *tag, STREAM_BUFFER *src );
int 	stream_buffer_resize_and_rebuffer( STREAM_BUFFER *buffer, int new_size );
int  	stream_buffer_flush	( STREAM_BUFFER *buffer ); 

static inline UINT stream_sink_buffer_get_pos( STREAM_BUFFER *buffer )
{
	return buffer->buf_write_pos;
}

static inline int stream_buffer_end( STREAM_BUFFER *buffer )
{
	return buffer->buf_end;
}

int 	stream_buffer_set_pos( STREAM_BUFFER *buffer, UINT64 pos, int force_reload );
int 	stream_buffer_set_pos_seek( STREAM_BUFFER *buffer, UINT64 pos, int force_reload );

UINT64 	stream_buffer_get_pos( STREAM_BUFFER *buffer );
UINT    stream_buffer_get_buf_pos( STREAM_BUFFER *buffer );
UCHAR 	*stream_buffer_get_pointer( STREAM_BUFFER *buffer );

UCHAR 	stream_buffer_peek_byte( STREAM_BUFFER *buffer, int offset );
UCHAR 	stream_buffer_read_byte( STREAM_BUFFER *buffer );
void 	stream_buffer_read     ( STREAM_BUFFER *buffer, UCHAR *data, int size );
UINT64  stream_buffer_skip     ( STREAM_BUFFER *buffer, int offset );

int 	stream_buffer_write    ( STREAM_BUFFER *buffer, const UCHAR *data, int size );

int 	stream_buffer_EOF( STREAM_BUFFER *buffer );

int 	stream_buffer_get_free( STREAM_BUFFER *buffer );
int 	stream_buffer_get_used( STREAM_BUFFER *buffer );
int 	stream_buffer_get_head( STREAM_BUFFER *buffer );
int 	stream_buffer_get_tail( STREAM_BUFFER *buffer );

void    stream_buffer_skip_buf_pos( STREAM_BUFFER *buffer, int offset );
void    stream_buffer_skip_pos    ( STREAM_BUFFER *buffer, INT64 offset );

void 	stream_buffer_free_data    ( STREAM_BUFFER *buffer, STREAM_CHUNK *sc );
void 	stream_buffer_free_all_data( STREAM_BUFFER *buffer, UINT64 pos, UINT buf );

//
// STREAM PARSER
//
#define STREAM_INDEX_SIZE	(384 * 1024)

#define	STREAM_PARSER_LIVE			0x0001	// the stream is live, not from HDD
#define	STREAM_PARSER_NO_PREBUFFER		0x0002	//
#define	STREAM_PARSER_FILE_NONLOCAL		0x0004	//
#define	STREAM_PARSER_TIMESHIFT			0x0008
#define	STREAM_PARSER_MPEG_SKIP_PSI_PREPARSE	0x0010
#define	STREAM_PARSER_THUMB			0x0020	// the stream is for thumbnail extraction only

int  	stream_parser_open ( STREAM *s, int buffer_size, int flags );
int  	stream_parser_close( STREAM *s );
int  	stream_parser_pause( STREAM *s, int paused );

int 	stream_parser_prebuffer( STREAM *s, STREAM_BUFFER *buffer, int min_data );
int 	stream_parser_can_parse( STREAM_BUFFER *buffer, int *end );
int 	stream_parser_can_output( STREAM *s );
int  	stream_parser_parse( STREAM *s );
int 	stream_parser_parse_not_interleaved( STREAM *s, PARSER_PARSE_CHUNK parse_video, PARSER_PARSE_CHUNK parse_audio  );
int 	stream_parser_guess_msPerFrame(STREAM *s);
int 	stream_parser_calc_rate( STREAM *s );
int  	stream_parser_add_chunk( STREAM *s, STREAM_CHUNK *sc );
int 	stream_parser_can_add_chunks( STREAM *s );
void 	stream_parser_clear_chunks( STREAM *s );
int 	stream_parser_set_audio_stream( STREAM *s, int audio_stream );
int 	stream_parser_preparse(STREAM *s);

int 	stream_parser_audio_chunk_num( STREAM *s );
int 	stream_parser_video_chunk_num( STREAM *s );
int 	stream_parser_subtitle_chunk_num( STREAM *s );
int 	stream_parser_audio_chunk_max( STREAM *s );
int 	stream_parser_video_chunk_max( STREAM *s );
int 	stream_parser_subtitle_chunk_max( STREAM *s );
int 	stream_parser_put_audio_chunk   ( STREAM *s, STREAM_CHUNK *c );
int 	stream_parser_put_video_chunk   ( STREAM *s, STREAM_CHUNK *c );
int 	stream_parser_put_subtitle_chunk( STREAM *s, STREAM_CHUNK *c );
int 	stream_parser_get_audio_chunk   ( STREAM *s, STREAM_CHUNK *c );
int 	stream_parser_get_video_chunk   ( STREAM *s, STREAM_CHUNK *c );
int 	stream_parser_get_subtitle_chunk( STREAM *s, STREAM_CHUNK *c );
void 	stream_parser_clear_audio_chunks   ( STREAM *s );
void 	stream_parser_clear_video_chunks   ( STREAM *s );
void 	stream_parser_clear_subtitle_chunks( STREAM *s );
int     stream_parser_send_video_extra( VIDEO_PROPERTIES *video, CBE *cbe, int *size );

STREAM_CHUNK *stream_parser_peek_n_audio_chunk(STREAM *s, int n, UCHAR **data );

STREAM_CHUNK *stream_parser_peek_video_chunk( STREAM *s, STREAM_CHUNK *c );
STREAM_CHUNK *stream_parser_peek_audio_chunk( STREAM *s, STREAM_CHUNK *c );
STREAM_CHUNK *stream_parser_peek_sub_chunk  ( STREAM *s, STREAM_CHUNK *c );

int 	stream_parser_get_audio_cdata       ( STREAM *s, CLEVER_BUFFER *audio_buffer, STREAM_CDATA *cdata );
int 	stream_parser_get_audio_cdata_header( STREAM *s, CLEVER_BUFFER *audio_buffer, STREAM_CDATA *cdata );
int 	stream_parser_get_subtitle_cdata    ( STREAM *s, CLEVER_BUFFER *sub_buffer,   STREAM_CDATA *cdata );
int 	stream_parser_pauseable( STREAM *s );

//
// STREAM VIDEO MANGLER
//
extern STREAM_VIDEO_MANGLER 	stream_video_mangler_MPEG2;
extern STREAM_VIDEO_MANGLER 	stream_video_mangler_H264;
extern STREAM_VIDEO_MANGLER	stream_video_mangler_REAL;

#include "stream_config.h"

void define_default_stream_buffer_size(int size);
int get_default_stream_buffer_size();
void define_default_stream_max_iframe_size(int size);
int get_default_stream_max_iframe_size();

#endif

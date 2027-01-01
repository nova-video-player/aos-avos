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

#ifndef ADAPTIVE_FETCH_H
#define ADAPTIVE_FETCH_H

#include <libavformat/avformat.h>
#include "hls_playlist.h"

//	An HLS client that downloads the playlists and segments itself and hands them to ordinary
//	demuxers, instead of FFmpeg's HLS demuxer.
//
//	What this makes possible that FFmpeg's demuxer does not:
//	  - the download is measured while it runs, so that a slow one is noticed at once and can
//	    be abandoned for the same segment of a lower quality,
//	  - qualities are switched at segment boundaries. Each quality has its own demuxer that is
//	    fed the segments of that quality only, so nothing has to be spliced, and live fragmented
//	    MP4 can switch like anything else.
//
//	Only playlists it fully understands are handled. adaptive_fetch_open() returns NULL for the others
//	(a media playlist, encrypted, discontinuities, separate audio playlists (live), ...)
//	and says why, the caller plays those with FFmpeg's demuxer.
//
//	Packets come out with the stream indexes and time bases of the format returned by
//	adaptive_fetch_open_input(), whatever quality they are from.

typedef struct ADAPTIVE_FETCH ADAPTIVE_FETCH;



typedef struct {
	const AVDictionary *http;          // options for every request, copied
	int  (*interrupt)( void *opaque ); // not 0 to abort waits of the reader
	int  (*buffered_ms)( void *opaque );  // media the consumer holds, for the quality decisions
	int     audio_track;                  // the alternative audio the user chose, counted from 1 in the order of the manifest, 0 for the default
	int64_t fixed_bandwidth;              // > 0: play the quality with this bandwidth (or the best below it) and never switch
	int  (*can_switch)( void *opaque );   // 0 while the consumer cannot follow a change of quality, NULL: always
	void  *opaque;
	int    max_height;                 // the best quality up to this height is played first
	int    ahead_ms;                   // how far to download ahead, 0 for the default
} ADAPTIVE_FETCH_PARAMS;

// A track whose qualities and segments come from a manifest (DASH, Smooth Streaming) and not from
// HLS playlists. The qualities are HLS_VARIANTs, their url is only a name.
typedef struct {
	HLS_MASTER *master;        // owned by the caller, who keeps it until the fetcher is closed
	HLS_MEDIA *(*load)( void *opaque, int variant, int force );  // the segments of a quality, a new
	                                                              // object, NULL on failure; force: a
	                                                              // live manifest is read again
	// Changes a downloaded segment: *data (av_malloc()ed) and *size may be replaced, the old buffer is
	// freed by the caller then. Optional. A negative return fails the quality.
	int       (*filter)( void *opaque, int variant, const HLS_SEGMENT *segment, uint8_t **data, size_t *size );
	void       *opaque;
	int         audio;         // an audio track: its best quality only, no switching
	int64_t     start_ms;      // live: where on the timeline to start, -1 for near the live edge
	int64_t     start_seq;     // live: the media sequence number to start with (playlists of one stream that are
	                           // numbered alike), -1 for none. Used when the playlist has that segment, of about
	                           // start_duration_ms, else start_ms or the live edge
	int         start_duration_ms;
} ADAPTIVE_FETCH_SOURCE;

ADAPTIVE_FETCH *adaptive_fetch_open_source( const ADAPTIVE_FETCH_SOURCE *source, const ADAPTIVE_FETCH_PARAMS *params, const char **why_not );

// Reads a small file (a manifest) through the same HTTP options. Returns a NUL terminated buffer to
// free with av_free(), NULL on failure. A range is applied when offset >= 0. *final_url, when not
// NULL, receives the address after redirects (free() it).
uint8_t *hls_http_get( const AVDictionary *http, int (*interrupt)( void * ), void *opaque, const char *url,
		int64_t offset, int64_t length, size_t max, size_t *size, char **final_url );

// Where on the timeline the first segment starts (for a live stream: where it starts playing).
int64_t adaptive_fetch_start_ms( const ADAPTIVE_FETCH *fetch );

// The media sequence number and the duration of the segment a live stream starts with, -1 when it is not
// a live stream.
int64_t adaptive_fetch_start_seq( const ADAPTIVE_FETCH *fetch, int *duration_ms );

// Fetches the master playlist and the first media playlist. NULL when it cannot be played here,
// *why_not then holds a short reason (a constant string), or "error" when the download failed.
ADAPTIVE_FETCH *adaptive_fetch_open( const char *url, const ADAPTIVE_FETCH_PARAMS *params, const char **why_not );

// Opens the demuxer of the first segments in *fmt, allocating it when *fmt is NULL. The caller
// probes its streams as for any input, then reads with adaptive_fetch_read().
int adaptive_fetch_open_input( ADAPTIVE_FETCH *fetch, AVFormatContext **fmt, AVDictionary **options );

// Like av_read_frame().
int adaptive_fetch_read( ADAPTIVE_FETCH *fetch, AVPacket *packet );

// Like avformat_seek_file() to ts_us: the next packets are those from the last key frame at or
// before it. ts_us is in the timestamps of the packets (start_time of the format included).
// Not possible for live streams.
int adaptive_fetch_seek( ADAPTIVE_FETCH *fetch, int64_t ts_us );

int64_t adaptive_fetch_duration_ms( const ADAPTIVE_FETCH *fetch );   // 0 for live streams
int     adaptive_fetch_is_live( const ADAPTIVE_FETCH *fetch );

// The qualities the stream offers that can be played, see hls_master_qualities(). 0 for an audio track.
int     adaptive_fetch_qualities( const ADAPTIVE_FETCH *fetch, HLS_QUALITY *out, int max );

// Number of quality changes so far, and the height and bandwidth of the quality being read.
int     adaptive_fetch_switches( const ADAPTIVE_FETCH *fetch );
void    adaptive_fetch_quality( const ADAPTIVE_FETCH *fetch, int *height, int64_t *bandwidth );

void    adaptive_fetch_close( ADAPTIVE_FETCH **fetch );


// The key frames of the video carry the codec extradata of their quality (AV_PKT_DATA_NEW_EXTRADATA) and its size, as
// this entry of the packet's AV_PKT_DATA_STRINGS_METADATA ("1280x720"), so that the decoder can be set up again when
// the quality changes.
#define ADAPTIVE_VIDEO_SIZE "adaptive_video_size"

#endif

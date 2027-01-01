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

#ifndef HLS_PLAYLIST_H
#define HLS_PLAYLIST_H

#include <stddef.h>
#include <stdint.h>

//	HLS playlist parsing (RFC 8216), only what the segment fetcher needs.
//	Nothing here does any I/O.

typedef struct {
	char    *url;               // absolute
	int64_t  offset;            // byte range, -1 when the whole file
	int64_t  length;
	uint8_t *data;              // when not NULL the file is this, size bytes, and url is not used
	size_t   size;
} HLS_FILE;

// A part of a segment (low latency HLS): the segment is the parts one after the other
typedef struct {
	HLS_FILE file;
	int      duration_ms;
	int      independent;       // starts with a key frame
} HLS_PART;

typedef struct {
	HLS_FILE file;
	int64_t  seq;               // media sequence number
	int      first_part;        // its parts are HLS_MEDIA.parts[first_part .. first_part + nb_parts - 1]
	int      nb_parts;
	int      duration_ms;
	int64_t  time_ms;           // start on the timeline of the stream
	int      map;               // index in HLS_MEDIA.maps, -1 when none
	int      discontinuity;     // the segment follows a discontinuity
	int64_t  ts_shift;          // to add to the timestamps in the segment (tfdt of fragmented MP4), in the time scale of
	                            // the media. DASH: the segments of a later period. 0 for the others
} HLS_SEGMENT;

typedef struct {
	int          target_ms;
	int64_t      first_seq;     // media sequence of segments[0]
	int          ended;         // EXT-X-ENDLIST, or a VOD playlist type
	int          nb_segments;
	HLS_SEGMENT *segments;
	int          nb_maps;
	HLS_FILE    *maps;          // initialization sections
	int          encrypted;     // EXT-X-KEY with a method other than NONE
	int          discontinuities;
	int64_t      total_ms;

	// low latency: the parts of the segments listed and of the one that is still being made
	int          nb_parts;
	HLS_PART    *parts;
	int          open_first_part;  // parts of the segment after the last one listed (media sequence open_seq)
	int          open_nb_parts;
	int64_t      open_seq;
	HLS_FILE     preload;          // PRELOAD-HINT of type PART, file.url NULL when none
	int          can_block_reload; // CAN-BLOCK-RELOAD=YES
	int          part_target_ms;   // PART-TARGET, 0 when the playlist has no parts
	int          part_hold_back_ms;// PART-HOLD-BACK, 0 when absent
	int          skipped;          // segments that a delta update (EXT-X-SKIP) leaves out: the first one listed is that far on
	int          can_skip_until_ms;// CAN-SKIP-UNTIL, 0 when the server has no delta updates

	// live streams of other manifests whose last segment may still be made: it is downloaded while it is
	// produced (low latency DASH)
	int          progressive;
	int          latency_ms;       // how far behind the live edge to play, 0 when the manifest does not say
	int64_t      live_edge_ms;     // the live edge, on the timeline of the segments
	int          first_chunk_ms;   // how much of a segment is there when it can first be asked for
} HLS_MEDIA;

typedef struct {
	char    *url;               // absolute
	int64_t  bandwidth;         // BANDWIDTH
	int64_t  average;           // AVERAGE-BANDWIDTH, 0 when absent
	int      width, height;     // RESOLUTION, 0 when absent
	char    *codecs;            // may be NULL
	char    *audio;             // AUDIO group id, may be NULL
	char    *subtitles;         // SUBTITLES group id, may be NULL
} HLS_VARIANT;

// An alternative audio or subtitle track (EXT-X-MEDIA) that has a playlist of its own
typedef struct {
	char    *group;             // GROUP-ID
	char    *name;
	char    *language;          // may be NULL
	char    *url;               // absolute
	int      is_default;
	int      forced;            // only the parts of the audio in another language
} HLS_RENDITION;

typedef struct {
	int          nb_variants;
	HLS_VARIANT *variants;
	int          separate_audio;     // an audio rendition has its own playlist
	int          subtitle_renditions;
	int            nb_audio;
	HLS_RENDITION *audio;            // in the order of the playlist
	int            nb_subtitles;
	HLS_RENDITION *subtitles;
} HLS_MASTER;

// A quality the segment fetcher can play, as the app is told of it
typedef struct {
	int     width, height;      // 0 when the playlist does not tell
	int64_t bandwidth;          // BANDWIDTH, what ADAPTIVE_FETCH_PARAMS.fixed_bandwidth is compared with
	int     codec;              // 1 H.264, 2 HEVC, 0 unknown
} HLS_QUALITY;

// 1 H.264 (avc1, avc3), 2 HEVC (hvc1, hev1), 0 when the list tells nothing, -1 for what the fetcher does not play
int hls_codec_family( const char *codecs );

// The playable variants of a master, the best first (height, then bandwidth), those the fetcher takes as one
// quality (the same bandwidth) once. Returns how many were put in out.
int hls_master_qualities( const HLS_MASTER *master, HLS_QUALITY *out, int max );

// Returns 0 when the text is a master playlist, 1 when it is a media playlist, <0 on error.
int  hls_playlist_kind( const char *text );

// Resolves ref against the URL of the playlist that contains it. Returns a malloc()ed string.
char *hls_resolve_url( const char *base, const char *ref );

HLS_MASTER *hls_parse_master( const char *text, const char *base );
HLS_MEDIA  *hls_parse_media( const char *text, const char *base );
void        hls_master_free( HLS_MASTER *master );
void        hls_media_free( HLS_MEDIA *media );

#endif

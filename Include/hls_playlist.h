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

typedef struct {
	HLS_FILE file;
	int64_t  seq;               // media sequence number
	int      duration_ms;
	int64_t  time_ms;           // start on the timeline of the stream
	int      map;               // index in HLS_MEDIA.maps, -1 when none
	int      discontinuity;     // the segment follows a discontinuity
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

typedef struct {
	int          nb_variants;
	HLS_VARIANT *variants;
	int          separate_audio;     // an audio rendition has its own playlist
	int          subtitle_renditions;
} HLS_MASTER;

// Returns 0 when the text is a master playlist, 1 when it is a media playlist, <0 on error.
int  hls_playlist_kind( const char *text );

// Resolves ref against the URL of the playlist that contains it. Returns a malloc()ed string.
char *hls_resolve_url( const char *base, const char *ref );

HLS_MASTER *hls_parse_master( const char *text, const char *base );
HLS_MEDIA  *hls_parse_media( const char *text, const char *base );
void        hls_master_free( HLS_MASTER *master );
void        hls_media_free( HLS_MEDIA *media );

#endif

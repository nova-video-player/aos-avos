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

#ifndef SUB_TRACKS_H
#define SUB_TRACKS_H

#include <stdint.h>
#include <libavutil/dict.h>

//	The subtitles a manifest lists (HLS EXT-X-MEDIA TYPE=SUBTITLES, DASH text sets that are one
//	file) as tracks of cues. They are read here (WebVTT, also in segments) and given to the player as
//	subtitle streams, which the subtitle pipeline renders like those inside a file.

typedef struct SUB_TRACK SUB_TRACK;

typedef struct {
	char *url;
	char *language;    // may be NULL
	char *title;       // may be NULL
} SUB_SOURCE;

typedef struct {
	int64_t start_ms;
	int     dur_ms;
	int     absolute;  // start_ms is on the timeline of the stream, else from its start
	char   *text;      // owned by the track
} SUB_CUE;

// Opens a subtitle file or the playlist of its segments. The segments of a playlist are read in the
// background. NULL when it cannot be used (not WebVTT, or a live playlist).
SUB_TRACK *sub_track_open( const SUB_SOURCE *source, const AVDictionary *http, int (*interrupt)( void * ), void *opaque );

const char *sub_track_language( const SUB_TRACK *t );
const char *sub_track_title( const SUB_TRACK *t );

// The first cue after the one that started at *start_ms, of which *done were given already (cues
// can start together). Copies it to cue and returns 1, 0 when there is none yet.
int sub_track_next( SUB_TRACK *t, int64_t start_ms, int done, SUB_CUE *cue );

// Stops the reading and frees the track.
void sub_track_close( SUB_TRACK **t );

// Cues of a WebVTT text, for the tests: shift_ms is added to the times (see X-TIMESTAMP-MAP).
int sub_vtt_cue_count( const char *text );

#endif

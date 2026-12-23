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

#ifndef MANIFEST_SUBTITLES_H
#define MANIFEST_SUBTITLES_H

#include <stdint.h>
#include <libavutil/dict.h>

//	The subtitles a manifest lists (HLS EXT-X-MEDIA TYPE=SUBTITLES, DASH text sets that are one file).
//	The stream gives them to the external subtitle pipeline (stream_sub_ext.c) as files next to the
//	video: it detects them, makes the tracks, parses and feeds them like any subtitle file.

typedef struct {
	char *url;
	char *language;    // may be NULL
	char *title;       // may be NULL
	// the segments of a set that is not a file or a playlist (DASH): the initialization section, may be NULL,
	// and the segments, MP4 with wvtt or stpp samples or TTML
	char  *init;
	char **segments;
	int    nb_segments;
	// Smooth Streaming: the segments are MP4 fragments without an initialization section, each with TTML
	// documents as samples. The time scale of their times, 0 otherwise.
	uint32_t timescale;
} SUB_SOURCE;

// Reads a subtitle track (a WebVTT or TTML file, the segments of an on demand playlist or the segments of
// a DASH text set, which are read by a few threads) and writes it as one WebVTT file at path, with times from the start of the media like
// a subtitle file next to a video. The text of the cues has the styling and the place on the screen as
// ASS override blocks ({\b1}, {\c&HBBGGRR&}, {\an8}), see sub_text.h. media_start_ms is where the media starts on the timeline of the
// stream: an HLS segment can say with X-TIMESTAMP-MAP which time of the stream its cues are at.
// Returns 0, or -1 when there is nothing to write (not WebVTT, a live playlist, a failed download).
int sub_source_write( const SUB_SOURCE *source, const AVDictionary *http, int (*interrupt)( void * ), void *opaque,
		int64_t media_start_ms, const char *path );

#endif

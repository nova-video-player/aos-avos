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

#ifndef _STREAM_SUBTITLE_H
#define _STREAM_SUBTITLE_H

#include "stream.h"

// A DVD bitmap keeps its authoring plane when the video is resized to square pixels.
// Only infer the original DVD shape when the source still looks like 4:3 or 16:9.
// A cinema crop can have come from either master. Keep the stream SAR in that case,
// and for anamorphic encodes such as a 718x576 PAL transfer with 16:15 pixels.
static inline void stream_set_vobsub_aspect(VIDEO_FRAME *frame, const VIDEO_PROPERTIES *video,
                                           int plane_w, int plane_h)
{
	frame->aspect_n = frame->aspect_d = 1;
	if (!video) return;
	if (video->aspect_n > 0 && video->aspect_d > 0) {
		frame->aspect_n = video->aspect_n;
		frame->aspect_d = video->aspect_d;
	}
	if (frame->aspect_n != frame->aspect_d || video->width <= 0 || video->height <= 0 ||
	    plane_w <= 0 || plane_h <= 0 || (plane_w == video->width && plane_h == video->height))
		return;

	// Allow rounding to whole pixels, e.g. 854x480 for a 16:9 re-encode.
	double dar = (double)video->width / video->height;
	if (dar >= 4.0/3 * .99 && dar <= 4.0/3 * 1.01) {
		frame->aspect_n = 4 * plane_h;
		frame->aspect_d = 3 * plane_w;
	} else if (dar >= 16.0/9 * .99 && dar <= 16.0/9 * 1.01) {
		frame->aspect_n = 16 * plane_h;
		frame->aspect_d = 9 * plane_w;
	}
}

int  stream_sub_ext_check( STREAM *s );
// Preferred periodic re-check: one incremental scan, picks the cheapest outcome itself. Returns 0=no change, >0=tracks appended live, -1=full rebuild ran.
int  stream_sub_ext_update( STREAM *s );
// Stamps the engine track-generation token sub_engine_open_track() just
// returned (its `out_generation` out-param -- see sub_engine.h) onto the
// currently-selected external track, synchronously, on the calling
// (selecting) thread -- called right after that open_track() and BEFORE
// stream_sub_ext_feed_engine() can enqueue that track's streaming feed job
// onto the background parse-worker pool. Closes a race where the worker
// would otherwise discover the generation itself later, possibly after a
// subsequent track switch already moved the engine on. No-op if there's no
// live SUB_PRIV or the current track index isn't a valid, converted one.
void stream_sub_ext_set_track_generation( STREAM *s, uint64_t token );
// Syncs with stream_subtitle.c's discovery worker before stream_sub_ext_close() tears down subtitle_priv.
void stream_sub_ext_wait_for_discovery( STREAM *s );
void stream_sub_ext_close( STREAM *s );

// Removes the subtitle files written for the manifest of an adaptive stream, when the stream goes.
void stream_sub_ext_manifest_cleanup( STREAM *s );
int  stream_sub_ext_feed_engine(STREAM *s);
// Use instead of stream_sub_ext_feed_engine() when re-feeding on subtitle_ext_needs_refeed (seek flush or an interrupted streaming feed); safe for all formats.
int  stream_sub_ext_force_streaming_refeed(STREAM *s);
int  stream_sub_ext_get_gfx_data( STREAM *s, VIDEO_FRAME **pframe, int time );
void stream_sub_ext_gfx_delivered(STREAM *s);
// External bitmap (PGS/VobSub) delivered-cue memo: _delivered() commits the cue returned by the last get_gfx_data() hit as consumed; _reset() forgets it (seek, track open).
void stream_sub_ext_gfx_reset(STREAM *s);
int  stream_sub_ext_get_engine_fmt( STREAM *s );

//int stream_get_num_subtitle( STREAM *s );
//SUB_PROPERTIES *stream_get_subtitle_props( STREAM *s, int num );

#define SUBTITLE_CHUNK 65536

#endif

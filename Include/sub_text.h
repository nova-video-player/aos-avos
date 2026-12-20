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

#ifndef SUB_TEXT_H
#define SUB_TEXT_H

#include <stddef.h>
#include <stdint.h>

//	The text formats of the subtitles of a manifest (TTML, MP4 text samples) as cues of the WebVTT subtitle file that
//	is written for the external subtitle pipeline, and the one translation of WebVTT cue text to what the shared subtitle
//	text layer (srt_text_to_ass) takes, used by the WebVTT parser (subtitle_vtt.c): lines separated by '\n' and the
//	styling and the place on the screen as ASS override blocks ({\b1}, {\i1}, {\u1}, {\c&HBBGGRR&}, {\an8}).
//	Nothing here does I/O. A '{' or '}' in a text that does not start an override block is replaced by its full
//	width form, so it is never taken for one.

// A cue. The text is WebVTT cue text (tags and entities of WebVTT) and settings the settings of its timing line (may be
// NULL), or, when it comes from TTML, text with ASS override blocks for the style and the place, escaped like WebVTT.
typedef void (*SUB_CUE_FN)( void *ctx, int64_t start_ms, int64_t end_ms, const char *text, const char *settings );

// The text of a WebVTT cue (its payload and the settings of its timing line, may be NULL) with ASS override
// blocks in place of the tags and the settings, entities decoded; override blocks already in the payload stay. malloc'ed
char *sub_vtt_cue_to_ass( const char *payload, const char *settings );

// A TTML / IMSC document, times from the start of its timeline. Returns the number of cues, -1 when
// the text is no TTML.
int sub_ttml_parse( const char *xml, SUB_CUE_FN fn, void *ctx );

// A fragmented MP4 with WebVTT (wvtt) or TTML (stpp) samples. The sample description and the time scale
// come from init (a file with a moov), or from seg when init is NULL. Times are on the timeline of the track.
// Returns the number of cues, -1 when it is no such file.
int sub_mp4_text_parse( const uint8_t *init, size_t init_size, const uint8_t *seg, size_t seg_size,
		SUB_CUE_FN fn, void *ctx );

// Whether the bytes are an MP4 (the first box is ftyp, styp, moof, moov, sidx or emsg)
int sub_is_mp4( const uint8_t *data, size_t size );

#endif

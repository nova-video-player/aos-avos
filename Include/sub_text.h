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

//	The one translation of WebVTT cue text to what the shared subtitle text layer (srt_text_to_ass) takes, used by the WebVTT
//	parser (subtitle_vtt.c) for every .vtt file, the ones written for a manifest included: lines separated by '\n' and the
//	styling and the place on the screen as ASS override blocks ({\b1}, {\i1}, {\u1}, {\c&HBBGGRR&}, {\an8}).
//	Nothing here does I/O. A '{' or '}' in a text that does not start an override block is replaced by its full
//	width form, so it is never taken for one.

// The text of a WebVTT cue (its payload and the settings of its timing line, may be NULL) with ASS override
// blocks in place of the tags and the settings, entities decoded; override blocks already in the payload stay. malloc'ed
char *sub_vtt_cue_to_ass( const char *payload, const char *settings );

// A CSS or TTML colour ("#RRGGBB", "#RRGGBBAA", "rgb(r,g,b)" or a name like yellow) as 0xBBGGRR, -1 when it is none
int sub_color_bgr( const char *s );

#endif

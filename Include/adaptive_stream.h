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


#ifndef ADAPTIVE_STREAM_H
#define ADAPTIVE_STREAM_H

#include "adaptive_fetch.h"

//	One adaptive stream for the parser: an HLS master playlist, a DASH or a Smooth Streaming
//	manifest. Video and audio kept in files of their own are fetched by two fetchers and read as
//	one stream. See adaptive_fetch.h for the semantics of the calls.

typedef struct ADAPTIVE_STREAM ADAPTIVE_STREAM;

ADAPTIVE_STREAM *adaptive_stream_open( const char *url, const ADAPTIVE_FETCH_PARAMS *params, const char **why_not );

// Opens the first demuxer in *fmt. When adaptive_stream_probed() is not 0 afterwards *fmt is a context
// that holds all the streams and is already probed, and must be closed with adaptive_stream_close_input().
int adaptive_stream_open_input( ADAPTIVE_STREAM *s, AVFormatContext **fmt, AVDictionary **options );
int adaptive_stream_probed( const ADAPTIVE_STREAM *s );
void adaptive_stream_close_input( ADAPTIVE_STREAM *s, AVFormatContext **fmt );

// The subtitle tracks the manifest lists (on demand streams only), and one of them written as a WebVTT
// file with times from the start of the media (see sub_source_write()). The tracks are valid until the
// stream is closed.
int         adaptive_stream_subtitles( const ADAPTIVE_STREAM *s, const char **languages, int max );
int         adaptive_stream_write_subtitle( ADAPTIVE_STREAM *s, int index, int64_t media_start_ms, const char *path );

// What the stream offers besides what it plays: the qualities, the best first (see adaptive_fetch_qualities()), and the
// audio in other languages that the app has to open the stream again for, with the number audio_track takes (counted from 1). The texts are valid until
// the stream is closed. Both return how many were put in the arrays.
int         adaptive_stream_qualities( const ADAPTIVE_STREAM *s, HLS_QUALITY *out, int max );
int         adaptive_stream_audio_choices( const ADAPTIVE_STREAM *s, const char **languages, const char **names, int *numbers, int max );

// The parser lists an audio stream for each choice that is encoded like the one played, and tells which it plays: from the
// next packets on they are those of that choice (position_us, on the time of the packets, is where the player is, -1 if unknown).
// adaptive_stream_audio_choices() leaves these out: numbers are the audio_track values of the others.
// Returns 1 when the audio was swapped (what was queued of the old one is out of date), 0 when there was nothing to do,
// -1 when it could not be swapped (the old audio goes on).
int         adaptive_stream_select_audio( ADAPTIVE_STREAM *s, int stream_index, int64_t position_us );

int     adaptive_stream_read( ADAPTIVE_STREAM *s, AVPacket *packet );
int     adaptive_stream_seek( ADAPTIVE_STREAM *s, int64_t ts_us );
int64_t adaptive_stream_duration_ms( const ADAPTIVE_STREAM *s );
int     adaptive_stream_is_live( const ADAPTIVE_STREAM *s );
int     adaptive_stream_switches( const ADAPTIVE_STREAM *s );
void    adaptive_stream_close( ADAPTIVE_STREAM **s );

#endif

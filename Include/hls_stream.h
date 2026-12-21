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


#ifndef HLS_STREAM_H
#define HLS_STREAM_H

#include "hls_fetch.h"

//	One adaptive stream for the parser: an HLS master playlist, a DASH or a Smooth Streaming
//	manifest. Video and audio kept in files of their own are fetched by two fetchers and read as
//	one stream. See hls_fetch.h for the semantics of the calls.

typedef struct HLS_STREAM HLS_STREAM;

HLS_STREAM *hls_stream_open( const char *url, const HLS_FETCH_PARAMS *params, const char **why_not );

// Opens the first demuxer in *fmt. When hls_stream_probed() is not 0 afterwards *fmt is a context
// that holds all the streams and is already probed, and must be closed with hls_stream_close_input().
int hls_stream_open_input( HLS_STREAM *s, AVFormatContext **fmt, AVDictionary **options );
int hls_stream_probed( const HLS_STREAM *s );
void hls_stream_close_input( HLS_STREAM *s, AVFormatContext **fmt );

// The subtitle tracks the manifest lists (on demand streams only), and one of them written as a WebVTT
// file with times from the start of the media (see sub_source_write()). The tracks are valid until the
// stream is closed.
int         hls_stream_subtitles( const HLS_STREAM *s, const char **languages, int max );
int         hls_stream_write_subtitle( HLS_STREAM *s, int index, int64_t media_start_ms, const char *path );

// What the stream offers besides what it plays: the qualities, the best first (see hls_fetch_qualities()), and the
// audio in other languages in the order HLS_FETCH_PARAMS.audio_track counts them from 1. The texts are valid until
// the stream is closed. Both return how many were put in the arrays.
int         hls_stream_qualities( const HLS_STREAM *s, HLS_QUALITY *out, int max );
int         hls_stream_audio_choices( const HLS_STREAM *s, const char **languages, const char **names, int max );

int     hls_stream_read( HLS_STREAM *s, AVPacket *packet );
int     hls_stream_seek( HLS_STREAM *s, int64_t ts_us );
int64_t hls_stream_duration_ms( const HLS_STREAM *s );
int     hls_stream_is_live( const HLS_STREAM *s );
int     hls_stream_switches( const HLS_STREAM *s );
void    hls_stream_close( HLS_STREAM **s );

#endif

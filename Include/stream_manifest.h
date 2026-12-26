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


#ifndef STREAM_MANIFEST_H
#define STREAM_MANIFEST_H

#include <libavformat/avformat.h>
#include "hls_playlist.h"
#include "manifest_subtitles.h"

//	Adaptive streams described by a manifest rather than HLS playlists (MPEG-DASH, Smooth
//	Streaming) are given to the segment fetcher as tracks of qualities. A manifest has at most one
//	video and one audio track, each being the HLS_MASTER / HLS_MEDIA the fetcher already plays.

// An audio track the manifest offers in another language: what the user can choose with audio_track
typedef struct {
	char *language;               // may be NULL
	char *name;                   // may be NULL
	int   compatible;             // encoded like the audio that is played (same codec, rate, channels; for HLS the same group):
	                              // the stream can switch to it while playing, without another manifest
} STREAM_AUDIO_CHOICE;

enum { MANIFEST_VIDEO = 0, MANIFEST_AUDIO = 1, MANIFEST_TRACKS = 2 };

typedef struct STREAM_MANIFEST STREAM_MANIFEST;

struct STREAM_MANIFEST {
	HLS_MASTER *tracks[MANIFEST_TRACKS];   // NULL when the stream has no such track
	int         live;
	int         sequence_aligned;   // the tracks of a live stream are numbered alike (HLS media sequence): the audio starts with the segment the video does
	char       *audio_language;   // of the audio track, may be NULL
	char       *audio_title;
	STREAM_AUDIO_CHOICE *audio_choices;   // all of them, in the order audio_track counts them
	int         nb_audio_choices;
	int         audio_active;     // which of them is played, counted from 1 like audio_track, 0 when there are none
	SUB_SOURCE *subs;             // subtitle files the manifest lists, nb_subs of them
	int         nb_subs;
	// The segments of a quality of a track, a new object. force: reload a live manifest
	HLS_MEDIA *(*load)( STREAM_MANIFEST *m, int track, int variant, int force );
	// Work needed on a downloaded segment, optional (see ADAPTIVE_FETCH_SOURCE)
	int       (*filter)( STREAM_MANIFEST *m, int track, int variant, const HLS_SEGMENT *segment, uint8_t **data, size_t *size );
	void      (*destroy)( STREAM_MANIFEST *m );
	void       *priv;
};

typedef struct {
	const AVDictionary *http;
	int               (*interrupt)( void *opaque );
	void               *opaque;
	int                 audio_track;     // the alternative audio the user chose, counted from 1 in the order of the manifest, 0 for the default
} STREAM_MANIFEST_IO;

// Which kind of manifest an address looks like: 1 DASH (.mpd), 2 Smooth Streaming (.ism/Manifest), 0 none
int stream_manifest_kind( const char *url );

// Parse the manifest at url. NULL when it cannot be played by the fetcher, *why_not then holds a
// constant string.
STREAM_MANIFEST *dash_open( const char *url, const STREAM_MANIFEST_IO *io, const char **why_not );
STREAM_MANIFEST *smooth_open( const char *url, const STREAM_MANIFEST_IO *io, const char **why_not );

// An HLS master playlist whose audio is kept in playlists of its own (EXT-X-MEDIA with a URI) as tracks of
// a manifest: the qualities of the master, and the audio of the track io->audio_track. NULL when
// the playlist is not such a master, or when it is not played this way (live streams: the video and
// the audio would have to be lined up).
STREAM_MANIFEST *hls_manifest_open( const char *url, const STREAM_MANIFEST_IO *io, const char **why_not );

// The subtitle tracks (EXT-X-MEDIA TYPE=SUBTITLES, not forced ones) of the master playlist at url, in the
// order of the playlist. Returns how many, *out to free with sub_sources_free(). 0 for a media playlist.
int hls_subtitle_sources( const char *url, const STREAM_MANIFEST_IO *io, SUB_SOURCE **out );
void sub_sources_free( SUB_SOURCE *subs, int nb );

void stream_manifest_free( STREAM_MANIFEST *m );

#endif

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


#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "adaptive_fetch.h"
#include "stream_manifest.h"

// The path of the address ends where the query or the fragment starts.
static int path_ends_with( const char *url, const char *suffix )
{
	size_t n = strcspn( url, "?#" ), len = strlen( suffix );
	return n >= len && !strncasecmp( url + n - len, suffix, len );
}

int stream_manifest_kind( const char *url )
{
	if( !url )
		return 0;
	if( path_ends_with( url, ".mpd" ) )
		return 1;
	if( path_ends_with( url, ".ism/manifest" ) || path_ends_with( url, ".isml/manifest" ) ||
			path_ends_with( url, ".ism/Manifest" ) )
		return 2;
	return 0;
}

void stream_manifest_free( STREAM_MANIFEST *m )
{
	int i;

	if( !m )
		return;
	if( m->destroy )
		m->destroy( m );
	for( i = 0; i < MANIFEST_TRACKS; i++ )
		hls_master_free( m->tracks[i] );
	sub_sources_free( m->subs, m->nb_subs );
	free( m->audio_language );
	free( m->audio_title );
	for( i = 0; i < m->nb_audio_choices; i++ ) {
		free( m->audio_choices[i].language );
		free( m->audio_choices[i].name );
	}
	free( m->audio_choices );
	free( m );
}

void sub_sources_free( SUB_SOURCE *subs, int nb )
{
	int i, j;

	for( i = 0; i < nb; i++ ) {
		free( subs[i].url );
		free( subs[i].language );
		free( subs[i].title );
		free( subs[i].init );
		for( j = 0; j < subs[i].nb_segments; j++ )
			free( subs[i].segments[j] );
		free( subs[i].segments );
	}
	free( subs );
}

// ---------------------------------------------------------------- HLS
//
//	An HLS master playlist whose audio is kept in playlists of its own, played like the tracks of a DASH manifest: the
//	qualities of the master as the video track, the audio of the chosen language as the audio track. Its subtitle
//	renditions are listed for the external subtitle files.

#define MAX_PLAYLIST_BYTES  (4 * 1024 * 1024)

typedef struct {
	STREAM_MANIFEST_IO io;
	char *url;                      // of the master
} Hls;

// The alternative audio of a master: the renditions that differ in name or language, in order
static int audio_list( const HLS_MASTER *m, int *index, int max )
{
	int i, j, n = 0;

	for( i = 0; i < m->nb_audio && n < max; i++ ) {
		const HLS_RENDITION *a = &m->audio[i];
		for( j = 0; j < n; j++ ) {
			const HLS_RENDITION *b = &m->audio[index[j]];
			if( !strcmp( a->name ? a->name : "", b->name ? b->name : "" ) &&
					!strcmp( a->language ? a->language : "", b->language ? b->language : "" ) )
				break;
		}
		if( j == n )
			index[n++] = i;
	}
	return n;
}

static HLS_MEDIA *hls_load( STREAM_MANIFEST *sm, int track, int variant, int force )
{
	Hls *h = sm->priv;
	const HLS_MASTER *master = sm->tracks[track];
	char *final_url = NULL;
	size_t size;
	uint8_t *text;
	HLS_MEDIA *media;

	(void)force;
	if( !master || variant < 0 || variant >= master->nb_variants )
		return NULL;
	text = hls_http_get( h->io.http, h->io.interrupt, h->io.opaque, master->variants[variant].url, -1, -1,
		MAX_PLAYLIST_BYTES, &size, &final_url );
	if( !text )
		return NULL;
	media = hls_parse_media( (char *)text, final_url ? final_url : master->variants[variant].url );
	av_free( text );
	free( final_url );
	return media;
}

static void hls_destroy( STREAM_MANIFEST *sm )
{
	Hls *h = sm->priv;

	if( h ) {
		free( h->url );
		free( h );
	}
}

static HLS_VARIANT variant_copy( const HLS_VARIANT *v )
{
	HLS_VARIANT c = *v;

	c.url = v->url ? strdup( v->url ) : NULL;
	c.codecs = v->codecs ? strdup( v->codecs ) : NULL;
	c.audio = v->audio ? strdup( v->audio ) : NULL;
	c.subtitles = v->subtitles ? strdup( v->subtitles ) : NULL;
	return c;
}

STREAM_MANIFEST *hls_manifest_open( const char *url, const STREAM_MANIFEST_IO *io, const char **why_not )
{
	const char *why = "not a master playlist with separate audio";
	STREAM_MANIFEST *sm = NULL;
	HLS_MASTER *master = NULL, *video = NULL, *audio = NULL;
	char *final_url = NULL;
	uint8_t *text;
	size_t size;
	int list[64] = { 0 }, n, chosen, i;
	const HLS_RENDITION *r;
	HLS_MEDIA *probe;
	Hls *h;

	text = hls_http_get( io->http, io->interrupt, io->opaque, url, -1, -1, MAX_PLAYLIST_BYTES, &size, &final_url );
	if( !text )
		goto fail;
	if( hls_playlist_kind( (char *)text ) != 0 )
		goto fail;
	master = hls_parse_master( (char *)text, final_url ? final_url : url );
	if( !master || !master->nb_audio || !master->nb_variants )
		goto fail;
	n = audio_list( master, list, 64 );
	if( n <= 0 )
		goto fail;
	chosen = io->audio_track > 0 && io->audio_track <= n ? io->audio_track - 1 : -1;
	if( chosen < 0 ) {
		chosen = 0;
		for( i = 0; i < n; i++ ) {
			if( master->audio[list[i]].is_default ) {
				chosen = i;
				break;
			}
		}
	}
	r = &master->audio[list[chosen]];

	// the qualities that go with the group of the audio
	video = calloc( 1, sizeof(*video) );
	audio = calloc( 1, sizeof(*audio) );
	if( !video || !audio )
		goto fail;
	video->variants = calloc( master->nb_variants, sizeof(*video->variants) );
	audio->variants = calloc( 1, sizeof(*audio->variants) );
	if( !video->variants || !audio->variants )
		goto fail;
	for( i = 0; i < master->nb_variants; i++ ) {
		const HLS_VARIANT *v = &master->variants[i];
		if( !v->audio || !r->group || !strcmp( v->audio, r->group ) )
			video->variants[video->nb_variants++] = variant_copy( v );
	}
	if( !video->nb_variants ) {
		why = "no quality for the audio";
		goto fail;
	}
	audio->variants[0].url = strdup( r->url );
	audio->variants[0].bandwidth = 128000;
	audio->nb_variants = 1;

	sm = calloc( 1, sizeof(*sm) );
	h = calloc( 1, sizeof(*h) );
	if( !sm || !h ) {
		free( h );
		goto fail;
	}
	h->io = *io;
	h->url = strdup( url );
	sm->priv = h;
	sm->load = hls_load;
	sm->destroy = hls_destroy;
	sm->tracks[MANIFEST_VIDEO] = video;
	sm->tracks[MANIFEST_AUDIO] = audio;
	video = audio = NULL;
	sm->audio_language = r->language ? strdup( r->language ) : NULL;
	sm->audio_title = r->name ? strdup( r->name ) : NULL;
	sm->audio_choices = calloc( n, sizeof(*sm->audio_choices) );
	if( sm->audio_choices ) {
		for( i = 0; i < n; i++ ) {
			const HLS_RENDITION *c = &master->audio[list[i]];

			sm->audio_choices[i].language = c->language ? strdup( c->language ) : NULL;
			sm->audio_choices[i].name = c->name ? strdup( c->name ) : NULL;
			// the renditions of one group are encoded alike, and go with the same qualities
			sm->audio_choices[i].compatible = !strcmp( c->group ? c->group : "", r->group ? r->group : "" );
		}
		sm->nb_audio_choices = n;
		sm->audio_active = chosen + 1;
	}
	// The media sequence numbers of the playlists of one stream are the same on the usual origins: the
	// audio then starts with the segment the video does (the fetcher checks that it is as long)
	probe = hls_load( sm, MANIFEST_VIDEO, 0, 0 );
	if( !probe ) {
		why = "error";
		stream_manifest_free( sm );
		sm = NULL;
		goto fail;
	}
	sm->live = !probe->ended;
	sm->sequence_aligned = 1;
	hls_media_free( probe );
	hls_master_free( master );
	av_free( text );
	free( final_url );
	return sm;
fail:
	hls_master_free( master );
	hls_master_free( video );
	hls_master_free( audio );
	av_free( text );
	free( final_url );
	if( why_not )
		*why_not = why;
	return sm;
}

int hls_subtitle_sources( const char *url, const STREAM_MANIFEST_IO *io, SUB_SOURCE **out )
{
	char *final_url = NULL;
	uint8_t *text;
	size_t size;
	HLS_MASTER *master;
	SUB_SOURCE *subs = NULL;
	int i, n = 0;

	*out = NULL;
	text = hls_http_get( io->http, io->interrupt, io->opaque, url, -1, -1, MAX_PLAYLIST_BYTES, &size, &final_url );
	if( !text )
		return 0;
	if( hls_playlist_kind( (char *)text ) != 0 ) {
		av_free( text );
		free( final_url );
		return 0;
	}
	master = hls_parse_master( (char *)text, final_url ? final_url : url );
	av_free( text );
	free( final_url );
	if( !master )
		return 0;
	if( master->nb_subtitles )
		subs = calloc( master->nb_subtitles, sizeof(*subs) );
	for( i = 0; subs && i < master->nb_subtitles; i++ ) {
		const HLS_RENDITION *r = &master->subtitles[i];

		if( r->forced || !r->url )
			continue;
		subs[n].url = strdup( r->url );
		subs[n].language = r->language ? strdup( r->language ) : NULL;
		subs[n].title = r->name ? strdup( r->name ) : NULL;
		n++;
	}
	hls_master_free( master );
	if( !n ) {
		free( subs );
		return 0;
	}
	*out = subs;
	return n;
}

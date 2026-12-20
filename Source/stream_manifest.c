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

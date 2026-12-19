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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavutil/mem.h>

#include "hls_fetch.h"
#include "hls_playlist.h"
#include "sub_tracks.h"

#define MAX_FILE_BYTES   (8 * 1024 * 1024)
#define MAX_SEGMENTS     4000
#define MAX_CUES         200000
#define WORKERS          4

typedef struct {
	int64_t start_ms;
	int     dur_ms;
	int     absolute;  // start_ms is on the timeline of the stream, else from its start
	char   *text;
} SUB_CUE;

typedef struct SUB_TRACK SUB_TRACK;

struct SUB_TRACK {
	const AVDictionary *http;
	int           (*interrupt)( void * );
	void           *opaque;
	volatile int    stop;     // never set here: the owner's interrupt callback ends a download

	pthread_mutex_t mutex;
	SUB_CUE        *cues;
	int             nb, cap;

	char          **segments;     // addresses, read by the workers
	int             nb_segments, next_segment;
};

static int track_interrupt( void *o )
{
	SUB_TRACK *t = o;

	return t->stop || (t->interrupt && t->interrupt( t->opaque ));
}

// "00:01:02.345", "01:02.345" or with a comma. Returns the end of the time, NULL when it is none.
static const char *vtt_time( const char *p, int64_t *ms )
{
	int a, b, c = 0, n = 0;
	int ms_part;
	int len = 0;

	while( *p == ' ' || *p == '\t' )
		p++;
	if( sscanf( p, "%d:%d:%d%n", &a, &b, &c, &n ) == 3 && (p[n] == '.' || p[n] == ',') ) {
		// hours present
	} else if( sscanf( p, "%d:%d%n", &a, &b, &n ) == 2 && (p[n] == '.' || p[n] == ',') ) {
		c = b;
		b = a;
		a = 0;
	} else
		return NULL;
	p += n + 1;
	ms_part = 0;
	for( len = 0; len < 3; len++ ) {
		ms_part *= 10;
		if( isdigit( (unsigned char)*p ) )
			ms_part += *p++ - '0';
	}
	while( isdigit( (unsigned char)*p ) )
		p++;
	*ms = ((int64_t)a * 3600 + (int64_t)b * 60 + c) * 1000 + ms_part;
	return p;
}

static void add_cue( SUB_TRACK *t, int64_t start, int dur, int absolute, const char *text )
{
	int i;
	char *copy;

	copy = strdup( text );
	if( !copy )
		return;
	pthread_mutex_lock( &t->mutex );
	if( t->nb >= MAX_CUES ) {
		pthread_mutex_unlock( &t->mutex );
		free( copy );
		return;
	}
	if( t->nb == t->cap ) {
		int cap = t->cap ? t->cap * 2 : 256;
		SUB_CUE *n = realloc( t->cues, cap * sizeof(*n) );
		if( !n ) {
			pthread_mutex_unlock( &t->mutex );
			free( copy );
			return;
		}
		t->cues = n;
		t->cap = cap;
	}
	// sorted by start; workers can deliver their segments in any order
	for( i = t->nb; i > 0 && t->cues[i - 1].start_ms > start; i-- )
		;
	{
		int j;
		// a cue shown across two segments is in both
		for( j = i - 1; j >= 0 && t->cues[j].start_ms == start; j-- ) {
			if( !strcmp( t->cues[j].text, copy ) ) {
				pthread_mutex_unlock( &t->mutex );
				free( copy );
				return;
			}
		}
	}
	memmove( &t->cues[i + 1], &t->cues[i], (t->nb - i) * sizeof(*t->cues) );
	t->cues[i].start_ms = start;
	t->cues[i].dur_ms = dur;
	t->cues[i].absolute = absolute;
	t->cues[i].text = copy;
	t->nb++;
	pthread_mutex_unlock( &t->mutex );
}

// Reads the cues of a WebVTT text. Returns the number of cues found, -1 when the text is not WebVTT.
static int vtt_parse( SUB_TRACK *t, const char *text, int first_only_count )
{
	const char *p = text, *end;
	int64_t shift = 0;
	int absolute = 0, count = 0;
	size_t cap = 0, len;
	char *payload = NULL;

	(void)first_only_count;
	if( !strncmp( p, "\xEF\xBB\xBF", 3 ) )
		p += 3;
	if( strncmp( p, "WEBVTT", 6 ) )
		return -1;
	// the header ends at the first empty line; X-TIMESTAMP-MAP says which time of the stream a time of the cues is
	{
		const char *h = p, *map = NULL;
		while( *h ) {
			const char *e = strchr( h, '\n' );
			const char *line_end = e ? e : h + strlen( h );
			size_t l = line_end - h;
			if( l && h[l - 1] == '\r' )
				l--;
			if( l == 0 )
				break;
			if( l > 16 && !strncmp( h, "X-TIMESTAMP-MAP=", 16 ) )
				map = h;
			if( !e ) {
				h = line_end;
				break;
			}
			h = e + 1;
		}
		if( map ) {
			const char *mp = strstr( map, "MPEGTS:" ), *lp = strstr( map, "LOCAL:" );
			const char *line_end = strchr( map, '\n' );
			if( mp && lp && (!line_end || (mp < line_end && lp < line_end)) ) {
				int64_t local = 0;
				long long mpegts = atoll( mp + 7 );
				if( vtt_time( lp + 6, &local ) ) {
					shift = mpegts / 90 - local;
					absolute = 1;
				}
			}
		}
		p = h;
	}
	while( *p ) {
		const char *line = p, *timing = NULL;
		int64_t start = 0, stop = 0;

		// blocks are separated by empty lines
		while( *p == '\n' || *p == '\r' )
			p++;
		line = p;
		if( !*p )
			break;
		if( !strncmp( line, "NOTE", 4 ) || !strncmp( line, "STYLE", 5 ) || !strncmp( line, "REGION", 6 ) ) {
			// skip to the empty line
			for( ;; ) {
				const char *e = strchr( p, '\n' );
				if( !e ) { p += strlen( p ); break; }
				p = e + 1;
				if( *p == '\n' || (*p == '\r' && p[1] == '\n') )
					break;
			}
			continue;
		}
		// an identifier line, then the timing line
		for( ;; ) {
			const char *e = strchr( p, '\n' );
			end = e ? e : p + strlen( p );
			if( memchr( p, '>', end - p ) && strstr( p, "-->" ) && strstr( p, "-->" ) < end ) {
				timing = p;
				break;
			}
			if( !e )
				break;
			p = e + 1;
			if( *p == '\n' || *p == '\r' )
				break; // not a cue
		}
		if( !timing ) {
			// something that is no cue: skip the block
			while( *p && !(*p == '\n' && (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n'))) )
				p++;
			continue;
		}
		{
			const char *q = vtt_time( timing, &start );
			if( !q || strncmp( q + strspn( q, " \t" ), "-->", 3 ) || !(q = vtt_time( q + strspn( q, " \t" ) + 3, &stop )) ) {
				p = end;
				continue;
			}
		}
		// the text goes on to the empty line
		p = end;
		if( *p == '\n' )
			p++;
		len = 0;
		for( ;; ) {
			const char *e = strchr( p, '\n' );
			const char *le = e ? e : p + strlen( p );
			size_t l = le - p;
			if( l && p[l - 1] == '\r' )
				l--;
			if( l == 0 )
				break;
			if( len + l + 2 > cap ) {
				char *n;
				cap = (len + l + 2) * 2;
				n = realloc( payload, cap );
				if( !n ) {
					free( payload );
					return count;
				}
				payload = n;
			}
			if( len )
				payload[len++] = '\n';
			memcpy( payload + len, p, l );
			len += l;
			if( !e ) { p = le; break; }
			p = e + 1;
		}
		if( len && stop > start ) {
			payload[len] = 0;
			add_cue( t, start + shift, (int)(stop - start), absolute, payload );
			count++;
		}
	}
	free( payload );
	return count;
}

static char *get_text( SUB_TRACK *t, const char *url, char **final_url )
{
	size_t size;
	return (char *)hls_http_get( t->http, track_interrupt, t, url, -1, -1, MAX_FILE_BYTES, &size, final_url );
}

static void *worker( void *arg )
{
	SUB_TRACK *t = arg;

	for( ;; ) {
		int i;
		char *text;

		pthread_mutex_lock( &t->mutex );
		i = t->next_segment < t->nb_segments ? t->next_segment++ : -1;
		pthread_mutex_unlock( &t->mutex );
		if( i < 0 || t->stop )
			break;
		text = get_text( t, t->segments[i], NULL );
		if( text ) {
			vtt_parse( t, text, 0 );
			av_free( text );
		}
	}
	return NULL;
}

static void track_free( SUB_TRACK *t )
{
	int i;

	for( i = 0; i < t->nb_segments; i++ )
		free( t->segments[i] );
	free( t->segments );
	for( i = 0; i < t->nb; i++ )
		free( t->cues[i].text );
	free( t->cues );
	pthread_mutex_destroy( &t->mutex );
	free( t );
}

static void put_time( FILE *f, int64_t ms )
{
	if( ms < 0 )
		ms = 0;
	fprintf( f, "%02d:%02d:%02d.%03d", (int)(ms / 3600000), (int)(ms / 60000 % 60), (int)(ms / 1000 % 60), (int)(ms % 1000) );
}

int sub_source_write( const SUB_SOURCE *source, const AVDictionary *http, int (*interrupt)( void * ), void *opaque,
		int64_t media_start_ms, const char *path )
{
	SUB_TRACK *t = calloc( 1, sizeof(*t) );
	char *text, *final_url = NULL;
	int i, ok = 0;
	FILE *f;

	if( !t )
		return -1;
	t->http = http;
	t->interrupt = interrupt;
	t->opaque = opaque;
	pthread_mutex_init( &t->mutex, NULL );
	text = get_text( t, source->url, &final_url );
	if( !text )
		goto done;
	if( !strncmp( text, "#EXTM3U", 7 ) ) {
		// the segments of an on demand playlist, read by a few threads
		const char *p = text;
		int n = 0;

		if( !strstr( text, "#EXT-X-ENDLIST" ) )
			goto done_text;
		while( *p ) {
			const char *e = strchr( p, '\n' );
			size_t l = e ? (size_t)(e - p) : strlen( p );

			if( l && p[l - 1] == '\r' )
				l--;
			if( l && *p != '#' && n < MAX_SEGMENTS ) {
				char **seg = realloc( t->segments, (n + 1) * sizeof(*seg) );
				char *line, *url;

				if( !seg )
					break;
				t->segments = seg;
				line = strndup( p, l );
				url = line ? hls_resolve_url( final_url ? final_url : source->url, line ) : NULL;
				free( line );
				if( !url )
					break;
				t->segments[n++] = url;
			}
			if( !e )
				break;
			p = e + 1;
		}
		t->nb_segments = n;
		if( n > 0 ) {
			pthread_t thread[WORKERS];
			int started = 0;

			for( i = 0; i < WORKERS && i < n; i++ ) {
				if( pthread_create( &thread[started], NULL, worker, t ) == 0 )
					started++;
			}
			for( i = 0; i < started; i++ )
				pthread_join( thread[i], NULL );
			ok = started > 0 && t->nb > 0;
		}
	} else {
		ok = vtt_parse( t, text, 0 ) > 0;
	}
done_text:
	av_free( text );
done:
	free( final_url );
	if( !ok || track_interrupt( t ) ) {
		track_free( t );
		return -1;
	}
	f = fopen( path, "wb" );
	if( !f ) {
		track_free( t );
		return -1;
	}
	// times from the start of the media, like those of a subtitle file next to a video
	fprintf( f, "WEBVTT\n\n" );
	for( i = 0; i < t->nb; i++ ) {
		const SUB_CUE *c = &t->cues[i];
		int64_t start = c->absolute ? c->start_ms - media_start_ms : c->start_ms;

		if( start + c->dur_ms <= 0 )
			continue;
		put_time( f, start );
		fputs( " --> ", f );
		put_time( f, start + c->dur_ms );
		fprintf( f, "\n%s\n\n", c->text );
	}
	ok = !ferror( f );
	ok = fclose( f ) == 0 && ok;
	track_free( t );
	return ok ? 0 : -1;
}

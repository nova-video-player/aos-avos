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
#include "sub_text.h"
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
	char   *settings;  // of the timing line, may be NULL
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
	int             xml_absolute; // the times of TTML are on the timeline of the stream
	uint8_t        *init;         // initialization section of MP4 segments
	size_t          init_size;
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

static void add_cue( SUB_TRACK *t, int64_t start, int dur, int absolute, const char *text, const char *settings )
{
	int i;
	char *copy, *set = NULL;

	copy = strdup( text );
	if( !copy )
		return;
	if( settings && *settings ) {
		// one line, nothing else on it than the settings
		char *e;

		set = strdup( settings + strspn( settings, " \t" ) );
		if( set ) {
			for( e = set; *e; e++ ) {
				if( *e == '\n' || *e == '\r' )
					*e = ' ';
			}
			while( e > set && (e[-1] == ' ' || e[-1] == '\t') )
				*--e = 0;
			if( !*set ) {
				free( set );
				set = NULL;
			}
		}
	}
	pthread_mutex_lock( &t->mutex );
	if( t->nb >= MAX_CUES ) {
		pthread_mutex_unlock( &t->mutex );
		free( copy );
		free( set );
		return;
	}
	if( t->nb == t->cap ) {
		int cap = t->cap ? t->cap * 2 : 256;
		SUB_CUE *n = realloc( t->cues, cap * sizeof(*n) );
		if( !n ) {
			pthread_mutex_unlock( &t->mutex );
			free( copy );
			free( set );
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
				free( set );
				return;
			}
		}
	}
	memmove( &t->cues[i + 1], &t->cues[i], (t->nb - i) * sizeof(*t->cues) );
	t->cues[i].start_ms = start;
	t->cues[i].dur_ms = dur;
	t->cues[i].absolute = absolute;
	t->cues[i].text = copy;
	t->cues[i].settings = set;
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
	char *payload = NULL, *settings = NULL;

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
			// what follows the second time on the line: the cue settings
			free( settings );
			settings = strndup( q, end - q );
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
					free( settings );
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
			add_cue( t, start + shift, (int)(stop - start), absolute, payload, settings );
			count++;
		}
	}
	free( payload );
	free( settings );
	return count;
}

static char *get_text( SUB_TRACK *t, const char *url, char **final_url, size_t *size )
{
	size_t n;
	char *text = (char *)hls_http_get( t->http, track_interrupt, t, url, -1, -1, MAX_FILE_BYTES, &n, final_url );

	if( size )
		*size = n;
	return text;
}

typedef struct {
	SUB_TRACK *t;
	int        absolute;
} CueSink;

static void cue_sink( void *ctx, int64_t start, int64_t end, const char *text, const char *settings )
{
	CueSink *k = ctx;

	if( end > start )
		add_cue( k->t, start, (int)(end - start), k->absolute, text, settings );
}

// WebVTT, TTML or an MP4 with text samples, as the bytes say
static void blob_parse( SUB_TRACK *t, const char *data, size_t size )
{
	const char *p = data;
	CueSink k = { t, 0 };

	if( sub_is_mp4( (const uint8_t *)data, size ) ) {
		k.absolute = 1;
		sub_mp4_text_parse( t->init, t->init_size, (const uint8_t *)data, size, cue_sink, &k );
		return;
	}
	if( !strncmp( p, "\xEF\xBB\xBF", 3 ) )
		p += 3;
	p += strspn( p, " \t\r\n" );
	if( !strncmp( p, "WEBVTT", 6 ) ) {
		vtt_parse( t, data, 0 );
	} else if( *p == '<' ) {
		k.absolute = t->xml_absolute;
		sub_ttml_parse( data, cue_sink, &k );
	}
}

static void *worker( void *arg )
{
	SUB_TRACK *t = arg;

	for( ;; ) {
		int i;
		size_t size;
		char *text;

		pthread_mutex_lock( &t->mutex );
		i = t->next_segment < t->nb_segments ? t->next_segment++ : -1;
		pthread_mutex_unlock( &t->mutex );
		if( i < 0 || t->stop )
			break;
		text = get_text( t, t->segments[i], NULL, &size );
		if( text ) {
			blob_parse( t, text, size );
			av_free( text );
		}
	}
	return NULL;
}

// Reads t->segments with a few threads. Returns whether any cue came.
static int run_workers( SUB_TRACK *t )
{
	pthread_t thread[WORKERS];
	int i, started = 0;

	for( i = 0; i < WORKERS && i < t->nb_segments; i++ ) {
		if( pthread_create( &thread[started], NULL, worker, t ) == 0 )
			started++;
	}
	for( i = 0; i < started; i++ )
		pthread_join( thread[i], NULL );
	return started > 0 && t->nb > 0;
}

static void track_free( SUB_TRACK *t )
{
	int i;

	for( i = 0; i < t->nb_segments; i++ )
		free( t->segments[i] );
	free( t->segments );
	av_free( t->init );
	for( i = 0; i < t->nb; i++ ) {
		free( t->cues[i].text );
		free( t->cues[i].settings );
	}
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

// The address in the EXT-X-MAP line of a playlist, resolved; NULL when there is none
static char *playlist_map( const char *text, const char *base )
{
	const char *m = strstr( text, "#EXT-X-MAP:" ), *u;
	const char *line_end;
	char *rel, *url;
	size_t l;

	if( !m )
		return NULL;
	line_end = strchr( m, '\n' );
	u = strstr( m, "URI=\"" );
	if( !u || (line_end && u > line_end) )
		return NULL;
	u += 5;
	l = strcspn( u, "\"\r\n" );
	rel = strndup( u, l );
	url = rel ? hls_resolve_url( base, rel ) : NULL;
	free( rel );
	return url;
}

int sub_source_write( const SUB_SOURCE *source, const AVDictionary *http, int (*interrupt)( void * ), void *opaque,
		int64_t media_start_ms, const char *path )
{
	SUB_TRACK *t = calloc( 1, sizeof(*t) );
	char *text = NULL, *final_url = NULL;
	size_t size = 0;
	int i, ok = 0;
	FILE *f;

	if( !t )
		return -1;
	t->http = http;
	t->interrupt = interrupt;
	t->opaque = opaque;
	pthread_mutex_init( &t->mutex, NULL );
	if( source->nb_segments > 0 ) {
		// the segments of a DASH text set, in MP4 or TTML
		t->segments = calloc( source->nb_segments, sizeof(*t->segments) );
		if( !t->segments )
			goto done;
		for( i = 0; i < source->nb_segments; i++ ) {
			t->segments[i] = strdup( source->segments[i] );
			if( !t->segments[i] )
				goto done;
			t->nb_segments = i + 1;
		}
		t->xml_absolute = 1;
		if( source->init )
			t->init = (uint8_t *)get_text( t, source->init, NULL, &t->init_size );
		ok = run_workers( t );
		goto done;
	}
	text = get_text( t, source->url, &final_url, &size );
	if( !text )
		goto done;
	if( !strncmp( text, "#EXTM3U", 7 ) ) {
		// the segments of an on demand playlist, read by a few threads
		const char *p = text;
		char *map;
		int n = 0;

		if( !strstr( text, "#EXT-X-ENDLIST" ) )
			goto done_text;
		map = playlist_map( text, final_url ? final_url : source->url );
		if( map ) {
			t->init = (uint8_t *)get_text( t, map, NULL, &t->init_size );
			free( map );
		}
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
		if( n > 0 )
			ok = run_workers( t );
	} else {
		blob_parse( t, text, size );
		ok = t->nb > 0;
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
		const char *p;
		int64_t start = c->absolute ? c->start_ms - media_start_ms : c->start_ms;

		if( start + c->dur_ms <= 0 )
			continue;
		put_time( f, start );
		fputs( " --> ", f );
		put_time( f, start + c->dur_ms );
		if( c->settings )
			fprintf( f, " %s", c->settings );
		fputc( '\n', f );
		// no empty line inside a cue, it would end it
		for( p = c->text; *p; p++ ) {
			if( *p == '\n' && (p[1] == '\n' || p == c->text || !p[1]) )
				continue;
			fputc( *p, f );
		}
		fputs( "\n\n", f );
	}
	ok = !ferror( f );
	ok = fclose( f ) == 0 && ok;
	track_free( t );
	return ok ? 0 : -1;
}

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

#include "hls_playlist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// ---------------------------------------------------------------- URLs

static char *dup_n( const char *s, size_t n )
{
	char *r = malloc( n + 1 );
	if( r ) {
		memcpy( r, s, n );
		r[n] = 0;
	}
	return r;
}

static char *dup_s( const char *s )
{
	return s ? dup_n( s, strlen( s ) ) : NULL;
}

// length of "scheme://authority" at the start of url, 0 when it has none
static size_t origin_len( const char *url )
{
	const char *p = url;
	if( !((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) )
		return 0;
	while( (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
			*p == '+' || *p == '-' || *p == '.' )
		p++;
	if( strncmp( p, "://", 3 ) )
		return 0;
	p += 3;
	while( *p && *p != '/' && *p != '?' && *p != '#' )
		p++;
	return p - url;
}

// Removes "." and ".." segments from a path that starts with a slash, in place.
static void normalize_path( char *path )
{
	char *out = path, *p = path;

	while( *p ) {
		char *seg = p + 1, *e = seg;
		size_t n;
		while( *e && *e != '/' )
			e++;
		n = e - seg;
		if( n == 1 && seg[0] == '.' ) {
			if( !*e )
				*out++ = '/';
		} else if( n == 2 && seg[0] == '.' && seg[1] == '.' ) {
			if( out > path ) {
				out--;
				while( out > path && *out != '/' )
					out--;
			}
			if( !*e )
				*out++ = '/';
		} else {
			*out++ = '/';
			memmove( out, seg, n );
			out += n;
		}
		p = e;
	}
	if( out == path )
		*out++ = '/';
	*out = 0;
}

char *hls_resolve_url( const char *base, const char *ref )
{
	size_t olen;
	char *result, *buffer;

	if( !ref )
		return NULL;
	while( *ref == ' ' || *ref == '\t' )
		ref++;
	if( origin_len( ref ) )
		return dup_s( ref );
	if( !base || !(olen = origin_len( base )) )
		return dup_s( ref );
	if( !*ref )
		return dup_s( base );

	// "//host/path" keeps only the scheme
	if( ref[0] == '/' && ref[1] == '/' ) {
		const char *colon = strchr( base, ':' );
		size_t n = colon ? colon - base + 1 : 0;
		result = malloc( n + strlen( ref ) + 1 );
		if( !result )
			return NULL;
		memcpy( result, base, n );
		strcpy( result + n, ref );
		return result;
	}

	const char *base_path = base + olen;
	size_t base_path_len = strcspn( base_path, "?#" );
	size_t ref_path_len = strcspn( ref, "?#" );

	buffer = malloc( olen + base_path_len + strlen( ref ) + 4 );
	if( !buffer )
		return NULL;
	memcpy( buffer, base, olen );
	char *path = buffer + olen;

	if( ref[0] == '#' ) {
		// base with its query, new fragment
		size_t keep = strcspn( base_path, "#" );
		memcpy( path, base_path, keep );
		strcpy( path + keep, ref );
		return buffer;
	}
	if( ref[0] == '/' ) {
		memcpy( path, ref, ref_path_len );
		path[ref_path_len] = 0;
	} else if( ref[0] == '?' ) {
		memcpy( path, base_path, base_path_len );
		path[base_path_len] = 0;
	} else {
		size_t dir = base_path_len;
		while( dir > 0 && base_path[dir - 1] != '/' )
			dir--;
		if( !dir )
			path[dir++] = '/';
		else
			memcpy( path, base_path, dir );
		memcpy( path + dir, ref, ref_path_len );
		path[dir + ref_path_len] = 0;
	}
	if( !path[0] )
		strcpy( path, "/" );
	normalize_path( path );
	strcat( path, ref + ref_path_len );
	return buffer;
}

// ---------------------------------------------------------------- attributes

// Finds NAME in an attribute list and returns a malloc()ed copy of its value, quotes removed.
static char *attribute( const char *list, const char *name )
{
	size_t name_len = strlen( name );
	const char *p = list;

	while( *p ) {
		while( *p == ' ' || *p == ',' )
			p++;
		const char *key = p;
		while( *p && *p != '=' && *p != ',' )
			p++;
		size_t key_len = p - key;
		if( *p != '=' )
			continue;
		p++;
		const char *value = p;
		size_t value_len;
		if( *p == '"' ) {
			value = ++p;
			while( *p && *p != '"' )
				p++;
			value_len = p - value;
			if( *p )
				p++;
		} else {
			while( *p && *p != ',' )
				p++;
			value_len = p - value;
		}
		if( key_len == name_len && !strncasecmp( key, name, name_len ) )
			return dup_n( value, value_len );
	}
	return NULL;
}

static int64_t attribute_int( const char *list, const char *name, int64_t fallback )
{
	char *v = attribute( list, name );
	int64_t r = fallback;
	if( v ) {
		char *end;
		long long n = strtoll( v, &end, 10 );
		if( end != v )
			r = n;
		free( v );
	}
	return r;
}

// ---------------------------------------------------------------- lines

typedef struct {
	const char *text;
	const char *p;
} LINES;

// Next line without its end of line, as a malloc()ed string. NULL at the end.
static char *next_line( LINES *l )
{
	if( !*l->p )
		return NULL;
	const char *start = l->p;
	while( *l->p && *l->p != '\n' )
		l->p++;
	size_t n = l->p - start;
	if( *l->p )
		l->p++;
	while( n && (start[n - 1] == '\r' || start[n - 1] == ' ' || start[n - 1] == '\t') )
		n--;
	return dup_n( start, n );
}

static int starts_with( const char *s, const char *prefix )
{
	return !strncmp( s, prefix, strlen( prefix ) );
}

int hls_playlist_kind( const char *text )
{
	if( !text )
		return -1;
	if( strncmp( text, "\xEF\xBB\xBF", 3 ) == 0 )
		text += 3;
	if( !starts_with( text, "#EXTM3U" ) )
		return -1;
	if( strstr( text, "#EXT-X-STREAM-INF" ) )
		return 0;
	if( strstr( text, "#EXTINF" ) )
		return 1;
	return -1;
}

// ---------------------------------------------------------------- master

HLS_MASTER *hls_parse_master( const char *text, const char *base )
{
	HLS_MASTER *m = calloc( 1, sizeof(*m) );
	LINES l = { text, text };
	char *line;
	HLS_VARIANT pending;
	int have_pending = 0;
	int capacity = 0;

	if( !m )
		return NULL;
	memset( &pending, 0, sizeof(pending) );
	while( (line = next_line( &l )) ) {
		if( starts_with( line, "#EXT-X-STREAM-INF:" ) ) {
			const char *attrs = line + 18;
			char *res = attribute( attrs, "RESOLUTION" );
			free( pending.codecs ); free( pending.audio ); free( pending.subtitles );
			memset( &pending, 0, sizeof(pending) );
			pending.bandwidth = attribute_int( attrs, "BANDWIDTH", 0 );
			pending.average = attribute_int( attrs, "AVERAGE-BANDWIDTH", 0 );
			if( res ) {
				sscanf( res, "%dx%d", &pending.width, &pending.height );
				free( res );
			}
			pending.codecs = attribute( attrs, "CODECS" );
			pending.audio = attribute( attrs, "AUDIO" );
			pending.subtitles = attribute( attrs, "SUBTITLES" );
			have_pending = 1;
		} else if( starts_with( line, "#EXT-X-MEDIA:" ) ) {
			const char *attrs = line + 13;
			char *type = attribute( attrs, "TYPE" );
			char *uri = attribute( attrs, "URI" );
			if( type && uri ) {
				int is_audio = !strcasecmp( type, "AUDIO" );
				if( is_audio || !strcasecmp( type, "SUBTITLES" ) ) {
					HLS_RENDITION **list = is_audio ? &m->audio : &m->subtitles;
					int *count = is_audio ? &m->nb_audio : &m->nb_subtitles;
					HLS_RENDITION *grown = realloc( *list, (*count + 1) * sizeof(**list) );
					char *def = attribute( attrs, "DEFAULT" );
					char *forced = attribute( attrs, "FORCED" );

					if( is_audio )
						m->separate_audio = 1;
					else
						m->subtitle_renditions = 1;
					if( grown ) {
						HLS_RENDITION *r = &grown[(*count)++];
						*list = grown;
						r->group = attribute( attrs, "GROUP-ID" );
						r->name = attribute( attrs, "NAME" );
						r->language = attribute( attrs, "LANGUAGE" );
						r->url = hls_resolve_url( base, uri );
						r->is_default = def && !strcasecmp( def, "YES" );
						r->forced = forced && !strcasecmp( forced, "YES" );
					}
					free( def );
					free( forced );
				}
			}
			free( type );
			free( uri );
		} else if( line[0] && line[0] != '#' && have_pending ) {
			if( m->nb_variants == capacity ) {
				capacity = capacity ? capacity * 2 : 8;
				HLS_VARIANT *v = realloc( m->variants, capacity * sizeof(*v) );
				if( !v ) {
					free( line );
					hls_master_free( m );
					return NULL;
				}
				m->variants = v;
			}
			pending.url = hls_resolve_url( base, line );
			m->variants[m->nb_variants++] = pending;
			memset( &pending, 0, sizeof(pending) );
			have_pending = 0;
		}
		free( line );
	}
	free( pending.codecs ); free( pending.audio ); free( pending.subtitles );
	return m;
}

void hls_master_free( HLS_MASTER *m )
{
	int i;
	if( !m )
		return;
	for( i = 0; i < m->nb_variants; i++ ) {
		free( m->variants[i].url );
		free( m->variants[i].codecs );
		free( m->variants[i].audio );
		free( m->variants[i].subtitles );
	}
	free( m->variants );
	for( i = 0; i < m->nb_audio + m->nb_subtitles; i++ ) {
		HLS_RENDITION *r = i < m->nb_audio ? &m->audio[i] : &m->subtitles[i - m->nb_audio];
		free( r->group );
		free( r->name );
		free( r->language );
		free( r->url );
	}
	free( m->audio );
	free( m->subtitles );
	free( m );
}

// ---------------------------------------------------------------- media

static int file_from_range( HLS_FILE *f, const char *range, int64_t *next_offset )
{
	// "length[@offset]"
	char *end;
	long long length = strtoll( range, &end, 10 );
	long long offset = -1;
	if( end == range || length <= 0 )
		return -1;
	if( *end == '@' )
		offset = strtoll( end + 1, NULL, 10 );
	else if( *next_offset >= 0 )
		offset = *next_offset;
	else
		return -1;
	f->offset = offset;
	f->length = length;
	*next_offset = offset + length;
	return 0;
}

HLS_MEDIA *hls_parse_media( const char *text, const char *base )
{
	HLS_MEDIA *m = calloc( 1, sizeof(*m) );
	LINES l = { text, text };
	char *line;
	int capacity = 0;
	int duration_ms = -1;
	int map = -1;
	int discontinuity = 0;
	int has_range = 0;
	HLS_FILE range = { NULL, -1, -1 };
	int64_t next_offset = -1;
	int64_t seq = 0;
	int bad = 0;
	int parts_capacity = 0;
	int segment_first_part = 0;
	int64_t part_next_offset = -1;

	if( !m )
		return NULL;
	while( (line = next_line( &l )) ) {
		if( starts_with( line, "#EXT-X-SERVER-CONTROL:" ) ) {
			char *v = attribute( line + 22, "CAN-BLOCK-RELOAD" );
			char *hold = attribute( line + 22, "PART-HOLD-BACK" );
			char *skip = attribute( line + 22, "CAN-SKIP-UNTIL" );
			m->can_skip_until_ms = skip ? (int)(atof( skip ) * 1000 + 0.5) : 0;
			free( skip );
			m->can_block_reload = v && !strcmp( v, "YES" );
			m->part_hold_back_ms = hold ? (int)(atof( hold ) * 1000 + 0.5) : 0;
			free( v );
			free( hold );
		} else if( starts_with( line, "#EXT-X-PART-INF:" ) ) {
			char *v = attribute( line + 16, "PART-TARGET" );
			m->part_target_ms = v ? (int)(atof( v ) * 1000 + 0.5) : 0;
			free( v );
		} else if( starts_with( line, "#EXT-X-SKIP:" ) ) {
			char *n = attribute( line + 12, "SKIPPED-SEGMENTS" );
			long skipped = n ? atol( n ) : 0;

			free( n );
			if( skipped <= 0 || m->nb_segments )
				bad = 1;
			else {
				m->skipped = (int)skipped;
				seq += skipped;
				m->first_seq = seq;
			}
		} else if( starts_with( line, "#EXT-X-PART:" ) ) {
			char *uri = attribute( line + 12, "URI" );
			char *dur = attribute( line + 12, "DURATION" );
			char *ind = attribute( line + 12, "INDEPENDENT" );
			char *byterange = attribute( line + 12, "BYTERANGE" );
			HLS_PART *part;

			if( !uri || !dur )
				bad = 1;
			else if( m->nb_parts == parts_capacity ) {
				parts_capacity = parts_capacity ? parts_capacity * 2 : 32;
				part = realloc( m->parts, parts_capacity * sizeof(*part) );
				if( part )
					m->parts = part;
				else
					bad = 1;
			}
			if( !bad ) {
				part = &m->parts[m->nb_parts];
				memset( part, 0, sizeof(*part) );
				part->file.url = hls_resolve_url( base, uri );
				part->file.offset = part->file.length = -1;
				part->duration_ms = (int)(atof( dur ) * 1000 + 0.5);
				part->independent = ind && !strcmp( ind, "YES" );
				if( byterange && file_from_range( &part->file, byterange, &part_next_offset ) < 0 )
					bad = 1;
				m->nb_parts++;
			}
			free( uri );
			free( dur );
			free( ind );
			free( byterange );
		} else if( starts_with( line, "#EXT-X-PRELOAD-HINT:" ) ) {
			char *type = attribute( line + 20, "TYPE" );
			char *uri = attribute( line + 20, "URI" );
			char *start = attribute( line + 20, "BYTERANGE-START" );
			char *length = attribute( line + 20, "BYTERANGE-LENGTH" );

			if( type && uri && !strcmp( type, "PART" ) ) {
				free( m->preload.url );
				m->preload.url = hls_resolve_url( base, uri );
				m->preload.offset = start ? strtoll( start, NULL, 10 ) : -1;
				m->preload.length = length ? strtoll( length, NULL, 10 ) : -1;
				if( m->preload.offset >= 0 && m->preload.length < 0 )
					m->preload.length = 0;      // to the end of the file
			}
			free( type );
			free( uri );
			free( start );
			free( length );
		} else if( starts_with( line, "#EXT-X-TARGETDURATION:" ) ) {
			m->target_ms = (int)(atof( line + 22 ) * 1000);
		} else if( starts_with( line, "#EXT-X-MEDIA-SEQUENCE:" ) ) {
			seq = strtoll( line + 22, NULL, 10 );
			m->first_seq = seq;
		} else if( starts_with( line, "#EXT-X-PLAYLIST-TYPE:VOD" ) ) {
			m->ended = 1;
		} else if( starts_with( line, "#EXT-X-ENDLIST" ) ) {
			m->ended = 1;
		} else if( starts_with( line, "#EXT-X-DISCONTINUITY-SEQUENCE" ) ) {
			// the numbering of discontinuities, not needed
		} else if( starts_with( line, "#EXT-X-DISCONTINUITY" ) ) {
			discontinuity = 1;
			m->discontinuities++;
		} else if( starts_with( line, "#EXT-X-KEY:" ) ) {
			char *method = attribute( line + 11, "METHOD" );
			if( method && strcasecmp( method, "NONE" ) )
				m->encrypted = 1;
			free( method );
		} else if( starts_with( line, "#EXT-X-MAP:" ) ) {
			char *uri = attribute( line + 11, "URI" );
			char *byterange = attribute( line + 11, "BYTERANGE" );
			if( uri ) {
				HLS_FILE *maps = realloc( m->maps, (m->nb_maps + 1) * sizeof(*maps) );
				if( maps ) {
					int64_t none = -1;
					m->maps = maps;
					maps[m->nb_maps].url = hls_resolve_url( base, uri );
					maps[m->nb_maps].offset = -1;
					maps[m->nb_maps].length = -1;
					maps[m->nb_maps].data = NULL;
					maps[m->nb_maps].size = 0;
					if( byterange )
						file_from_range( &maps[m->nb_maps], byterange, &none );
					map = m->nb_maps++;
				}
			}
			free( uri );
			free( byterange );
		} else if( starts_with( line, "#EXT-X-BYTERANGE:" ) ) {
			has_range = file_from_range( &range, line + 17, &next_offset ) == 0;
			if( !has_range )
				bad = 1;
		} else if( starts_with( line, "#EXTINF:" ) ) {
			duration_ms = (int)(atof( line + 8 ) * 1000 + 0.5);
		} else if( line[0] && line[0] != '#' && duration_ms >= 0 ) {
			if( m->nb_segments == capacity ) {
				capacity = capacity ? capacity * 2 : 64;
				HLS_SEGMENT *s = realloc( m->segments, capacity * sizeof(*s) );
				if( !s ) {
					free( line );
					hls_media_free( m );
					return NULL;
				}
				m->segments = s;
			}
			HLS_SEGMENT *s = &m->segments[m->nb_segments++];
			s->file.url = hls_resolve_url( base, line );
			s->file.offset = has_range ? range.offset : -1;
			s->file.length = has_range ? range.length : -1;
			s->seq = seq++;
			s->first_part = segment_first_part;
			s->nb_parts = m->nb_parts - segment_first_part;
			segment_first_part = m->nb_parts;
			s->file.data = NULL;
			s->file.size = 0;
			s->duration_ms = duration_ms;
			s->time_ms = m->total_ms;
			s->map = map;
			s->discontinuity = discontinuity;
			s->ts_shift = 0;
			m->total_ms += duration_ms;
			duration_ms = -1;
			discontinuity = 0;
			has_range = 0;
		}
		free( line );
	}
	m->open_seq = seq;
	m->open_first_part = segment_first_part;
	m->open_nb_parts = m->nb_parts - segment_first_part;
	if( bad || !m->nb_segments ) {
		hls_media_free( m );
		return NULL;
	}
	if( !m->target_ms ) {
		int i;
		for( i = 0; i < m->nb_segments; i++ ) {
			if( m->segments[i].duration_ms > m->target_ms )
				m->target_ms = m->segments[i].duration_ms;
		}
	}
	return m;
}

void hls_media_free( HLS_MEDIA *m )
{
	int i;
	if( !m )
		return;
	for( i = 0; i < m->nb_segments; i++ )
		free( m->segments[i].file.url ), free( m->segments[i].file.data );
	for( i = 0; i < m->nb_maps; i++ ) {
		free( m->maps[i].url );
		free( m->maps[i].data );
	}
	for( i = 0; i < m->nb_parts; i++ )
		free( m->parts[i].file.url );
	free( m->preload.url );
	free( m->parts );
	free( m->segments );
	free( m->maps );
	free( m );
}

int hls_codec_family( const char *codecs )
{
	if( !codecs )
		return 0;
	if( strstr( codecs, "avc1" ) || strstr( codecs, "avc3" ) )
		return 1;
	if( strstr( codecs, "hvc1" ) || strstr( codecs, "hev1" ) )
		return 2;
	return -1;
}

static int by_quality( const void *a, const void *b )
{
	const HLS_QUALITY *x = a, *y = b;

	if( x->height != y->height )
		return x->height < y->height ? 1 : -1;
	return x->bandwidth < y->bandwidth ? 1 : x->bandwidth > y->bandwidth ? -1 : 0;
}

int hls_master_qualities( const HLS_MASTER *m, HLS_QUALITY *out, int max )
{
	int64_t rates[256];
	int i, k, n = 0;

	// the variants the fetcher keeps as qualities: one per rate (AVERAGE-BANDWIDTH when there is one)
	for( i = 0; i < m->nb_variants && n < max && n < 256; i++ ) {
		const HLS_VARIANT *v = &m->variants[i];
		int64_t rate = v->average ? v->average : v->bandwidth;
		int family = hls_codec_family( v->codecs ), dup = 0;

		if( family < 0 || !v->bandwidth )
			continue;
		for( k = 0; k < n; k++ )
			dup |= rates[k] == rate;
		if( dup )
			continue;
		rates[n] = rate;
		out[n].width = v->width;
		out[n].height = v->height;
		out[n].bandwidth = v->bandwidth;
		out[n].codec = family;
		n++;
	}
	qsort( out, n, sizeof(*out), by_quality );
	return n;
}

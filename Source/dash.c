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


//	MPEG-DASH manifests (MPD) for the segment fetcher: one video and one audio adaptation set of
//	ISO BMFF (fMP4) representations, with SegmentTemplate (number or timeline), SegmentList or
//	SegmentBase (sidx index). Several periods are played as one timeline when the periods are of the same
//	kind (see generate()). Anything else (encrypted, live with several periods, WebM, text) makes the
//	manifest unplayable here, and FFmpeg's DASH demuxer is tried instead.

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <libavutil/mem.h>

#include "adaptive_fetch.h"
#include "xml_tree.h"
#include "stream_manifest.h"
#include <ctype.h>

#define MAX_MPD_BYTES       (4 * 1024 * 1024)
#define MAX_SEGMENTS        100000
#define LIVE_WINDOW_MS      30000
#define DEFAULT_UPDATE_MS   5000
#define MAX_AUDIO_LANGS     32
#define LL_SAFETY_MS        100     // a segment is not asked for before it is that long available
#define LL_MIN_LATENCY_MS   1500

typedef struct {
	int aset, rep;                  // where in the Period the representation is
} PeriodRef;

typedef struct {
	int aset, rep;                  // where in the first Period the representation is
	PeriodRef *later;               // the same representation in the other periods, NULL for one period
} VariantRef;

typedef struct {
	STREAM_MANIFEST_IO io;
	AVDictionary      *http_unused;
	char              *url;         // of the manifest, after redirects
	XmlNode           *root;
	pthread_mutex_t    mutex;
	int64_t            loaded;      // when, ms
	int                update_ms;
	int64_t            clock_offset_ms;   // what the server's clock is ahead of ours
	int64_t            clock_synced;      // when, ms (monotonic), 0 never
	int                progressive;       // low latency: the manifest is asked for again soon
	int                audio_track;       // chosen by the user, counted from 1, 0 for the first
	char              *audio_language;
	char              *audio_title;
	STREAM_AUDIO_CHOICE choices[MAX_AUDIO_LANGS];   // the languages, as audio_track counts them
	int                nb_choices;
	int                active_choice;     // the one that is played, counted from 1
	VariantRef        *refs[MANIFEST_TRACKS];
	int                nb_refs[MANIFEST_TRACKS];
	// the sidx of a representation does not change, keep it
	HLS_MEDIA        **cache[MANIFEST_TRACKS];
	int                verify;            // while the manifest is opened: the initialization segments of the periods are compared
	const char        *why;               // what generate() could not do
} Dash;

static int64_t wall_ms( void )
{
	struct timespec ts;
	clock_gettime( CLOCK_REALTIME, &ts );
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t mono_ms( void )
{
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC, &ts );
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ISO 8601 duration such as PT1H2M3.5S, in ms. -1 when it is not one.
static int64_t parse_duration( const char *s )
{
	double total = 0;
	int in_time = 0;

	if( !s || *s != 'P' )
		return -1;
	s++;
	while( *s ) {
		char *end;
		double v;
		if( *s == 'T' ) {
			in_time = 1;
			s++;
			continue;
		}
		v = strtod( s, &end );
		if( end == s )
			return -1;
		s = end;
		switch( *s++ ) {
		case 'Y': total += v * 365 * 86400; break;
		case 'M': total += in_time ? v * 60 : v * 30 * 86400; break;
		case 'W': total += v * 7 * 86400; break;
		case 'D': total += v * 86400; break;
		case 'H': total += v * 3600; break;
		case 'S': total += v; break;
		default: return -1;
		}
	}
	return (int64_t)(total * 1000 + 0.5);
}

// 2026-12-17T03:04:05.5Z in ms since 1970. -1 when it is not one.
static int64_t parse_time( const char *s )
{
	struct tm tm;
	int n = 0;
	double sec = 0;
	time_t t;

	if( !s )
		return -1;
	memset( &tm, 0, sizeof(tm) );
	if( sscanf( s, "%d-%d-%dT%d:%d:%lf%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &sec, &n ) < 6 )
		return -1;
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	tm.tm_sec = (int)sec;
	t = timegm( &tm );
	return (int64_t)t * 1000 + (int64_t)((sec - (int)sec) * 1000 + 0.5);
}

static int64_t attr_int( const XmlNode *n, const char *name, int64_t def )
{
	const char *v = xml_attr( n, name );
	return v ? strtoll( v, NULL, 10 ) : def;
}

// Replaces $RepresentationID$, $Number$, $Bandwidth$, $Time$ (with an optional %0Nd) and $$.
static char *expand( const char *tpl, const char *id, int64_t bandwidth, int64_t number, int64_t time )
{
	size_t cap = strlen( tpl ) + 128, len = 0;
	char *out = malloc( cap );
	const char *p = tpl;

	if( !out )
		return NULL;
	while( *p ) {
		char piece[64];
		const char *add = piece;
		size_t n;
		if( *p != '$' ) {
			piece[0] = *p++;
			piece[1] = 0;
		} else if( p[1] == '$' ) {
			piece[0] = '$';
			piece[1] = 0;
			p += 2;
		} else {
			const char *e = strchr( p + 1, '$' );
			char name[32], fmt[16] = "%d";
			size_t nl;
			int64_t v = 0;
			if( !e ) {
				free( out );
				return NULL;
			}
			nl = strcspn( p + 1, "%$" );
			if( nl >= sizeof(name) ) {
				free( out );
				return NULL;
			}
			memcpy( name, p + 1, nl );
			name[nl] = 0;
			if( p[1 + nl] == '%' ) {
				snprintf( fmt, sizeof(fmt), "%.*s", (int)(e - p - 1 - nl), p + 1 + nl );
				// a printf format: only the width is allowed, and the d
				if( fmt[0] != '%' || fmt[strlen( fmt ) - 1] != 'd' || strlen( fmt ) > 8 )
					strcpy( fmt, "%d" );
			}
			if( !strcmp( name, "RepresentationID" ) ) {
				add = id ? id : "";
			} else {
				if( !strcmp( name, "Number" ) )
					v = number;
				else if( !strcmp( name, "Bandwidth" ) )
					v = bandwidth;
				else if( !strcmp( name, "Time" ) )
					v = time;
				else {
					free( out );
					return NULL;
				}
				{
					char f2[24];
					size_t fl = strlen( fmt );
					snprintf( f2, sizeof(f2), "%.*sll%c", (int)fl - 1, fmt, 'd' );
					snprintf( piece, sizeof(piece), f2, (long long)v );
				}
			}
			p = e + 1;
		}
		n = strlen( add );
		if( len + n + 1 > cap ) {
			char *b;
			cap = (len + n + 1) * 2;
			b = realloc( out, cap );
			if( !b ) {
				free( out );
				return NULL;
			}
			out = b;
		}
		memcpy( out + len, add, n );
		len += n;
	}
	out[len] = 0;
	return out;
}

// ---------------------------------------------------------------- clock

#define CLOCK_RESYNC_MS     (10 * 60 * 1000)

// The time of the server. Live streams count the time since availabilityStartTime on its clock, a
// device whose clock is a few seconds off would ask for segments that are not there yet.
static void sync_clock( Dash *d )
{
	const XmlNode *root = d->root;
	int i, n = xml_count( root, "UTCTiming" );

	for( i = 0; i < n; i++ ) {
		const XmlNode *t = xml_child_at( root, "UTCTiming", i );
		const char *scheme = xml_attr( t, "schemeIdUri" ), *value = xml_attr( t, "value" );
		int64_t server = -1;

		if( !scheme || !value )
			continue;
		if( !strcmp( scheme, "urn:mpeg:dash:utc:direct:2014" ) ) {
			server = parse_time( value );
			if( server >= 0 ) {
				d->clock_offset_ms = server - wall_ms();
				d->clock_synced = mono_ms();
				return;
			}
		} else if( !strcmp( scheme, "urn:mpeg:dash:utc:http-xsdate:2014" ) || !strcmp( scheme, "urn:mpeg:dash:utc:http-iso:2014" ) ) {
			char *first = strdup( value ), *end, *url;
			int64_t before, after;
			size_t size;
			uint8_t *body;

			if( !first )
				continue;
			end = strchr( first, ' ' );
			if( end )
				*end = 0;
			url = hls_resolve_url( d->url, first );
			free( first );
			if( !url )
				continue;
			before = wall_ms();
			body = hls_http_get( d->io.http, d->io.interrupt, d->io.opaque, url, -1, -1, 256, &size, NULL );
			after = wall_ms();
			free( url );
			if( body ) {
				server = parse_time( (char *)body );
				av_free( body );
				if( server >= 0 ) {
					d->clock_offset_ms = server - (before + after) / 2;
					d->clock_synced = mono_ms();
					return;
				}
			}
		}
	}
}

static int64_t utc_ms( const Dash *d )
{
	return wall_ms() + d->clock_offset_ms;
}

// ---------------------------------------------------------------- media of a representation

typedef struct {
	const XmlNode *mpd, *period, *aset, *rep;
	char          *base;            // the BaseURL in force, absolute
	const char    *rep_id;
	int64_t        bandwidth;
	int            live;
	int64_t        period_start_ms;
	int64_t        period_ms;       // duration of the period, -1 when unknown
	int64_t        now_ms;          // time on the server's clock
	int            progressive;     // the last segment is available while it is made
	int64_t        live_edge_ms;
	int            first_chunk_ms;
	int64_t        timescale;       // of the segment times, set by the segment builders (0: not known)
	int64_t        pto;             // presentationTimeOffset in that time scale
} Context;

static const XmlNode *inherited( const Context *c, const char *name )
{
	const XmlNode *n = xml_child( c->rep, name );
	if( !n )
		n = xml_child( c->aset, name );
	if( !n )
		n = xml_child( c->period, name );
	return n;
}

// An attribute of the nearest SegmentTemplate/SegmentList/SegmentBase that has it
static const char *seg_attr( const Context *c, const char *element, const char *name )
{
	const XmlNode *levels[3] = { c->rep, c->aset, c->period };
	int i;

	for( i = 0; i < 3; i++ ) {
		const char *v = xml_attr( xml_child( levels[i], element ), name );
		if( v )
			return v;
	}
	return NULL;
}

static const XmlNode *seg_child( const Context *c, const char *element, const char *name )
{
	const XmlNode *levels[3] = { c->rep, c->aset, c->period };
	int i;

	for( i = 0; i < 3; i++ ) {
		const XmlNode *e = xml_child( levels[i], element );
		const XmlNode *k = e ? xml_child( e, name ) : NULL;
		if( k )
			return k;
	}
	return NULL;
}

static HLS_MEDIA *media_new( void )
{
	HLS_MEDIA *m = calloc( 1, sizeof(*m) );
	return m;
}

static int add_segment( HLS_MEDIA *m, int *cap, char *url, int64_t offset, int64_t length, int64_t seq, int64_t time_ms,
		int duration_ms, int map )
{
	HLS_SEGMENT *s;

	if( m->nb_segments >= MAX_SEGMENTS ) {
		free( url );
		return -1;
	}
	if( m->nb_segments == *cap ) {
		HLS_SEGMENT *n = realloc( m->segments, (*cap = *cap ? *cap * 2 : 256) * sizeof(*n) );
		if( !n ) {
			free( url );
			return -1;
		}
		m->segments = n;
	}
	s = &m->segments[m->nb_segments++];
	memset( s, 0, sizeof(*s) );
	s->file.url = url;
	s->file.offset = offset;
	s->file.length = length;
	s->seq = seq;
	s->time_ms = time_ms;
	s->duration_ms = duration_ms;
	s->map = map;
	if( duration_ms > m->target_ms )
		m->target_ms = duration_ms;
	return 0;
}

static int add_map( HLS_MEDIA *m, char *url, int64_t offset, int64_t length )
{
	HLS_FILE *maps = realloc( m->maps, (m->nb_maps + 1) * sizeof(*maps) );

	if( !maps || !url ) {
		free( url );
		return -1;
	}
	m->maps = maps;
	memset( &maps[m->nb_maps], 0, sizeof(*maps) );
	maps[m->nb_maps].url = url;
	maps[m->nb_maps].offset = offset;
	maps[m->nb_maps].length = length;
	m->nb_maps++;
	return 0;
}

// "0-863" -> offset and length
static int parse_range( const char *r, int64_t *offset, int64_t *length )
{
	char *end;
	long long a, b;

	if( !r )
		return -1;
	a = strtoll( r, &end, 10 );
	if( *end != '-' )
		return -1;
	b = strtoll( end + 1, &end, 10 );
	if( b < a )
		return -1;
	*offset = a;
	*length = b - a + 1;
	return 0;
}

static int64_t scale_ms( int64_t v, int64_t timescale )
{
	return (int64_t)((double)v * 1000.0 / (double)timescale + 0.5);
}

// SegmentTemplate: from a SegmentTimeline or from a constant duration
static int media_from_template( Context *c, HLS_MEDIA *m, int *cap )
{
	const char *media_t = seg_attr( c, "SegmentTemplate", "media" );
	const char *init_t = seg_attr( c, "SegmentTemplate", "initialization" );
	int64_t timescale = seg_attr( c, "SegmentTemplate", "timescale" ) ? strtoll( seg_attr( c, "SegmentTemplate", "timescale" ), NULL, 10 ) : 1;
	int64_t start_number = seg_attr( c, "SegmentTemplate", "startNumber" ) ? strtoll( seg_attr( c, "SegmentTemplate", "startNumber" ), NULL, 10 ) : 1;
	int64_t pto = seg_attr( c, "SegmentTemplate", "presentationTimeOffset" ) ? strtoll( seg_attr( c, "SegmentTemplate", "presentationTimeOffset" ), NULL, 10 ) : 0;
	int64_t dur = seg_attr( c, "SegmentTemplate", "duration" ) ? strtoll( seg_attr( c, "SegmentTemplate", "duration" ), NULL, 10 ) : 0;
	const XmlNode *timeline = seg_child( c, "SegmentTemplate", "SegmentTimeline" );
	char *url;

	if( !media_t || timescale <= 0 )
		return -1;
	c->timescale = timescale;
	c->pto = pto;
	if( init_t ) {
		char *u = expand( init_t, c->rep_id, c->bandwidth, 0, 0 );
		char *abs = u ? hls_resolve_url( c->base, u ) : NULL;
		free( u );
		if( add_map( m, abs, -1, -1 ) < 0 )
			return -1;
	}
	if( timeline ) {
		int64_t t = 0, number = start_number;
		int i, j, have_t = 0;
		const char *ato = seg_attr( c, "SegmentTemplate", "availabilityTimeOffset" );
		const char *complete = seg_attr( c, "SegmentTemplate", "availabilityTimeComplete" );
		int64_t ato_ms = !ato ? 0 : !strcasecmp( ato, "INF" ) ? INT32_MAX : (int64_t)(atof( ato ) * 1000 + 0.5);
		int64_t elapsed = -1, last_d_ms = 0;

		if( c->live ) {
			int64_t ast = parse_time( xml_attr( c->mpd, "availabilityStartTime" ) );
			if( ast >= 0 )
				elapsed = c->now_ms - ast - c->period_start_ms;
		}
		c->progressive = c->live && elapsed >= 0 && ato_ms > 0 && complete && !strcasecmp( complete, "false" );
		if( c->progressive )
			c->live_edge_ms = elapsed;
		for( i = 0; i < timeline->nb_children; i++ ) {
			const XmlNode *s = timeline->children[i];
			int64_t d, r, k;
			if( strcmp( s->name, "S" ) )
				continue;
			if( xml_attr( s, "t" ) ) {
				t = attr_int( s, "t", 0 );
				have_t = 1;
			} else if( !have_t ) {
				t = 0;
				have_t = 1;
			}
			d = attr_int( s, "d", 0 );
			r = attr_int( s, "r", 0 );
			if( d <= 0 )
				return -1;
			last_d_ms = scale_ms( d, timescale );
			if( r < 0 ) {
				// repeats up to the next S, else to the end of the period, or for a live stream as far as it is available
				int64_t limit_ts = -1;

				for( j = i + 1; j < timeline->nb_children; j++ ) {
					if( !strcmp( timeline->children[j]->name, "S" ) && xml_attr( timeline->children[j], "t" ) ) {
						limit_ts = attr_int( timeline->children[j], "t", 0 );
						break;
					}
				}
				if( limit_ts >= 0 )
					r = (limit_ts - t) / d - 1;
				else if( c->live ) {
					// available: the end of a segment is no later than now, less the part of it that is made after
					// it can be asked for, and a margin (a segment, for one that is made before it is asked for)
					int64_t margin = c->progressive ? LL_SAFETY_MS : last_d_ms;
					int64_t ato_eff = ato_ms > last_d_ms ? last_d_ms : ato_ms;

					if( elapsed < 0 )
						return -1;
					r = ((elapsed + ato_eff - margin) * timescale / 1000 + pto - t) / d - 1;
				} else
					r = c->period_ms >= 0 ? (c->period_ms * timescale / 1000 + pto - t) / d - 1 : 0;
				if( r < 0 )
					continue;       // nothing of it yet
			}
			for( k = 0; k <= r; k++ ) {
				char *u = expand( media_t, c->rep_id, c->bandwidth, number, t );
				url = u ? hls_resolve_url( c->base, u ) : NULL;
				free( u );
				if( !url || add_segment( m, cap, url, -1, -1, c->live ? t : number, scale_ms( t - pto, timescale ),
						(int)scale_ms( d, timescale ), init_t ? 0 : -1 ) < 0 )
					return -1;
				t += d;
				number++;
			}
		}
		if( c->progressive ) {
			c->first_chunk_ms = (int)(last_d_ms - (ato_ms > last_d_ms ? last_d_ms : ato_ms));
		}
		return 0;
	}
	// constant duration segments
	if( dur <= 0 )
		return -1;
	{
		int64_t seg_ms = scale_ms( dur, timescale );
		int64_t first = 0, last;
		const char *ato = seg_attr( c, "SegmentTemplate", "availabilityTimeOffset" );
		const char *complete = seg_attr( c, "SegmentTemplate", "availabilityTimeComplete" );
		int64_t ato_ms = !ato ? 0 : !strcasecmp( ato, "INF" ) ? seg_ms : (int64_t)(atof( ato ) * 1000 + 0.5);
		int64_t i;
		if( seg_ms <= 0 )
			return -1;
		if( ato_ms > seg_ms )
			ato_ms = seg_ms;
		if( ato_ms < 0 )
			ato_ms = 0;
		c->progressive = c->live && ato_ms > 0 && complete && !strcasecmp( complete, "false" );
		c->first_chunk_ms = (int)(seg_ms - ato_ms);
		if( c->live ) {
			int64_t ast = parse_time( xml_attr( c->mpd, "availabilityStartTime" ) );
			int64_t depth = xml_attr( c->mpd, "timeShiftBufferDepth" ) ? parse_duration( xml_attr( c->mpd, "timeShiftBufferDepth" ) ) : LIVE_WINDOW_MS;
			int64_t elapsed;
			if( ast < 0 )
				return -1;
			elapsed = c->now_ms - ast - c->period_start_ms;
			if( depth < 0 || depth > 120000 )
				depth = 120000;
			if( c->progressive ) {
				// the segment being made is available after all but availabilityTimeOffset of its duration
				last = (elapsed + ato_ms - LL_SAFETY_MS) / seg_ms - 1;
				c->live_edge_ms = elapsed;
			} else
				last = (elapsed + ato_ms) / seg_ms - 2;      // complete, and a margin for clocks that differ
			first = last - depth / seg_ms + 1;
			if( first < 0 )
				first = 0;
			if( last < first )
				return -1;
		} else {
			if( c->period_ms < 0 )
				return -1;
			first = 0;
			last = (c->period_ms * timescale / 1000 + dur - 1) / dur - 1;
		}
		for( i = first; i <= last; i++ ) {
			int64_t number = start_number + i;
			int64_t t = i * dur + pto;
			int d_ms = (int)scale_ms( dur, timescale );
			char *u = expand( media_t, c->rep_id, c->bandwidth, number, t );
			url = u ? hls_resolve_url( c->base, u ) : NULL;
			free( u );
			if( !url )
				return -1;
			// the last one of an on demand stream can be shorter
			if( !c->live && i == last && c->period_ms >= 0 && i * seg_ms + d_ms > c->period_ms )
				d_ms = (int)(c->period_ms - i * seg_ms);
			if( add_segment( m, cap, url, -1, -1, number, scale_ms( i * dur, timescale ), d_ms, init_t ? 0 : -1 ) < 0 )
				return -1;
		}
	}
	return 0;
}

static int media_from_list( Context *c, HLS_MEDIA *m, int *cap )
{
	const XmlNode *list = xml_child( c->rep, "SegmentList" );
	int64_t timescale, dur, t = 0;
	const XmlNode *init;
	int i;

	if( !list )
		list = xml_child( c->aset, "SegmentList" );
	if( !list )
		list = xml_child( c->period, "SegmentList" );
	if( !list )
		return -1;
	timescale = attr_int( list, "timescale", 1 );
	dur = attr_int( list, "duration", 0 );
	if( timescale <= 0 || dur <= 0 )
		return -1;
	c->timescale = timescale;
	c->pto = attr_int( list, "presentationTimeOffset", 0 );
	init = xml_child( list, "Initialization" );
	if( init ) {
		int64_t o = -1, l = -1;
		const char *src = xml_attr( init, "sourceURL" );
		parse_range( xml_attr( init, "range" ), &o, &l );
		if( add_map( m, src ? hls_resolve_url( c->base, src ) : strdup( c->base ), o, l ) < 0 )
			return -1;
	}
	for( i = 0; i < list->nb_children; i++ ) {
		const XmlNode *u = list->children[i];
		int64_t o = -1, l = -1;
		const char *media;
		if( strcmp( u->name, "SegmentURL" ) )
			continue;
		media = xml_attr( u, "media" );
		if( !media )
			media = "";
		parse_range( xml_attr( u, "mediaRange" ), &o, &l );
		if( add_segment( m, cap, hls_resolve_url( c->base, media ), o, l, m->nb_segments, scale_ms( t, timescale ),
				(int)scale_ms( dur, timescale ), m->nb_maps ? 0 : -1 ) < 0 )
			return -1;
		t += dur;
	}
	return 0;
}

// SegmentBase with an index: one file, the segments are ranges of it, listed by its sidx box.
static int media_from_sidx( Dash *d, Context *c, HLS_MEDIA *m, int *cap )
{
	const XmlNode *sb = xml_child( c->rep, "SegmentBase" );
	const XmlNode *init, *url_node;
	int64_t io_off, io_len, in_off = -1, in_len = -1;
	uint8_t *box;
	size_t size = 0;
	char *file;
	int ref_count, i, version;
	int64_t timescale, pos, t;
	const uint8_t *p;

	if( !sb )
		sb = xml_child( c->aset, "SegmentBase" );
	if( !sb )
		sb = xml_child( c->period, "SegmentBase" );
	if( !sb )
		return -1;
	if( parse_range( xml_attr( sb, "indexRange" ), &io_off, &io_len ) < 0 )
		return -1;
	init = xml_child( sb, "Initialization" );
	url_node = xml_child( c->rep, "BaseURL" );
	(void)url_node;
	file = strdup( c->base );
	if( !file )
		return -1;
	if( init && parse_range( xml_attr( init, "range" ), &in_off, &in_len ) == 0 ) {
		if( add_map( m, strdup( file ), in_off, in_len ) < 0 ) {
			free( file );
			return -1;
		}
	}
	box = hls_http_get( d->io.http, d->io.interrupt, d->io.opaque, file, io_off, io_len, 1024 * 1024, &size, NULL );
	if( !box || size < 40 || memcmp( box + 4, "sidx", 4 ) ) {
		av_free( box );
		free( file );
		return -1;
	}
	p = box + 8;
	version = p[0];
	p += 4;
	p += 4;                         // reference_ID
	timescale = (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
	p += 4;
	if( timescale <= 0 )
		goto bad;
	if( version == 0 ) {
		t = ((int64_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
		pos = ((int64_t)p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
		p += 8;
	} else {
		int k;
		t = 0;
		pos = 0;
		for( k = 0; k < 8; k++ )
			t = (t << 8) | p[k];
		for( k = 8; k < 16; k++ )
			pos = (pos << 8) | p[k];
		p += 16;
	}
	if( (size_t)(p - box) + 4 > size )
		goto bad;
	p += 2;                         // reserved
	ref_count = (p[0] << 8) | p[1];
	p += 2;
	if( (size_t)(p - box) + (size_t)ref_count * 12 > size )
		goto bad;
	pos += io_off + io_len;
	for( i = 0; i < ref_count; i++ ) {
		uint32_t a = ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
		uint32_t dur = ((uint32_t)p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
		if( a & 0x80000000u )
			goto bad;           // hierarchical index
		a &= 0x7fffffffu;
		if( add_segment( m, cap, strdup( file ), pos, a, i, scale_ms( t, timescale ), (int)scale_ms( dur, timescale ),
				m->nb_maps ? 0 : -1 ) < 0 )
			goto bad;
		pos += a;
		t += dur;
		p += 12;
	}
	av_free( box );
	free( file );
	return 0;
bad:
	av_free( box );
	free( file );
	return -1;
}

// Where Period p starts and how long it lasts, in ms: from its attributes, else from its neighbours or the length
// of the presentation. *duration is -1 when it is not known. 0 when the start is known, -1 when it is not.
static int period_times( const XmlNode *mpd, int p, int64_t *start, int64_t *duration )
{
	int n = xml_count( mpd, "Period" ), i;
	int64_t s = 0, end = 0;

	for( i = 0; i <= p; i++ ) {
		const XmlNode *per = xml_child_at( mpd, "Period", i );
		const char *a = xml_attr( per, "start" ), *dur = xml_attr( per, "duration" );
		const XmlNode *next = i + 1 < n ? xml_child_at( mpd, "Period", i + 1 ) : NULL;

		if( a )
			s = parse_duration( a ) < 0 ? 0 : parse_duration( a );
		else if( i > 0 ) {
			if( end < 0 )
				return -1;
			s = end;
		} else
			s = 0;
		if( dur )
			end = parse_duration( dur ) < 0 ? -1 : s + parse_duration( dur );
		else if( next && xml_attr( next, "start" ) && parse_duration( xml_attr( next, "start" ) ) >= 0 )
			end = parse_duration( xml_attr( next, "start" ) );
		else if( !next && xml_attr( mpd, "mediaPresentationDuration" ) && parse_duration( xml_attr( mpd, "mediaPresentationDuration" ) ) >= 0 )
			end = parse_duration( xml_attr( mpd, "mediaPresentationDuration" ) );
		else
			end = -1;
	}
	*start = s;
	if( duration )
		*duration = end >= 0 ? end - s : -1;
	return 0;
}

static HLS_MEDIA *generate_at( Dash *d, const XmlNode *mpd, int period_index, int aset_index, int rep_index, int64_t *timescale, int64_t *pto )
{
	Context c;
	const XmlNode *period = xml_child_at( mpd, "Period", period_index );
	const XmlNode *aset = xml_child_at( period, "AdaptationSet", aset_index );
	const XmlNode *rep = xml_child_at( aset, "Representation", rep_index );
	HLS_MEDIA *m;
	int cap = 0, ret = -1, i;
	const char *type;
	const XmlNode *bu;
	char *base1 = NULL, *base2 = NULL, *base3 = NULL;
	int64_t total_end = 0;

	if( !period || !aset || !rep )
		return NULL;
	memset( &c, 0, sizeof(c) );
	c.mpd = mpd;
	c.period = period;
	c.aset = aset;
	c.rep = rep;
	c.rep_id = xml_attr( rep, "id" );
	c.bandwidth = attr_int( rep, "bandwidth", 0 );
	type = xml_attr( mpd, "type" );
	c.live = type && !strcmp( type, "dynamic" );
	c.now_ms = utc_ms( d );
	if( period_times( mpd, period_index, &c.period_start_ms, &c.period_ms ) < 0 )
		return NULL;

	// BaseURL elements nest: MPD, Period, AdaptationSet, Representation
	c.base = strdup( d->url );
	{
		const XmlNode *levels[4] = { mpd, period, aset, rep };
		for( i = 0; i < 4; i++ ) {
			bu = xml_child( levels[i], "BaseURL" );
			if( bu && bu->text ) {
				char *n = hls_resolve_url( c.base, bu->text );
				free( c.base );
				c.base = n;
			}
		}
	}
	(void)base1; (void)base2; (void)base3;
	if( !c.base )
		return NULL;
	m = media_new();
	if( !m ) {
		free( c.base );
		return NULL;
	}
	if( inherited( &c, "SegmentTemplate" ) )
		ret = media_from_template( &c, m, &cap );
	else if( inherited( &c, "SegmentList" ) )
		ret = media_from_list( &c, m, &cap );
	else if( inherited( &c, "SegmentBase" ) )
		ret = media_from_sidx( d, &c, m, &cap );
	free( c.base );
	if( timescale )
		*timescale = c.timescale;
	if( pto )
		*pto = c.pto;
	if( ret < 0 || !m->nb_segments ) {
		hls_media_free( m );
		return NULL;
	}
	m->first_seq = m->segments[0].seq;
	m->ended = !c.live;
	if( c.progressive ) {
		const XmlNode *sd = xml_child( mpd, "ServiceDescription" );
		const XmlNode *lat = sd ? xml_child( sd, "Latency" ) : NULL;
		const char *delay = xml_attr( mpd, "suggestedPresentationDelay" );
		int64_t latency = lat ? attr_int( lat, "target", 0 ) : 0;

		if( latency <= 0 && delay )
			latency = parse_duration( delay );
		if( latency <= 0 )
			latency = 3 * m->target_ms;       // no better idea: a few segments
		m->progressive = 1;
		m->latency_ms = latency < LL_MIN_LATENCY_MS ? LL_MIN_LATENCY_MS : (int)latency;
		m->live_edge_ms = c.live_edge_ms;
		m->first_chunk_ms = c.first_chunk_ms;
	}
	for( i = 0; i < m->nb_segments; i++ ) {
		int64_t end = m->segments[i].time_ms + m->segments[i].duration_ms;
		if( end > total_end )
			total_end = end;
	}
	m->total_ms = total_end - m->segments[0].time_ms;
	return m;
}

#define MAX_INIT_BYTES  (1024 * 1024)

// Whether two initialization segments are the same bytes
static int same_init( Dash *d, const HLS_FILE *a, const HLS_FILE *b )
{
	size_t na = 0, nb = 0;
	uint8_t *da, *db;
	int same;

	if( a->url && b->url && !strcmp( a->url, b->url ) && a->offset == b->offset && a->length == b->length )
		return 1;
	if( !a->url || !b->url )
		return 0;
	da = hls_http_get( d->io.http, d->io.interrupt, d->io.opaque, a->url, a->offset, a->length, MAX_INIT_BYTES, &na, NULL );
	db = hls_http_get( d->io.http, d->io.interrupt, d->io.opaque, b->url, b->offset, b->length, MAX_INIT_BYTES, &nb, NULL );
	same = da && db && na == nb && !memcmp( da, db, na );
	av_free( da );
	av_free( db );
	return same;
}

// The time scale (mdhd) of the first track of an initialization segment, 0 when it has none
static int64_t init_timescale( const uint8_t *d, size_t n )
{
	size_t off = 0, end = n;
	static const char *path[] = { "moov", "trak", "mdia", "mdhd" };
	int level;

	for( level = 0; level < 4; level++ ) {
		int found = 0;
		while( off + 8 <= end ) {
			uint32_t sz = ((uint32_t)d[off] << 24) | (d[off + 1] << 16) | (d[off + 2] << 8) | d[off + 3];
			if( sz < 8 || sz > end - off )
				return 0;
			if( !memcmp( d + off + 4, path[level], 4 ) ) {
				found = 1;
				break;
			}
			off += sz;
		}
		if( !found )
			return 0;
		if( level == 3 ) {
			size_t at = off + 8 + (d[off + 8] == 1 ? 20 : 12);      // version, flags, times, then the time scale
			return at + 4 <= end ? (int64_t)(((uint32_t)d[at] << 24) | (d[at + 1] << 16) | (d[at + 2] << 8) | d[at + 3]) : 0;
		}
		end = off + (((uint32_t)d[off] << 24) | (d[off + 1] << 16) | (d[off + 2] << 8) | d[off + 3]);
		off += 8;
	}
	return 0;
}

// Whether the time scale of a manifest is the one of the media: the shift of a period is counted in it
static int timescale_ok( Dash *d, const HLS_FILE *init, int64_t timescale )
{
	size_t n = 0;
	uint8_t *buf;
	int64_t media;

	if( !init->url )
		return 0;
	buf = hls_http_get( d->io.http, d->io.interrupt, d->io.opaque, init->url, init->offset, init->length, MAX_INIT_BYTES, &n, NULL );
	media = buf ? init_timescale( buf, n ) : 0;
	av_free( buf );
	return media == timescale;
}

// The segments of a representation. Several periods (an on demand stream) are one timeline: the segments of the
// later periods are added to the ones of the first, a segment shifted in time by where its period starts, and its
// tfdt by dash_filter() to match. This is only done when the periods are alike, which was checked when the manifest
// was opened (match_periods(): the same codecs and size in every period) and, with d->verify, here: the same
// initialization segment, because the demuxer of a quality is given the one of the first period only.
static HLS_MEDIA *generate( Dash *d, const XmlNode *mpd, int track, int variant, int cached )
{
	const VariantRef *ref = &d->refs[track][variant];
	int np = xml_count( mpd, "Period" ), p, i;
	int64_t ts0 = 0, pto0 = 0, start0 = 0, end_ms = 0;
	HLS_MEDIA *m;

	(void)cached;
	m = generate_at( d, mpd, 0, ref->aset, ref->rep, &ts0, &pto0 );
	if( !m || np <= 1 )
		return m;
	if( !ref->later || ts0 <= 0 || period_times( mpd, 0, &start0, NULL ) < 0 ) {
		d->why = "several periods that cannot be joined";
		goto fail;
	}
	if( d->verify && m->nb_maps && !timescale_ok( d, &m->maps[0], ts0 ) ) {
		d->why = "the time scale of the manifest is not the one of the media";
		goto fail;
	}
	for( p = 1; p < np; p++ ) {
		int64_t ts = 0, pto = 0, start, shift_ms, shift_ticks;
		HLS_MEDIA *mp = generate_at( d, mpd, p, ref->later[p - 1].aset, ref->later[p - 1].rep, &ts, &pto );
		HLS_SEGMENT *grown;

		if( !mp || ts != ts0 || period_times( mpd, p, &start, NULL ) < 0 || mp->nb_maps != m->nb_maps ) {
			d->why = "periods that do not match";
			hls_media_free( mp );
			goto fail;
		}
		if( d->verify && m->nb_maps && !same_init( d, &m->maps[0], &mp->maps[0] ) ) {
			d->why = "periods with different initialization segments";
			hls_media_free( mp );
			goto fail;
		}
		shift_ms = start - start0;
		shift_ticks = pto0 - pto + (int64_t)((double)shift_ms * (double)ts0 / 1000.0 + 0.5);
		if( m->nb_segments + mp->nb_segments > MAX_SEGMENTS ||
				!(grown = realloc( m->segments, (size_t)(m->nb_segments + mp->nb_segments) * sizeof(*grown) )) ) {
			hls_media_free( mp );
			goto fail;
		}
		m->segments = grown;
		for( i = 0; i < mp->nb_segments; i++ ) {
			HLS_SEGMENT *seg = &m->segments[m->nb_segments++];
			*seg = mp->segments[i];
			seg->time_ms += shift_ms;
			seg->ts_shift = shift_ticks;
			seg->map = m->nb_maps ? 0 : -1;
			if( seg->duration_ms > m->target_ms )
				m->target_ms = seg->duration_ms;
		}
		mp->nb_segments = 0;            // the addresses are the media's now
		hls_media_free( mp );
	}
	// numbered one after the other, as the numbers of the periods start over
	for( i = 0; i < m->nb_segments; i++ ) {
		int64_t end = m->segments[i].time_ms + m->segments[i].duration_ms;
		m->segments[i].seq = i;
		if( end > end_ms )
			end_ms = end;
	}
	m->first_seq = 0;
	m->total_ms = end_ms - m->segments[0].time_ms;
	return m;
fail:
	hls_media_free( m );
	return NULL;
}

// ---------------------------------------------------------------- manifest

static HLS_MEDIA *dash_load( STREAM_MANIFEST *sm, int track, int variant, int force )
{
	Dash *d = sm->priv;
	HLS_MEDIA *media;

	pthread_mutex_lock( &d->mutex );
	if( sm->live && mono_ms() - d->loaded >= (force ? (d->progressive ? 200 : 1000) : d->update_ms) ) {
		size_t size;
		char *final_url = NULL;
		uint8_t *text = hls_http_get( d->io.http, d->io.interrupt, d->io.opaque, d->url, -1, -1, MAX_MPD_BYTES, &size, &final_url );
		if( text ) {
			XmlNode *root = xml_parse( (char *)text );
			if( root && !strcmp( root->name, "MPD" ) ) {
				xml_free( d->root );
				d->root = root;
				d->loaded = mono_ms();
				if( !d->clock_synced || mono_ms() - d->clock_synced >= CLOCK_RESYNC_MS || !strstr( (char *)text, "http-" ) )
					sync_clock( d );
				if( final_url ) {
					free( d->url );
					d->url = final_url;
					final_url = NULL;
				}
			} else
				xml_free( root );
			av_free( text );
		}
		free( final_url );
	}
	media = variant >= 0 && variant < d->nb_refs[track] ? generate( d, d->root, track, variant, 0 ) : NULL;
	if( media )
		d->progressive = media->progressive;
	pthread_mutex_unlock( &d->mutex );
	return media;
}

static uint32_t be32( const uint8_t *p )
{
	return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

// Adds the shift of a segment to the tfdt of its fragments: the timestamps of the later periods go on where the
// ones before stop. -1 when there is no tfdt to change.
static int dash_filter( STREAM_MANIFEST *sm, int track, int variant, const HLS_SEGMENT *segment, uint8_t **data, size_t *size )
{
	uint8_t *buf = *data;
	size_t n = *size, off = 0;
	int changed = 0;

	(void)sm; (void)track; (void)variant;
	if( !segment->ts_shift )
		return 0;
	while( off + 8 <= n ) {
		uint64_t sz = be32( buf + off );
		size_t header = 8, p;

		if( sz == 1 && off + 16 <= n ) {
			sz = ((uint64_t)be32( buf + off + 8 ) << 32) | be32( buf + off + 12 );
			header = 16;
		} else if( sz == 0 )
			sz = n - off;
		if( sz < header || sz > n - off )
			return -1;
		if( !memcmp( buf + off + 4, "moof", 4 ) ) {
			for( p = off + header; p + 8 <= off + sz; ) {
				uint32_t tsz = be32( buf + p );
				size_t q;
				if( tsz < 8 || tsz > off + sz - p )
					return -1;
				if( !memcmp( buf + p + 4, "traf", 4 ) ) {
					for( q = p + 8; q + 8 <= p + tsz; ) {
						uint32_t bsz = be32( buf + q );
						if( bsz < 8 || bsz > p + tsz - q )
							return -1;
						if( !memcmp( buf + q + 4, "tfdt", 4 ) && bsz >= 16 ) {
							if( buf[q + 8] == 1 && bsz >= 20 ) {
								int64_t t = (int64_t)(((uint64_t)be32( buf + q + 12 ) << 32) | be32( buf + q + 16 )) + segment->ts_shift;
								if( t < 0 )
									return -1;
								buf[q + 12] = t >> 56; buf[q + 13] = t >> 48; buf[q + 14] = t >> 40; buf[q + 15] = t >> 32;
								buf[q + 16] = t >> 24; buf[q + 17] = t >> 16; buf[q + 18] = t >> 8; buf[q + 19] = t;
								changed = 1;
							} else if( buf[q + 8] == 0 ) {
								int64_t t = (int64_t)be32( buf + q + 12 ) + segment->ts_shift;
								if( t < 0 || t > 0xffffffffLL )
									return -1;
								buf[q + 12] = t >> 24; buf[q + 13] = t >> 16; buf[q + 14] = t >> 8; buf[q + 15] = t;
								changed = 1;
							}
						}
						q += bsz;
					}
				}
				p += tsz;
			}
		}
		off += sz;
	}
	return changed ? 0 : -1;
}

static void dash_destroy( STREAM_MANIFEST *sm )
{
	Dash *d = sm->priv;
	int i;

	if( !d )
		return;
	for( i = 0; i < MANIFEST_TRACKS; i++ ) {
		int k;
		for( k = 0; d->refs[i] && k < d->nb_refs[i]; k++ )
			free( d->refs[i][k].later );
		free( d->refs[i] );
	}
	xml_free( d->root );
	free( d->audio_language );
	free( d->audio_title );
	for( int k = 0; k < d->nb_choices; k++ ) {
		free( d->choices[k].language );
		free( d->choices[k].name );
	}
	free( d->url );
	pthread_mutex_destroy( &d->mutex );
	free( d );
}

static int family( const char *codecs )
{
	if( !codecs )
		return 0;
	if( strstr( codecs, "avc1" ) || strstr( codecs, "avc3" ) )
		return 1;
	if( strstr( codecs, "hvc1" ) || strstr( codecs, "hev1" ) )
		return 2;
	return -1;
}

static const char *aset_type( const XmlNode *as )
{
	const char *t = xml_attr( as, "contentType" ), *m = xml_attr( as, "mimeType" );
	const XmlNode *r;
	if( t )
		return t;
	if( !m && (r = xml_child( as, "Representation" )) )
		m = xml_attr( r, "mimeType" );
	if( !m )
		return "";
	if( !strncmp( m, "video/", 6 ) )
		return "video";
	if( !strncmp( m, "audio/", 6 ) )
		return "audio";
	return "other";
}

static const char *aset_mime( const XmlNode *as )
{
	const char *m = xml_attr( as, "mimeType" );
	const XmlNode *r = xml_child( as, "Representation" );
	return m ? m : xml_attr( r, "mimeType" );
}

static int protected_set( const XmlNode *as )
{
	int i;
	if( xml_child( as, "ContentProtection" ) )
		return 1;
	for( i = 0; i < as->nb_children; i++ ) {
		if( !strcmp( as->children[i]->name, "Representation" ) && xml_child( as->children[i], "ContentProtection" ) )
			return 1;
	}
	return 0;
}

static const char *rep_codecs( const XmlNode *as, const XmlNode *rep )
{
	const char *c = xml_attr( rep, "codecs" );
	return c ? c : xml_attr( as, "codecs" );
}

// Score of an adaptation set of a kind: higher is better, <0 unusable
static int score_set( const XmlNode *as, int audio )
{
	const char *mime = aset_mime( as );
	const XmlNode *rep0 = xml_child( as, "Representation" );
	const char *codecs = rep0 ? rep_codecs( as, rep0 ) : NULL;

	if( !rep0 || (mime && strcmp( mime, audio ? "audio/mp4" : "video/mp4" )) )
		return -1;
	if( audio )
		return codecs && strstr( codecs, "mp4a" ) ? 2 : 1;
	return family( codecs ) == 1 ? 3 : family( codecs ) == 2 ? 2 : -1;
}

// The extension of an address, without the query, lower case in ext
static int url_ext( const char *url, char *ext, size_t size )
{
	const char *query = strpbrk( url, "?#" );
	size_t len = query ? (size_t)(query - url) : strlen( url ), i;
	const char *dot;

	for( dot = url + len; dot > url && dot[-1] != '.' && dot[-1] != '/'; dot-- )
		;
	if( dot <= url || dot[-1] != '.' || (size_t)(url + len - dot) >= size )
		return 0;
	for( i = 0; dot + i < url + len; i++ )
		ext[i] = tolower( (unsigned char)dot[i] );
	ext[i] = 0;
	return 1;
}

static int text_file_ext( const char *ext )
{
	return !strcmp( ext, "vtt" ) || !strcmp( ext, "ttml" ) || !strcmp( ext, "xml" ) || !strcmp( ext, "dfxp" );
}

// The text sets the player can show as subtitles: one file (WebVTT or TTML in a BaseURL), or segments (MP4
// with wvtt or stpp samples, or TTML files) of a static presentation
static void dash_text_sources( Dash *d, const XmlNode *period, STREAM_MANIFEST *sm )
{
	int i, n = xml_count( period, "AdaptationSet" );

	for( i = 0; i < n && sm->nb_subs < 16; i++ ) {
		const XmlNode *as = xml_child_at( period, "AdaptationSet", i ), *rep, *bu, *label;
		const char *mime, *lang, *codecs;
		char *base, ext[8];
		int level, segmented, k;
		const XmlNode *levels[4];
		SUB_SOURCE sub;

		rep = xml_child( as, "Representation" );
		if( !rep )
			continue;
		mime = xml_attr( rep, "mimeType" ) ? xml_attr( rep, "mimeType" ) : xml_attr( as, "mimeType" );
		codecs = rep_codecs( as, rep );
		if( strcmp( aset_type( as ), "text" ) && !(mime && (!strncmp( mime, "text/", 5 ) || !strcmp( mime, "application/ttml+xml" ))) &&
				!(codecs && (!strncmp( codecs, "wvtt", 4 ) || !strncmp( codecs, "stpp", 4 ))) )
			continue;
		if( protected_set( as ) )
			continue;
		segmented = xml_child( rep, "SegmentTemplate" ) || xml_child( as, "SegmentTemplate" ) || xml_child( rep, "SegmentList" ) ||
				xml_child( as, "SegmentList" );
		if( !segmented && (xml_child( rep, "SegmentBase" ) || !xml_child( rep, "BaseURL" )) )
			continue;
		memset( &sub, 0, sizeof(sub) );
		if( segmented ) {
			HLS_MEDIA *m;
			int ok = 1;

			if( codecs && strncmp( codecs, "wvtt", 4 ) && strncmp( codecs, "stpp", 4 ) )
				continue;
			m = generate_at( d, d->root, 0, i, 0, NULL, NULL );
			if( !m )
				continue;
			// only the segments of a presentation that is complete, each a whole file
			if( !m->ended || m->nb_segments <= 0 || m->nb_segments > 4000 || m->nb_maps > 1 )
				ok = 0;
			for( k = 0; ok && k < m->nb_segments; k++ )
				ok = m->segments[k].file.url && m->segments[k].file.offset < 0 && m->segments[k].map <= 0;
			if( ok && m->nb_maps == 1 )
				ok = m->maps[0].url && m->maps[0].offset < 0;
			if( ok ) {
				sub.segments = calloc( m->nb_segments, sizeof(*sub.segments) );
				ok = sub.segments != NULL;
			}
			if( ok ) {
				sub.init = m->nb_maps ? strdup( m->maps[0].url ) : NULL;
				for( k = 0; k < m->nb_segments; k++ ) {
					sub.segments[k] = strdup( m->segments[k].file.url );
					if( !sub.segments[k] ) {
						ok = 0;
						break;
					}
					sub.nb_segments = k + 1;
				}
			}
			hls_media_free( m );
			if( !ok || !sub.nb_segments ) {
				for( k = 0; k < sub.nb_segments; k++ )
					free( sub.segments[k] );
				free( sub.segments );
				free( sub.init );
				continue;
			}
			sub.url = strdup( sub.segments[0] );
		} else {
			levels[0] = d->root;
			levels[1] = period;
			levels[2] = as;
			levels[3] = rep;
			base = strdup( d->url );
			for( level = 0; base && level < 4; level++ ) {
				bu = xml_child( levels[level], "BaseURL" );
				if( bu && bu->text ) {
					char *r = hls_resolve_url( base, bu->text );
					free( base );
					base = r;
				}
			}
			if( !base )
				continue;
			if( !url_ext( base, ext, sizeof(ext) ) || !text_file_ext( ext ) ) {
				free( base );
				continue;
			}
			sub.url = base;
		}
		{
			SUB_SOURCE *grown = realloc( sm->subs, (sm->nb_subs + 1) * sizeof(*grown) );
			if( !grown || !sub.url ) {
				free( sub.url );
				for( k = 0; k < sub.nb_segments; k++ )
					free( sub.segments[k] );
				free( sub.segments );
				free( sub.init );
				break;
			}
			sm->subs = grown;
			lang = xml_attr( as, "lang" );
			label = xml_child( as, "Label" );
			sub.language = lang ? strdup( lang ) : NULL;
			sub.title = label && label->text ? strdup( label->text ) : NULL;
			sm->subs[sm->nb_subs++] = sub;
		}
	}
}

// What decides whether audio can be switched to while it plays: the codec, the sampling rate and the channels
static void audio_key( const XmlNode *as, char *out, size_t size )
{
	const XmlNode *rep = xml_child( as, "Representation" );
	const XmlNode *channels = rep ? xml_child( rep, "AudioChannelConfiguration" ) : NULL;
	const char *codecs = rep ? rep_codecs( as, rep ) : NULL, *value;

	if( !channels )
		channels = xml_child( as, "AudioChannelConfiguration" );
	value = channels ? xml_attr( channels, "value" ) : NULL;
	snprintf( out, size, "%s|%lld|%s", codecs ? codecs : "", rep ? (long long)attr_int( rep, "audioSamplingRate", attr_int( as, "audioSamplingRate", 0 ) ) : 0,
		value ? value : "" );
}

static int build_track( Dash *d, const XmlNode *period, int audio, int track, HLS_MASTER **out, const char **why )
{
	int i, best = -1, best_score = -1, n = xml_count( period, "AdaptationSet" );
	const XmlNode *as;
	HLS_MASTER *m;
	int nreps;

	int slot_set[MAX_AUDIO_LANGS], slot_score[MAX_AUDIO_LANGS], nb_slots = 0;
	const char *slot_lang[MAX_AUDIO_LANGS];

	for( i = 0; i < n; i++ ) {
		as = xml_child_at( period, "AdaptationSet", i );
		if( strcmp( aset_type( as ), audio ? "audio" : "video" ) )
			continue;
		if( protected_set( as ) ) {
			*why = "encrypted";
			return -1;
		}
		if( audio ) {
			// one track per language, the best of its adaptation sets
			const char *lang = xml_attr( as, "lang" );
			int score = score_set( as, 1 ), k;

			if( score < 0 )
				continue;
			for( k = 0; k < nb_slots; k++ ) {
				if( !strcmp( slot_lang[k], lang ? lang : "" ) )
					break;
			}
			if( k == nb_slots ) {
				if( nb_slots == MAX_AUDIO_LANGS )
					continue;
				slot_lang[k] = lang ? lang : "";
				slot_score[k] = -1;
				nb_slots++;
			}
			if( score > slot_score[k] ) {
				slot_score[k] = score;
				slot_set[k] = i;
			}
		} else if( score_set( as, 0 ) > best_score ) {
			best_score = score_set( as, 0 );
			best = i;
		}
	}
	if( audio && nb_slots ) {
		int pick = d->audio_track > 0 && d->audio_track <= nb_slots ? d->audio_track - 1 : 0;
		const char *lang;
		const XmlNode *label;

		int k;

		for( k = 0; k < d->nb_choices; k++ ) {
			free( d->choices[k].language );
			free( d->choices[k].name );
		}
		memset( d->choices, 0, sizeof(d->choices) );
		for( k = 0; k < nb_slots; k++ ) {
			const XmlNode *slot = xml_child_at( period, "AdaptationSet", slot_set[k] );
			const char *slot_language = xml_attr( slot, "lang" );
			const XmlNode *slot_label = xml_child( slot, "Label" );

			d->choices[k].language = slot_language ? strdup( slot_language ) : NULL;
			d->choices[k].name = slot_label && slot_label->text ? strdup( slot_label->text ) : NULL;
		}
		d->nb_choices = nb_slots;
		d->active_choice = pick + 1;
		{
			char ref[160], other[160];
			audio_key( xml_child_at( period, "AdaptationSet", slot_set[pick] ), ref, sizeof(ref) );
			for( k = 0; k < nb_slots; k++ ) {
				audio_key( xml_child_at( period, "AdaptationSet", slot_set[k] ), other, sizeof(other) );
				d->choices[k].compatible = !strcmp( ref, other );
			}
		}
		best = slot_set[pick];
		as = xml_child_at( period, "AdaptationSet", best );
		lang = xml_attr( as, "lang" );
		label = xml_child( as, "Label" );
		free( d->audio_language );
		free( d->audio_title );
		d->audio_language = lang ? strdup( lang ) : NULL;
		d->audio_title = label && label->text ? strdup( label->text ) : NULL;
	}
	if( best < 0 ) {
		*out = NULL;
		return 0;
	}
	as = xml_child_at( period, "AdaptationSet", best );
	nreps = xml_count( as, "Representation" );
	m = calloc( 1, sizeof(*m) );
	d->refs[track] = calloc( nreps ? nreps : 1, sizeof(VariantRef) );
	if( !m || !d->refs[track] ) {
		free( m );
		return -1;
	}
	m->variants = calloc( nreps, sizeof(*m->variants) );
	if( !m->variants ) {
		free( m );
		return -1;
	}
	for( i = 0; i < nreps; i++ ) {
		const XmlNode *rep = xml_child_at( as, "Representation", i );
		HLS_VARIANT *v = &m->variants[m->nb_variants];
		const char *codecs = rep_codecs( as, rep );
		const char *id = xml_attr( rep, "id" );
		char name[96];
		if( !attr_int( rep, "bandwidth", 0 ) || (!audio && family( codecs ) < 0) )
			continue;
		snprintf( name, sizeof(name), "dash:%d:%d:%s", track, i, id ? id : "" );
		v->url = strdup( name );
		v->bandwidth = attr_int( rep, "bandwidth", 0 );
		v->width = (int)attr_int( rep, "width", attr_int( as, "width", attr_int( as, "maxWidth", 0 ) ) );
		v->height = (int)attr_int( rep, "height", attr_int( as, "height", attr_int( as, "maxHeight", 0 ) ) );
		v->codecs = codecs ? strdup( codecs ) : NULL;
		d->refs[track][m->nb_variants].aset = best;
		d->refs[track][m->nb_variants].rep = i;
		m->nb_variants++;
	}
	d->nb_refs[track] = m->nb_variants;
	if( !m->nb_variants ) {
		hls_master_free( m );
		*why = "no usable representation";
		return -1;
	}
	*out = m;
	return 0;
}

// The width and height a representation says it has
static void rep_size( const XmlNode *as, const XmlNode *rep, int *w, int *h )
{
	*w = (int)attr_int( rep, "width", attr_int( as, "width", attr_int( as, "maxWidth", 0 ) ) );
	*h = (int)attr_int( rep, "height", attr_int( as, "height", attr_int( as, "maxHeight", 0 ) ) );
}

// The adaptation set of a period that goes with set `first` of the first period: the best of its kind, and for audio of
// the same language. -1 when there is none, -2 when it is encrypted.
static int match_set( const XmlNode *period, const XmlNode *first, int audio )
{
	int i, n = xml_count( period, "AdaptationSet" ), best = -1, best_score = -1;
	const char *lang = xml_attr( first, "lang" );

	for( i = 0; i < n; i++ ) {
		const XmlNode *as = xml_child_at( period, "AdaptationSet", i );
		const char *l = xml_attr( as, "lang" );
		int score;

		if( strcmp( aset_type( as ), audio ? "audio" : "video" ) )
			continue;
		if( protected_set( as ) )
			return -2;
		if( audio && strcmp( l ? l : "", lang ? lang : "" ) )
			continue;
		score = score_set( as, audio );
		if( score > best_score ) {
			best_score = score;
			best = i;
		}
	}
	return best;
}

// The representation of `as` that is rep `rep0` (number index0) of `as0` in another period: the same id, else the same
// place, with the same codecs and size. -1 when there is none.
static int match_rep( const XmlNode *as0, const XmlNode *rep0, int index0, const XmlNode *as )
{
	const char *id0 = xml_attr( rep0, "id"), *c0 = rep_codecs( as0, rep0 );
	int i, n = xml_count( as, "Representation"), w0, h0;

	rep_size( as0, rep0, &w0, &h0 );
	for( i = 0; i < n; i++ ) {
		const XmlNode *rep = xml_child_at( as, "Representation", i );
		const char *id = xml_attr( rep, "id" ), *c = rep_codecs( as, rep );
		int w, h;

		if( id0 && id ? strcmp( id0, id ) : i != index0 )
			continue;
		rep_size( as, rep, &w, &h );
		if( (c0 || c) && (!c0 || !c || strcmp( c0, c )) )
			return -1;
		return w == w0 && h == h0 ? i : -1;
	}
	return -1;
}

// Drops the variants of a track that keep[] says not to keep
static void keep_variants( Dash *d, HLS_MASTER *m, int track, const char *keep )
{
	int k, j = 0;

	for( k = 0; k < m->nb_variants; k++ ) {
		if( keep[k] ) {
			m->variants[j] = m->variants[k];
			d->refs[track][j] = d->refs[track][k];
			j++;
		} else {
			free( m->variants[k].url );
			free( m->variants[k].codecs );
			free( d->refs[track][k].later );
		}
	}
	m->nb_variants = j;
	d->nb_refs[track] = j;
}

// Several periods: each variant of the first one has to be there in all the others, alike
static int match_periods( Dash *d, STREAM_MANIFEST *sm, const char **why )
{
	int np = xml_count( d->root, "Period" ), track, k, p;

	for( track = 0; track < MANIFEST_TRACKS; track++ ) {
		HLS_MASTER *m = sm->tracks[track];
		const XmlNode *as0;
		char *keep;
		int *sets;

		if( !m )
			continue;
		as0 = xml_child_at( xml_child( d->root, "Period" ), "AdaptationSet", d->refs[track][0].aset );
		sets = calloc( np, sizeof(*sets) );
		keep = calloc( m->nb_variants, 1 );
		if( !sets || !keep ) {
			free( sets );
			free( keep );
			*why = "error";
			return -1;
		}
		for( p = 1; p < np; p++ ) {
			sets[p] = match_set( xml_child_at( d->root, "Period", p ), as0, track == MANIFEST_AUDIO );
			if( sets[p] == -2 )
				*why = "encrypted";
		}
		for( k = 0; k < m->nb_variants; k++ ) {
			VariantRef *ref = &d->refs[track][k];
			const XmlNode *rep0 = xml_child_at( xml_child_at( xml_child( d->root, "Period" ), "AdaptationSet", ref->aset ), "Representation", ref->rep );

			ref->later = calloc( np - 1, sizeof(*ref->later) );
			keep[k] = ref->later != NULL;
			for( p = 1; p < np && keep[k]; p++ ) {
				const XmlNode *as = sets[p] >= 0 ? xml_child_at( xml_child_at( d->root, "Period", p ), "AdaptationSet", sets[p] ) : NULL;
				int rep = as ? match_rep( as0, rep0, ref->rep, as ) : -1;

				if( rep < 0 )
					keep[k] = 0;
				else {
					ref->later[p - 1].aset = sets[p];
					ref->later[p - 1].rep = rep;
				}
			}
		}
		keep_variants( d, m, track, keep );
		free( sets );
		free( keep );
		if( !m->nb_variants ) {
			if( !strcmp( *why, "error" ) )
				*why = "periods that do not match";
			return -1;
		}
	}
	return 0;
}

STREAM_MANIFEST *dash_open( const char *url, const STREAM_MANIFEST_IO *io, const char **why_not )
{
	STREAM_MANIFEST *sm = calloc( 1, sizeof(*sm) );
	Dash *d = calloc( 1, sizeof(*d) );
	size_t size;
	char *final_url = NULL;
	uint8_t *text;
	const XmlNode *period;
	const char *why = "error", *type, *upd;
	int i;

	if( !sm || !d ) {
		free( sm );
		free( d );
		return NULL;
	}
	sm->priv = d;
	sm->load = dash_load;
	sm->filter = dash_filter;
	sm->destroy = dash_destroy;
	d->io = *io;
	d->audio_track = io->audio_track;
	pthread_mutex_init( &d->mutex, NULL );
	text = hls_http_get( io->http, io->interrupt, io->opaque, url, -1, -1, MAX_MPD_BYTES, &size, &final_url );
	if( !text )
		goto fail;
	d->url = final_url ? final_url : strdup( url );
	d->root = xml_parse( (char *)text );
	av_free( text );
	if( !d->root || strcmp( d->root->name, "MPD" ) )
		goto fail;
	period = xml_child( d->root, "Period" );
	type = xml_attr( d->root, "type" );
	sm->live = type && !strcmp( type, "dynamic" );
	if( !period || (xml_count( d->root, "Period" ) > 1 && sm->live) ) {
		why = period ? "several periods in a live stream" : "no period";
		goto fail;
	}
	upd = xml_attr( d->root, "minimumUpdatePeriod" );
	d->update_ms = upd && parse_duration( upd ) > 0 ? (int)parse_duration( upd ) : DEFAULT_UPDATE_MS;
	if( d->update_ms < 1000 )
		d->update_ms = 1000;
	d->loaded = mono_ms();
	if( sm->live )
		sync_clock( d );
	if( build_track( d, period, 0, MANIFEST_VIDEO, &sm->tracks[MANIFEST_VIDEO], &why ) < 0 ||
			build_track( d, period, 1, MANIFEST_AUDIO, &sm->tracks[MANIFEST_AUDIO], &why ) < 0 )
		goto fail;
	if( !sm->tracks[MANIFEST_VIDEO] && !sm->tracks[MANIFEST_AUDIO] ) {
		why = "no usable video or audio";
		goto fail;
	}
	if( xml_count( d->root, "Period" ) > 1 && match_periods( d, sm, &why ) < 0 )
		goto fail;
	// every variant is checked now so that what cannot be played is known before playback starts
	for( i = 0; i < MANIFEST_TRACKS; i++ ) {
		if( !sm->tracks[i] )
			continue;
		if( xml_count( d->root, "Period" ) > 1 ) {
			// the periods have to be joinable, for each variant: the ones that are not are left out
			HLS_MASTER *m = sm->tracks[i];
			char *keep = calloc( m->nb_variants, 1 );
			int k;

			if( !keep )
				goto fail;
			d->verify = 1;
			for( k = 0; k < m->nb_variants; k++ ) {
				HLS_MEDIA *probe = dash_load( sm, i, k, 0 );
				keep[k] = probe != NULL;
				hls_media_free( probe );
			}
			d->verify = 0;
			keep_variants( d, m, i, keep );
			free( keep );
			if( !m->nb_variants ) {
				why = d->why ? d->why : "unsupported segment addressing";
				goto fail;
			}
		} else {
			HLS_MEDIA *probe = dash_load( sm, i, sm->tracks[i]->nb_variants - 1, 0 );
			if( !probe ) {
				why = "unsupported segment addressing";
				goto fail;
			}
			hls_media_free( probe );
		}
	}
	if( xml_count( d->root, "Period" ) == 1 )
		dash_text_sources( d, period, sm );
	sm->audio_language = d->audio_language ? strdup( d->audio_language ) : NULL;
	sm->audio_title = d->audio_title ? strdup( d->audio_title ) : NULL;
	// the choices go to the manifest, which frees them
	sm->audio_choices = calloc( d->nb_choices ? d->nb_choices : 1, sizeof(*sm->audio_choices) );
	if( sm->audio_choices ) {
		memcpy( sm->audio_choices, d->choices, d->nb_choices * sizeof(*sm->audio_choices) );
		sm->nb_audio_choices = d->nb_choices;
		sm->audio_active = d->active_choice;
		d->nb_choices = 0;
	}
	return sm;
fail:
	if( why_not )
		*why_not = why;
	stream_manifest_free( sm );
	return NULL;
}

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
#include <stdint.h>
#include <string.h>
#include <strings.h>

#include <libavutil/mem.h>

#include "athread.h"
#include "adaptive_fetch.h"
#include "hls_playlist.h"
#include "sub_text.h"
#include "manifest_subtitles.h"
#include "xml_tree.h"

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
	uint32_t        timescale;    // MP4 fragments without an initialization section (Smooth Streaming): TTML, in this time scale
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
static int vtt_parse( SUB_TRACK *t, const char *text )
{
	const char *p = text, *end;
	int64_t shift = 0;
	int absolute = 0, count = 0;
	size_t cap = 0, len;
	char *payload = NULL, *settings = NULL;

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

// ---------------------------------------------------------------- TTML (IMSC): as the cues of a WebVTT file

// A cue of a text track: the text and settings of a WebVTT cue
typedef void (*SUB_CUE_FN)( void *ctx, int64_t start_ms, int64_t end_ms, const char *text, const char *settings );

enum { V_TOP, V_MIDDLE, V_BOTTOM };
enum { H_LEFT, H_CENTER, H_RIGHT };

typedef struct {
	int bold, italic, underline;
	int color;                      // 0xBBGGRR, -1 for the colour of the style of the subtitle
} Fmt;

typedef struct {
	SUB_CUE_FN fn;
	void      *ctx;
	int        count;
	double     tick_rate;           // ticks per second
	double     frame_rate;          // frames per second
	const XmlNode **styles;         // elements of styling with an id
	int        nb_styles;
	const XmlNode **regions;
	int        nb_regions;
} Ttml;

typedef struct {
	Fmt fmt;
	int align;                      // -1 not given, else H_LEFT, H_CENTER, H_RIGHT
} Sty;

static const XmlNode *by_id( const XmlNode **list, int n, const char *id, size_t len )
{
	int i;

	for( i = 0; i < n; i++ ) {
		const char *v = xml_attr( list[i], "id" );

		if( v && strlen( v ) == len && !strncmp( v, id, len ) )
			return list[i];
	}
	return NULL;
}

static void collect( Ttml *t, const XmlNode *n, int depth )
{
	int i;

	if( depth > 8 )
		return;
	if( (!strcmp( n->name, "style" ) || !strcmp( n->name, "region" )) && xml_attr( n, "id" ) ) {
		const XmlNode ***list = n->name[0] == 's' ? &t->styles : &t->regions;
		int *count = n->name[0] == 's' ? &t->nb_styles : &t->nb_regions;
		const XmlNode **grown = realloc( (void *)*list, (*count + 1) * sizeof(**list) );

		if( grown ) {
			*list = grown;
			grown[(*count)++] = n;
		}
	}
	if( !strcmp( n->name, "body" ) )
		return;
	for( i = 0; i < n->nb_children; i++ ) {
		if( strcmp( n->children[i]->name, "#text" ) )
			collect( t, n->children[i], depth + 1 );
	}
}

static void apply_attrs( Sty *s, const XmlNode *n )
{
	const char *v;

	if( (v = xml_attr( n, "color" )) && sub_color_bgr( v ) >= 0 )
		s->fmt.color = sub_color_bgr( v );
	if( (v = xml_attr( n, "fontStyle" )) )
		s->fmt.italic = !strcmp( v, "italic" ) || !strcmp( v, "oblique" );
	if( (v = xml_attr( n, "fontWeight" )) )
		s->fmt.bold = !strcmp( v, "bold" );
	if( (v = xml_attr( n, "textDecoration" )) ) {
		if( strstr( v, "noUnderline" ) || !strcmp( v, "none" ) )
			s->fmt.underline = 0;
		else if( strstr( v, "underline" ) )
			s->fmt.underline = 1;
	}
	if( (v = xml_attr( n, "textAlign" )) ) {
		if( !strcmp( v, "left" ) || !strcmp( v, "start" ) )
			s->align = H_LEFT;
		else if( !strcmp( v, "right" ) || !strcmp( v, "end" ) )
			s->align = H_RIGHT;
		else if( !strcmp( v, "center" ) )
			s->align = H_CENTER;
	}
}

// The styles an element refers to (style="a b"), then its own attributes
static void apply_element( const Ttml *t, Sty *s, const XmlNode *n, int depth )
{
	const char *refs = xml_attr( n, "style" );

	if( refs && depth < 4 ) {
		while( *refs ) {
			size_t l;
			const XmlNode *st;

			refs += strspn( refs, " \t\r\n" );
			l = strcspn( refs, " \t\r\n" );
			if( !l )
				break;
			st = by_id( t->styles, t->nb_styles, refs, l );
			if( st )
				apply_element( t, s, st, depth + 1 );
			refs += l;
		}
	}
	apply_attrs( s, n );
}

// A time of TTML in ms. Returns 0 when it cannot be read.
static int ttml_time( const Ttml *t, const char *s, int64_t *ms )
{
	char *end;
	double v;
	int h, m, colons = 0;
	const char *p;

	s += strspn( s, " \t\r\n" );
	for( p = s; *p && *p != '.' && *p != ' '; p++ )
		colons += *p == ':';
	if( colons >= 2 ) {
		double sec;
		int fr = 0;

		if( sscanf( s, "%d:%d:", &h, &m ) != 2 )
			return 0;
		p = strchr( strchr( s, ':' ) + 1, ':' ) + 1;
		sec = strtod( p, &end );
		if( end == p )
			return 0;
		if( colons == 3 && *end == ':' ) {
			fr = atoi( end + 1 );
			sec = (int)sec + fr / t->frame_rate;
		}
		*ms = (int64_t)((h * 3600.0 + m * 60.0 + sec) * 1000.0 + 0.5);
		return 1;
	}
	v = strtod( s, &end );
	if( end == s )
		return 0;
	if( !strncmp( end, "ms", 2 ) )
		*ms = (int64_t)(v + 0.5);
	else if( *end == 'h' )
		*ms = (int64_t)(v * 3600000.0 + 0.5);
	else if( *end == 'm' )
		*ms = (int64_t)(v * 60000.0 + 0.5);
	else if( *end == 's' )
		*ms = (int64_t)(v * 1000.0 + 0.5);
	else if( *end == 'f' )
		*ms = (int64_t)(v * 1000.0 / t->frame_rate + 0.5);
	else if( *end == 't' )
		*ms = (int64_t)(v * 1000.0 / t->tick_rate + 0.5);
	else
		return 0;
	return 1;
}

// "10% 80%" to two numbers; 0 when they are not percentages
static int two_percents( const char *s, double *a, double *b )
{
	char *end;

	if( !s )
		return 0;
	*a = strtod( s, &end );
	if( *end != '%' )
		return 0;
	s = end + 1;
	*b = strtod( s, &end );
	return end != s && *end == '%';
}

typedef struct {
	char  *s;
	size_t n, cap;
	int    err, line_start, pending_space;
} Text;

static void text_put( Text *t, const char *s, size_t len )
{
	if( t->err )
		return;
	if( t->n + len + 1 > t->cap ) {
		size_t cap = (t->n + len + 1) * 2;
		char *n = realloc( t->s, cap );

		if( !n ) {
			t->err = 1;
			return;
		}
		t->s = n;
		t->cap = cap;
	}
	memcpy( t->s + t->n, s, len );
	t->n += len;
	t->s[t->n] = 0;
}

#define TEXT_PUTS( t, s ) text_put( t, s, strlen( s ) )

// Text of a paragraph: whitespace collapsed, and what would be a tag, an entity or a block in WebVTT escaped
static void text_run( Text *t, const char *s )
{
	for( ; *s; s++ ) {
		if( *s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' ) {
			if( !t->line_start )
				t->pending_space = 1;
			continue;
		}
		if( t->pending_space ) {
			text_put( t, " ", 1 );
			t->pending_space = 0;
		}
		t->line_start = 0;
		if( *s == '<' )
			TEXT_PUTS( t, "&lt;" );
		else if( *s == '&' )
			TEXT_PUTS( t, "&amp;" );
		else if( *s == '>' )
			TEXT_PUTS( t, "&gt;" );
		else if( *s == '{' )
			TEXT_PUTS( t, "\xEF\xBD\x9B" );
		else if( *s == '}' )
			TEXT_PUTS( t, "\xEF\xBD\x9D" );
		else
			text_put( t, s, 1 );
	}
}

// What a style adds to the one it is inside: WebVTT tags, and the colour as an ASS block, which WebVTT has no tag for
// and the WebVTT parser leaves as it is
static void text_open( Text *t, const Fmt *from, const Fmt *to )
{
	char block[32];

	// a space before the style is not inside it
	if( t->pending_space && (to->bold != from->bold || to->italic != from->italic || to->underline != from->underline ||
			(to->color >= 0 && to->color != from->color)) ) {
		text_put( t, " ", 1 );
		t->pending_space = 0;
	}
	if( to->bold && !from->bold )
		TEXT_PUTS( t, "<b>" );
	if( to->italic && !from->italic )
		TEXT_PUTS( t, "<i>" );
	if( to->underline && !from->underline )
		TEXT_PUTS( t, "<u>" );
	if( to->color >= 0 && to->color != from->color ) {
		snprintf( block, sizeof(block), "{\\c&H%06X&}", to->color & 0xFFFFFF );
		TEXT_PUTS( t, block );
	}
}

static void text_close( Text *t, const Fmt *from, const Fmt *to )
{
	char block[32];

	if( to->color >= 0 && to->color != from->color ) {
		if( from->color >= 0 )
			snprintf( block, sizeof(block), "{\\c&H%06X&}", from->color & 0xFFFFFF );
		else
			snprintf( block, sizeof(block), "{\\c}" );
		TEXT_PUTS( t, block );
	}
	if( to->underline && !from->underline )
		TEXT_PUTS( t, "</u>" );
	if( to->italic && !from->italic )
		TEXT_PUTS( t, "</i>" );
	if( to->bold && !from->bold )
		TEXT_PUTS( t, "</b>" );
}

// An element of a paragraph (the paragraph itself, a span) with its style self, inside the style outer
static void text_element( const Ttml *t, Text *out, const XmlNode *n, const Sty *self, const Fmt *outer, int depth )
{
	int i;

	if( depth > 16 )
		return;
	text_open( out, outer, &self->fmt );
	for( i = 0; i < n->nb_children; i++ ) {
		const XmlNode *c = n->children[i];

		if( !strcmp( c->name, "#text" ) ) {
			text_run( out, c->text );
		} else if( !strcmp( c->name, "br" ) ) {
			out->pending_space = 0;
			text_put( out, "\n", 1 );
			out->line_start = 1;
		} else if( !strcmp( c->name, "span" ) || !strcmp( c->name, "a" ) ) {
			Sty s = *self;

			apply_element( t, &s, c, 0 );
			text_element( t, out, c, &s, &self->fmt, depth + 1 );
		}
	}
	text_close( out, outer, &self->fmt );
}

static int vertical_of( double percent )
{
	return percent < 33 ? V_TOP : percent < 66 ? V_MIDDLE : V_BOTTOM;
}

static void ttml_paragraph( Ttml *t, const XmlNode *p, const XmlNode *region, int64_t begin, int64_t end )
{
	Sty sty = { { 0, 0, 0, -1 }, -1 };
	const Fmt plain = { 0, 0, 0, -1 };
	Text out = { NULL, 0, 0, 0, 1, 0 };
	int vertical = V_BOTTOM, horizontal = H_CENTER;
	char settings[48];

	if( region )
		apply_element( t, &sty, region, 0 );
	apply_element( t, &sty, p, 0 );
	text_element( t, &out, p, &sty, &plain, 0 );
	if( out.err || !out.n ) {
		free( out.s );
		return;
	}
	// the place: from the region, the alignment of the text from the paragraph
	if( region ) {
		double ox, oy, ew, eh;
		const char *display = xml_attr( region, "displayAlign" );
		int origin = two_percents( xml_attr( region, "origin" ), &ox, &oy );
		int extent = two_percents( xml_attr( region, "extent" ), &ew, &eh );

		if( origin ) {
			double y = oy;

			if( extent && display && !strcmp( display, "after" ) )
				y += eh;
			else if( extent && display && !strcmp( display, "center" ) )
				y += eh / 2;
			vertical = vertical_of( y );
			if( sty.align < 0 ) {
				double x = ox + (extent ? ew / 2 : 0);

				horizontal = x < 33 ? H_LEFT : x > 66 ? H_RIGHT : H_CENTER;
			}
		} else if( display ) {
			vertical = !strcmp( display, "before" ) ? V_TOP : !strcmp( display, "center" ) ? V_MIDDLE : V_BOTTOM;
		}
	}
	if( sty.align >= 0 )
		horizontal = sty.align;
	// as the settings of a WebVTT cue
	snprintf( settings, sizeof(settings), "%s%s%s", vertical == V_TOP ? "line:0% " : vertical == V_MIDDLE ? "line:50% " : "",
			horizontal == H_LEFT ? "align:start" : horizontal == H_RIGHT ? "align:end" : "",
			"" );
	{
		size_t l = strlen( settings );

		while( l && settings[l - 1] == ' ' )
			settings[--l] = 0;
	}
	t->fn( t->ctx, begin, end, out.s, settings[0] ? settings : NULL );
	t->count++;
	free( out.s );
}

static void ttml_walk( Ttml *t, const XmlNode *n, const XmlNode *region, int64_t pbegin, int64_t pend, int depth )
{
	int i;

	if( depth > 16 )
		return;
	for( i = 0; i < n->nb_children; i++ ) {
		const XmlNode *c = n->children[i];
		const char *a;
		int64_t v, begin = pbegin, end = pend;
		const XmlNode *reg = region;

		if( !strcmp( c->name, "#text" ) || !strcmp( c->name, "head" ) )
			continue;
		if( strcmp( c->name, "body" ) && strcmp( c->name, "div" ) && strcmp( c->name, "p" ) )
			continue;
		if( (a = xml_attr( c, "region" )) )
			reg = by_id( t->regions, t->nb_regions, a, strlen( a ) );
		if( (a = xml_attr( c, "begin" )) && ttml_time( t, a, &v ) )
			begin = pbegin + v;
		if( (a = xml_attr( c, "end" )) && ttml_time( t, a, &v ) )
			end = pbegin + v;
		else if( (a = xml_attr( c, "dur" )) && ttml_time( t, a, &v ) )
			end = begin + v;
		if( pend >= 0 && (end < 0 || end > pend) )
			end = pend;
		if( !strcmp( c->name, "p" ) ) {
			if( end > begin )
				ttml_paragraph( t, c, reg, begin, end );
		} else {
			ttml_walk( t, c, reg, begin, end, depth + 1 );
		}
	}
}

static int ttml_parse( const char *xml, SUB_CUE_FN fn, void *ctx )
{
	Ttml t;
	XmlNode *root;
	const char *v;
	double rate = 0;

	if( !xml )
		return -1;
	xml += strspn( xml, " \t\r\n" );
	if( !strncmp( xml, "\xEF\xBB\xBF", 3 ) )
		xml += 3;
	if( *xml != '<' )
		return -1;
	root = xml_parse_mixed( xml );
	if( !root )
		return -1;
	if( strcmp( root->name, "tt" ) ) {
		xml_free( root );
		return -1;
	}
	memset( &t, 0, sizeof(t) );
	t.fn = fn;
	t.ctx = ctx;
	t.frame_rate = 30;
	if( (v = xml_attr( root, "frameRate" )) && atof( v ) > 0 )
		t.frame_rate = rate = atof( v );
	if( (v = xml_attr( root, "frameRateMultiplier" )) ) {
		double num, den;

		if( sscanf( v, "%lf %lf", &num, &den ) == 2 && num > 0 && den > 0 )
			t.frame_rate *= num / den;
	}
	t.tick_rate = 1;
	if( (v = xml_attr( root, "tickRate" )) && atof( v ) > 0 )
		t.tick_rate = atof( v );
	else if( rate > 0 )
		t.tick_rate = rate * ((v = xml_attr( root, "subFrameRate" )) && atof( v ) > 0 ? atof( v ) : 1);
	collect( &t, root, 0 );
	ttml_walk( &t, root, NULL, 0, -1, 0 );
	free( (void *)t.styles );
	free( (void *)t.regions );
	xml_free( root );
	return t.count;
}

// ---------------------------------------------------------------- MP4 text: wvtt (WebVTT cues in boxes), stpp (TTML)

#define MP4_DEPTH 8

typedef struct {
	const uint8_t *p;
	size_t         size;
} Span;

typedef struct {
	uint32_t timescale;
	uint32_t format;                // 'wvtt' or 'stpp', 0 when unknown
} Track;

static uint32_t rd32( const uint8_t *p )
{
	return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static uint64_t rd64( const uint8_t *p )
{
	return ((uint64_t)rd32( p ) << 32) | rd32( p + 4 );
}

// The next box in the span: its type, the content, and the box's start. 0 when there is none.
static int next_box( Span *in, uint32_t *type, Span *content, const uint8_t **start )
{
	uint64_t size;
	size_t head = 8;

	if( in->size < 8 )
		return 0;
	size = rd32( in->p );
	*type = rd32( in->p + 4 );
	if( size == 1 ) {
		if( in->size < 16 )
			return 0;
		size = rd64( in->p + 8 );
		head = 16;
	} else if( size == 0 ) {
		size = in->size;
	}
	if( size < head || size > in->size )
		return 0;
	*start = in->p;
	content->p = in->p + head;
	content->size = size - head;
	in->p += size;
	in->size -= size;
	return 1;
}

#define FOURCC( a, b, c, d ) (((uint32_t)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))

static int is_mp4( const uint8_t *data, size_t size )
{
	uint32_t t;

	if( size < 8 )
		return 0;
	t = rd32( data + 4 );
	return t == FOURCC( 'f', 't', 'y', 'p' ) || t == FOURCC( 's', 't', 'y', 'p' ) || t == FOURCC( 'm', 'o', 'o', 'f' ) ||
		t == FOURCC( 'm', 'o', 'o', 'v' ) || t == FOURCC( 's', 'i', 'd', 'x' ) || t == FOURCC( 'e', 'm', 's', 'g' );
}

// moov: mdhd time scale, the format of the sample description
static void read_moov( Span moov, Track *tr, int depth )
{
	Span in = moov, c;
	uint32_t type;
	const uint8_t *start;

	if( depth > MP4_DEPTH )
		return;
	while( next_box( &in, &type, &c, &start ) ) {
		if( type == FOURCC( 't', 'r', 'a', 'k' ) || type == FOURCC( 'm', 'd', 'i', 'a' ) || type == FOURCC( 'm', 'i', 'n', 'f' ) ||
				type == FOURCC( 's', 't', 'b', 'l' ) ) {
			read_moov( c, tr, depth + 1 );
		} else if( type == FOURCC( 'm', 'd', 'h', 'd' ) && c.size >= 24 ) {
			tr->timescale = c.p[0] == 1 ? (c.size >= 32 ? rd32( c.p + 20 ) : 0) : rd32( c.p + 12 );
		} else if( type == FOURCC( 's', 't', 's', 'd' ) && c.size >= 16 ) {
			uint32_t f = rd32( c.p + 12 );

			if( f == FOURCC( 'w', 'v', 't', 't' ) || f == FOURCC( 's', 't', 'p', 'p' ) )
				tr->format = f;
		}
	}
}

typedef struct {
	SUB_CUE_FN fn;
	void      *ctx;
	int        count;
} Out;

static void wvtt_sample( Out *o, Span s, int64_t start, int64_t end )
{
	Span in = s, c;
	uint32_t type;
	const uint8_t *box;

	while( next_box( &in, &type, &c, &box ) ) {
		if( type == FOURCC( 'v', 't', 't', 'c' ) ) {
			Span cin = c, d;
			char *payload = NULL, *settings = NULL;
			uint32_t t2;
			const uint8_t *b2;

			while( next_box( &cin, &t2, &d, &b2 ) ) {
				if( t2 == FOURCC( 'p', 'a', 'y', 'l' ) && !payload ) {
					payload = malloc( d.size + 1 );
					if( payload ) {
						memcpy( payload, d.p, d.size );
						payload[d.size] = 0;
					}
				} else if( t2 == FOURCC( 's', 't', 't', 'g' ) && !settings ) {
					settings = malloc( d.size + 1 );
					if( settings ) {
						memcpy( settings, d.p, d.size );
						settings[d.size] = 0;
					}
				}
			}
			if( payload && *payload ) {
				o->fn( o->ctx, start, end, payload, settings );
				o->count++;
			}
			free( payload );
			free( settings );
		}
		// vtte is an empty sample: nothing to show
	}
}

static void stpp_sample( Out *o, Span s )
{
	char *doc = malloc( s.size + 1 );
	int n;

	if( !doc )
		return;
	memcpy( doc, s.p, s.size );
	doc[s.size] = 0;
	n = ttml_parse( doc, o->fn, o->ctx );
	free( doc );
	if( n > 0 )
		o->count += n;
}

// One moof: its samples are found from the data offset of the trun, counted from the start of the moof
// (the usual base of a segment), or are the first bytes of the mdat after it. whole is the file.
static void read_fragment( Out *o, const Track *tr, Span moof, const uint8_t *moof_start, const uint8_t *mdat_data, Span whole )
{
	Span in = moof, c;
	uint32_t type;
	const uint8_t *box;
	const uint8_t *whole_end = whole.p + whole.size;
	const uint8_t *next_data = mdat_data;      // where the samples go on after a trun without data offset

	while( next_box( &in, &type, &c, &box ) ) {
		Span tin, d;
		uint32_t tt, default_duration = 0, default_size = 0;
		uint64_t base_time = 0;
		const uint8_t *b2;

		if( type != FOURCC( 't', 'r', 'a', 'f' ) )
			continue;
		tin = c;
		while( next_box( &tin, &tt, &d, &b2 ) ) {
			if( tt == FOURCC( 't', 'f', 'h', 'd' ) && d.size >= 8 ) {
				uint32_t flags = rd32( d.p ) & 0xFFFFFF;
				size_t off = 8;

				if( flags & 1 )
					off += 8;
				if( flags & 2 )
					off += 4;
				if( (flags & 8) && d.size >= off + 4 )
					default_duration = rd32( d.p + off );
				if( flags & 8 )
					off += 4;
				if( (flags & 0x10) && d.size >= off + 4 )
					default_size = rd32( d.p + off );
			} else if( tt == FOURCC( 't', 'f', 'd', 't' ) && d.size >= 8 ) {
				base_time = d.p[0] == 1 ? (d.size >= 12 ? rd64( d.p + 4 ) : 0) : rd32( d.p + 4 );
			} else if( tt == FOURCC( 't', 'r', 'u', 'n' ) && d.size >= 8 ) {
				uint32_t flags = rd32( d.p ) & 0xFFFFFF, count = rd32( d.p + 4 ), i;
				size_t off = 8;
				uint64_t time = base_time;
				const uint8_t *sp = next_data;

				if( flags & 1 ) {
					if( d.size < off + 4 )
						continue;
					sp = moof_start + (int32_t)rd32( d.p + off );
					off += 4;
				}
				if( flags & 4 )
					off += 4;
				for( i = 0; i < count && i < 100000; i++ ) {
					uint32_t dur = default_duration, size = default_size;

					if( flags & 0x100 ) {
						if( d.size < off + 4 )
							break;
						dur = rd32( d.p + off );
						off += 4;
					}
					if( flags & 0x200 ) {
						if( d.size < off + 4 )
							break;
						size = rd32( d.p + off );
						off += 4;
					}
					if( flags & 0x400 )
						off += 4;
					if( flags & 0x800 )
						off += 4;
					if( sp < whole.p || sp > whole_end || size > (size_t)(whole_end - sp) )
						break;
					if( size ) {
						Span s = { sp, size };
						int64_t start = (int64_t)(time * 1000 / tr->timescale);
						int64_t end = (int64_t)((time + dur) * 1000 / tr->timescale);

						if( tr->format == FOURCC( 'w', 'v', 't', 't' ) )
							wvtt_sample( o, s, start, end );
						else if( tr->format == FOURCC( 's', 't', 'p', 'p' ) )
							stpp_sample( o, s );
					}
					sp += size;
					time += dur;
				}
				next_data = sp;
			}
		}
	}
}

static int mp4_text_parse( const uint8_t *init, size_t init_size, uint32_t timescale, const uint8_t *seg, size_t seg_size,
		SUB_CUE_FN fn, void *ctx )
{
	Track tr = { 0, 0 };
	Out o = { fn, ctx, 0 };
	Span in, c;
	uint32_t type;
	const uint8_t *start;

	if( !seg || !is_mp4( seg, seg_size ) )
		return -1;
	in.p = init ? init : seg;
	in.size = init ? init_size : seg_size;
	while( next_box( &in, &type, &c, &start ) ) {
		if( type == FOURCC( 'm', 'o', 'o', 'v' ) )
			read_moov( c, &tr, 0 );
	}
	if( !tr.format && !init && timescale ) {
		tr.format = FOURCC( 's', 't', 'p', 'p' );
		tr.timescale = timescale;
	}
	if( !tr.format || !tr.timescale )
		return -1;
	in.p = seg;
	in.size = seg_size;
	while( in.size ) {
		const uint8_t *moof_start;

		if( !next_box( &in, &type, &c, &moof_start ) )
			break;
		if( type == FOURCC( 'm', 'o', 'o', 'f' ) ) {
			// the data of the fragment is in the mdat after the moof
			Span m = in, mc, whole = { seg, seg_size };
			const uint8_t *ms, *data = NULL;
			uint32_t t2;

			while( next_box( &m, &t2, &mc, &ms ) ) {
				if( t2 == FOURCC( 'm', 'd', 'a', 't' ) ) {
					data = mc.p;
					break;
				}
			}
			if( data )
				read_fragment( &o, &tr, c, moof_start, data, whole );
		}
	}
	return o.count;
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

	if( is_mp4( (const uint8_t *)data, size ) ) {
		k.absolute = 1;
		mp4_text_parse( t->init, t->init_size, t->timescale, (const uint8_t *)data, size, cue_sink, &k );
		return;
	}
	if( !strncmp( p, "\xEF\xBB\xBF", 3 ) )
		p += 3;
	p += strspn( p, " \t\r\n" );
	if( !strncmp( p, "WEBVTT", 6 ) ) {
		vtt_parse( t, data );
	} else if( *p == '<' ) {
		k.absolute = t->xml_absolute;
		ttml_parse( data, cue_sink, &k );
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
		if( apthread_create( &thread[started], NULL, worker, t, "manifest sub" ) == 0 )
			started++;
	}
	for( i = 0; i < started; i++ )
		apthread_join( thread[i], NULL );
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
		t->timescale = source->timescale;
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

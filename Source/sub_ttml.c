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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sub_text.h"
#include "sub_text_priv.h"
#include "xml_tree.h"

// ---------------------------------------------------------------- TTML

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
	int align;                      // -1 not given, else LEFT, CENTER, RIGHT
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

	if( (v = xml_attr( n, "color" )) && st_parse_color( v ) >= 0 )
		s->fmt.color = st_parse_color( v );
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
			s->align = LEFT;
		else if( !strcmp( v, "right" ) || !strcmp( v, "end" ) )
			s->align = RIGHT;
		else if( !strcmp( v, "center" ) )
			s->align = CENTER;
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
	Buf   b;
	Fmt   cur;
	int   line_start;
	int   pending_space;
} Text;

static void text_run( Text *t, const Fmt *want, const char *s )
{
	for( ; *s; s++ ) {
		if( *s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' ) {
			if( !t->line_start )
				t->pending_space = 1;
			continue;
		}
		if( t->pending_space ) {
			st_put( &t->b, " ", 1 );
			t->pending_space = 0;
		}
		st_put_fmt( &t->b, &t->cur, want );
		t->line_start = 0;
		// the file that is written is WebVTT: what would be a tag or an entity there is escaped
		if( *s == '<' )
			st_puts( &t->b, "&lt;" );
		else if( *s == '&' )
			st_puts( &t->b, "&amp;" );
		else if( *s == '>' )
			st_puts( &t->b, "&gt;" );
		else
			st_put_char( &t->b, s, 1 );
	}
}

static void text_node( const Ttml *t, Text *out, const XmlNode *n, const Sty *parent, int depth )
{
	int i;

	if( depth > 16 )
		return;
	for( i = 0; i < n->nb_children; i++ ) {
		const XmlNode *c = n->children[i];

		if( !strcmp( c->name, "#text" ) ) {
			text_run( out, &parent->fmt, c->text );
		} else if( !strcmp( c->name, "br" ) ) {
			out->pending_space = 0;
			st_put( &out->b, "\n", 1 );
			out->line_start = 1;
		} else if( !strcmp( c->name, "span" ) || !strcmp( c->name, "a" ) ) {
			Sty s = *parent;

			apply_element( t, &s, c, 0 );
			text_node( t, out, c, &s, depth + 1 );
		}
	}
}

static void ttml_paragraph( Ttml *t, const XmlNode *p, const XmlNode *region, int64_t begin, int64_t end )
{
	Sty sty = { FMT_PLAIN, -1 };
	Text out = { { 0 }, FMT_PLAIN, 1, 0 };
	Buf cue = { 0 };
	int vertical = BOTTOM, horizontal = CENTER;
	char *copy;

	if( region )
		apply_element( t, &sty, region, 0 );
	apply_element( t, &sty, p, 0 );
	text_node( t, &out, p, &sty, 0 );
	if( out.b.err || !out.b.n ) {
		free( out.b.s );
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
			vertical = st_vertical_of( y );
			if( sty.align < 0 ) {
				double x = ox + (extent ? ew / 2 : 0);

				horizontal = x < 33 ? LEFT : x > 66 ? RIGHT : CENTER;
			}
		} else if( display ) {
			vertical = !strcmp( display, "before" ) ? TOP : !strcmp( display, "center" ) ? MIDDLE : BOTTOM;
		}
	}
	if( sty.align >= 0 )
		horizontal = sty.align;
	st_put_place( &cue, vertical, horizontal );
	if( out.b.s )
		st_puts( &cue, out.b.s );
	free( out.b.s );
	copy = cue.err ? NULL : cue.s;
	if( !copy ) {
		free( cue.s );
		return;
	}
	t->fn( t->ctx, begin, end, copy, NULL );
	t->count++;
	free( copy );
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

int sub_ttml_parse( const char *xml, SUB_CUE_FN fn, void *ctx )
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

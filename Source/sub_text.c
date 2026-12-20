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
#include "xml_tree.h"

// ---------------------------------------------------------------- output text with override blocks

typedef struct {
	char  *s;
	size_t n, cap;
	int    err;
} Buf;

typedef struct {
	int bold, italic, underline;
	int color;                      // 0xBBGGRR, -1 for the colour of the style of the subtitle
} Fmt;

static const Fmt FMT_PLAIN = { 0, 0, 0, -1 };

static void put( Buf *b, const char *s, size_t len )
{
	if( b->err )
		return;
	if( b->n + len + 1 > b->cap ) {
		size_t cap = (b->n + len + 1) * 2;
		char *n = realloc( b->s, cap );

		if( !n ) {
			b->err = 1;
			return;
		}
		b->s = n;
		b->cap = cap;
	}
	memcpy( b->s + b->n, s, len );
	b->n += len;
	b->s[b->n] = 0;
}

static void puts_( Buf *b, const char *s )
{
	put( b, s, strlen( s ) );
}

// A character of a text. A brace would open a block, so the full width one is used.
static void put_char( Buf *b, const char *p, size_t len )
{
	if( len == 1 && *p == '{' )
		puts_( b, "\xEF\xBD\x9B" );
	else if( len == 1 && *p == '}' )
		puts_( b, "\xEF\xBD\x9D" );
	else
		put( b, p, len );
}

// The block that goes from the format cur to the format want
static void put_fmt( Buf *b, Fmt *cur, const Fmt *want )
{
	char block[96];
	size_t n = 0;

	if( !memcmp( cur, want, sizeof(*cur) ) )
		return;
	block[n++] = '{';
	if( cur->bold != want->bold )
		n += snprintf( block + n, sizeof(block) - n, "\\b%d", want->bold );
	if( cur->italic != want->italic )
		n += snprintf( block + n, sizeof(block) - n, "\\i%d", want->italic );
	if( cur->underline != want->underline )
		n += snprintf( block + n, sizeof(block) - n, "\\u%d", want->underline );
	if( cur->color != want->color ) {
		if( want->color < 0 )
			n += snprintf( block + n, sizeof(block) - n, "\\c" );
		else
			n += snprintf( block + n, sizeof(block) - n, "\\c&H%06X&", want->color & 0xFFFFFF );
	}
	block[n++] = '}';
	put( b, block, n );
	*cur = *want;
}

static int rgb_to_bgr( int r, int g, int b )
{
	return (b << 16) | (g << 8) | r;
}

static const struct { const char *name; int rgb; } COLORS[] = {
	{ "white", 0xFFFFFF }, { "black", 0x000000 }, { "red", 0xFF0000 }, { "lime", 0x00FF00 }, { "blue", 0x0000FF },
	{ "yellow", 0xFFFF00 }, { "cyan", 0x00FFFF }, { "aqua", 0x00FFFF }, { "magenta", 0xFF00FF }, { "fuchsia", 0xFF00FF },
	{ "green", 0x008000 }, { "silver", 0xC0C0C0 }, { "gray", 0x808080 }, { "grey", 0x808080 }, { "maroon", 0x800000 },
	{ "olive", 0x808000 }, { "navy", 0x000080 }, { "purple", 0x800080 }, { "teal", 0x008080 }, { "orange", 0xFFA500 },
};

static int named_color( const char *s, size_t len )
{
	size_t i;

	for( i = 0; i < sizeof(COLORS) / sizeof(*COLORS); i++ ) {
		if( strlen( COLORS[i].name ) == len && !strncasecmp( COLORS[i].name, s, len ) ) {
			int v = COLORS[i].rgb;
			return rgb_to_bgr( v >> 16, (v >> 8) & 255, v & 255 );
		}
	}
	return -1;
}

// "#RRGGBB", "#RRGGBBAA", "rgb(r,g,b)", "rgba(r,g,b,a)" or a name; -1 when it is none of them
static int parse_color( const char *s )
{
	unsigned r, g, b;

	while( isspace( (unsigned char)*s ) )
		s++;
	if( *s == '#' ) {
		size_t l = strspn( s + 1, "0123456789abcdefABCDEF" );

		if( (l == 6 || l == 8) && sscanf( s + 1, "%2x%2x%2x", &r, &g, &b ) == 3 )
			return rgb_to_bgr( r, g, b );
		return -1;
	}
	if( !strncasecmp( s, "rgb", 3 ) ) {
		const char *p = strchr( s, '(' );

		if( p && sscanf( p + 1, "%u , %u , %u", &r, &g, &b ) == 3 && r < 256 && g < 256 && b < 256 )
			return rgb_to_bgr( r, g, b );
		return -1;
	}
	return named_color( s, strcspn( s, " \t\r\n" ) );
}

// ---------------------------------------------------------------- placement

enum { TOP = 0, MIDDLE = 1, BOTTOM = 2 };
enum { LEFT = 0, CENTER = 1, RIGHT = 2 };

// The {\an} block for a place, nothing for the usual one (bottom, centre) which the style gives
static void put_place( Buf *b, int vertical, int horizontal )
{
	char block[32];

	if( vertical == BOTTOM && horizontal == CENTER )
		return;
	snprintf( block, sizeof(block), "{\\an%d}", (2 - vertical) * 3 + horizontal + 1 );
	puts_( b, block );
}

static int vertical_of( double percent )
{
	return percent < 33 ? TOP : percent < 66 ? MIDDLE : BOTTOM;
}

// ---------------------------------------------------------------- WebVTT

static int vtt_entity( const char *p, const char **end, const char **text )
{
	static const struct { const char *name; const char *text; } E[] = {
		{ "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&nbsp;", " " }, { "&quot;", "\"" }, { "&apos;", "'" },
		{ "&lrm;", "" }, { "&rlm;", "" },
	};
	size_t i;

	for( i = 0; i < sizeof(E) / sizeof(*E); i++ ) {
		size_t l = strlen( E[i].name );

		if( !strncmp( p, E[i].name, l ) ) {
			*end = p + l;
			*text = E[i].text;
			return 1;
		}
	}
	return 0;
}

#define VTT_DEPTH 32

static void vtt_place( Buf *b, const char *settings )
{
	int vertical = BOTTOM, horizontal = CENTER, aligned = 0;
	const char *p = settings;

	while( p && *p ) {
		const char *e;
		size_t l;
		char key[16], value[32];
		const char *colon;

		p += strspn( p, " \t\r\n" );
		e = p + strcspn( p, " \t\r\n" );
		l = e - p;
		colon = memchr( p, ':', l );
		if( colon && colon > p && (size_t)(colon - p) < sizeof(key) && l - (colon - p) - 1 < sizeof(value) ) {
			size_t vl = l - (colon - p) - 1;

			memcpy( key, p, colon - p );
			key[colon - p] = 0;
			memcpy( value, colon + 1, vl );
			value[vl] = 0;
			if( !strcmp( key, "line" ) ) {
				char *comma = strchr( value, ',' );
				char *end;
				double v;

				if( comma )
					*comma = 0;
				v = strtod( value, &end );
				if( end != value ) {
					if( *end == '%' )
						vertical = vertical_of( v );
					else if( v < 0 )
						vertical = BOTTOM;
					else
						vertical = vertical_of( v * 100.0 / 16 );
				}
			} else if( !strcmp( key, "align" ) ) {
				aligned = 1;
				if( !strcmp( value, "start" ) || !strcmp( value, "left" ) )
					horizontal = LEFT;
				else if( !strcmp( value, "end" ) || !strcmp( value, "right" ) )
					horizontal = RIGHT;
				else
					horizontal = CENTER;
			} else if( !strcmp( key, "position" ) && !aligned ) {
				double v = atof( value );

				if( v <= 25 )
					horizontal = LEFT;
				else if( v >= 75 )
					horizontal = RIGHT;
			}
		}
		p = e;
	}
	put_place( b, vertical, horizontal );
}

char *sub_vtt_cue_to_ass( const char *payload, const char *settings )
{
	Buf b = { 0 };
	Fmt cur = FMT_PLAIN, want = FMT_PLAIN, stack[VTT_DEPTH];
	char tags[VTT_DEPTH];                // the tag of each level: 'b', 'i', 'u', 'c', 'v' or 0
	int depth = 0;
	const char *p = payload;

	if( !payload )
		return NULL;
	vtt_place( &b, settings );
	while( *p ) {
		if( *p == '<' ) {
			const char *e = strchr( p, '>' );
			const char *name;
			int closing;
			size_t nl;

			if( !e ) {
				p++;
				continue;
			}
			name = p + 1;
			closing = *name == '/';
			name += closing;
			nl = strcspn( name, ".> \t\n" );
			if( nl == 1 && strchr( "biuc", *name ) ) {
				if( !closing && depth < VTT_DEPTH ) {
					const char *cls = name + 1;

					stack[depth] = want;
					tags[depth++] = *name;
					if( *name == 'b' )
						want.bold = 1;
					else if( *name == 'i' )
						want.italic = 1;
					else if( *name == 'u' )
						want.underline = 1;
					else {
						// <c.yellow.bg_black>: the class that is a colour
						while( cls < e && *cls == '.' ) {
							size_t cl = strcspn( cls + 1, ".> \t" );
							int color = named_color( cls + 1, cl );

							if( color >= 0 )
								want.color = color;
							cls += 1 + cl;
						}
					}
				} else if( closing ) {
					int i;

					for( i = depth - 1; i >= 0; i-- ) {
						if( tags[i] == *name ) {
							want = stack[i];
							depth = i;
							break;
						}
					}
				}
			} else if( !closing && nl == 1 && *name == 'v' ) {
				// <v Name>: the speaker, in front of the text
				const char *n = name + 1;
				size_t l;

				n += strspn( n, " \t" );
				l = e - n;
				if( l ) {
					size_t i;

					put_fmt( &b, &cur, &want );
					for( i = 0; i < l; i++ )
						put_char( &b, n + i, 1 );
					puts_( &b, ": " );
				}
			}
			p = e + 1;
			continue;
		}
		if( *p == '&' ) {
			const char *end, *text;

			if( vtt_entity( p, &end, &text ) ) {
				if( *text ) {
					put_fmt( &b, &cur, &want );
					put( &b, text, strlen( text ) );
				}
				p = end;
				continue;
			}
		}
		if( *p == '\r' ) {
			p++;
			continue;
		}
		{
			// one character, whole (UTF-8 is copied as it is)
			size_t l = 1;

			if( *p != '\n' )
				put_fmt( &b, &cur, &want );
			put_char( &b, p, l );
			p += l;
		}
	}
	if( b.err ) {
		free( b.s );
		return NULL;
	}
	return b.s ? b.s : strdup( "" );
}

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

	if( (v = xml_attr( n, "color" )) && parse_color( v ) >= 0 )
		s->fmt.color = parse_color( v );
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
			put( &t->b, " ", 1 );
			t->pending_space = 0;
		}
		put_fmt( &t->b, &t->cur, want );
		t->line_start = 0;
		put_char( &t->b, s, 1 );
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
			put( &out->b, "\n", 1 );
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
			vertical = vertical_of( y );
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
	put_place( &cue, vertical, horizontal );
	if( out.b.s )
		puts_( &cue, out.b.s );
	free( out.b.s );
	copy = cue.err ? NULL : cue.s;
	if( !copy ) {
		free( cue.s );
		return;
	}
	t->fn( t->ctx, begin, end, copy );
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

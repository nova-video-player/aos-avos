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

enum { TOP = 0, MIDDLE = 1, BOTTOM = 2 };
enum { LEFT = 0, CENTER = 1, RIGHT = 2 };

static void st_put( Buf *b, const char *s, size_t len )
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

static void st_puts( Buf *b, const char *s )
{
	st_put( b, s, strlen( s ) );
}

// A character of a text. A brace would open a block, so the full width one is used.
static void st_put_char( Buf *b, const char *p, size_t len )
{
	if( len == 1 && *p == '{' )
		st_puts( b, "\xEF\xBD\x9B" );
	else if( len == 1 && *p == '}' )
		st_puts( b, "\xEF\xBD\x9D" );
	else
		st_put( b, p, len );
}

// The block that goes from the format cur to the format want
static void st_put_fmt( Buf *b, Fmt *cur, const Fmt *want )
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
	st_put( b, block, n );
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
int sub_color_bgr( const char *s )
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

// The {\an} block for a place, nothing for the usual one (bottom, centre) which the style gives
static void st_put_place( Buf *b, int vertical, int horizontal )
{
	char block[32];

	if( vertical == BOTTOM && horizontal == CENTER )
		return;
	snprintf( block, sizeof(block), "{\\an%d}", (2 - vertical) * 3 + horizontal + 1 );
	st_puts( b, block );
}

static int st_vertical_of( double percent )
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
						vertical = st_vertical_of( v );
					else if( v < 0 )
						vertical = BOTTOM;
					else
						vertical = st_vertical_of( v * 100.0 / 16 );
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
	st_put_place( b, vertical, horizontal );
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

					st_put_fmt( &b, &cur, &want );
					for( i = 0; i < l; i++ )
						st_put_char( &b, n + i, 1 );
					st_puts( &b, ": " );
				}
			}
			p = e + 1;
			continue;
		}
		if( *p == '&' ) {
			const char *end, *text;

			if( vtt_entity( p, &end, &text ) ) {
				if( *text ) {
					st_put_fmt( &b, &cur, &want );
					st_put( &b, text, strlen( text ) );
				}
				p = end;
				continue;
			}
		}
		if( *p == '\r' ) {
			p++;
			continue;
		}
		if( *p == '{' && p[1] == '\\' && strchr( p, '}' ) ) {
			// an override block of ASS that is already there stays as it is
			const char *e = strchr( p, '}' ) + 1;

			st_put( &b, p, e - p );
			p = e;
			continue;
		}
		{
			// one character, whole (UTF-8 is copied as it is)
			size_t l = 1;

			if( *p != '\n' )
				st_put_fmt( &b, &cur, &want );
			st_put_char( &b, p, l );
			p += l;
		}
	}
	if( b.err ) {
		free( b.s );
		return NULL;
	}
	return b.s ? b.s : strdup( "" );
}


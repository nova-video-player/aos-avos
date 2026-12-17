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

#include "mini_xml.h"

#define MAX_DEPTH       64
#define MAX_NODES       200000

typedef struct {
	const char *p;
	int         nodes;
} Parser;

static void *grow( void *array, int count, size_t size )
{
	// room for one more than count, doubling
	if( count && (count & (count - 1)) )
		return array;
	return realloc( array, (count ? count * 2 : 4) * size );
}

static char *copy( const char *s, size_t n )
{
	char *d = malloc( n + 1 );
	if( d ) {
		memcpy( d, s, n );
		d[n] = 0;
	}
	return d;
}

// Copies text replacing entities
static char *decode( const char *s, size_t n )
{
	char *out = malloc( n + 1 ), *o = out;
	size_t i = 0;

	if( !out )
		return NULL;
	while( i < n ) {
		if( s[i] == '&' ) {
			static const struct { const char *name; char ch; } ents[] = {
				{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
			unsigned k;
			int done = 0;
			for( k = 0; k < sizeof(ents) / sizeof(ents[0]); k++ ) {
				size_t len = strlen( ents[k].name );
				if( i + len <= n && !strncmp( s + i, ents[k].name, len ) ) {
					*o++ = ents[k].ch;
					i += len;
					done = 1;
					break;
				}
			}
			if( !done && i + 3 < n && s[i + 1] == '#' ) {
				char *end;
				long v = s[i + 2] == 'x' ? strtol( s + i + 3, &end, 16 ) : strtol( s + i + 2, &end, 10 );
				if( end < s + n && *end == ';' && v > 0 && v < 128 ) {
					*o++ = (char)v;
					i = end - s + 1;
					done = 1;
				}
			}
			if( done )
				continue;
		}
		*o++ = s[i++];
	}
	*o = 0;
	return out;
}

static const char *skip_ws( const char *p )
{
	while( *p && isspace( (unsigned char)*p ) )
		p++;
	return p;
}

static int name_char( char c )
{
	return isalnum( (unsigned char)c ) || c == '_' || c == '-' || c == '.' || c == ':';
}

// A name without its namespace prefix
static char *local_name( const char *s, size_t n )
{
	const char *colon = memchr( s, ':', n );
	if( colon ) {
		n -= colon + 1 - s;
		s = colon + 1;
	}
	return copy( s, n );
}

static XmlNode *new_node( Parser *ps, XmlNode *parent, char *name )
{
	XmlNode *n;

	if( ++ps->nodes > MAX_NODES ) {
		free( name );
		return NULL;
	}
	n = calloc( 1, sizeof(*n) );
	if( !n ) {
		free( name );
		return NULL;
	}
	n->name = name;
	n->parent = parent;
	if( parent ) {
		XmlNode **c = grow( parent->children, parent->nb_children, sizeof(*c) );
		if( !c ) {
			free( name );
			free( n );
			return NULL;
		}
		parent->children = c;
		c[parent->nb_children++] = n;
	}
	return n;
}

static int append_text( XmlNode *n, const char *s, size_t len )
{
	char *piece;
	size_t old;

	while( len && isspace( (unsigned char)*s ) ) {
		s++;
		len--;
	}
	while( len && isspace( (unsigned char)s[len - 1] ) )
		len--;
	if( !len )
		return 0;
	piece = decode( s, len );
	if( !piece )
		return -1;
	old = n->text ? strlen( n->text ) : 0;
	n->text = realloc( n->text, old + strlen( piece ) + 1 );
	if( !n->text ) {
		free( piece );
		return -1;
	}
	strcpy( n->text + old, piece );
	free( piece );
	return 0;
}

static XmlNode *parse_element( Parser *ps, XmlNode *parent, int depth );

// Parses the content of node up to its end tag
static int parse_content( Parser *ps, XmlNode *node, int depth )
{
	for( ;; ) {
		const char *lt = strchr( ps->p, '<' );
		if( !lt )
			return -1;
		if( append_text( node, ps->p, lt - ps->p ) < 0 )
			return -1;
		ps->p = lt;
		if( !strncmp( lt, "<!--", 4 ) ) {
			const char *e = strstr( lt + 4, "-->" );
			if( !e )
				return -1;
			ps->p = e + 3;
		} else if( !strncmp( lt, "<![CDATA[", 9 ) ) {
			const char *e = strstr( lt + 9, "]]>" );
			if( !e )
				return -1;
			if( append_text( node, lt + 9, e - lt - 9 ) < 0 )
				return -1;
			ps->p = e + 3;
		} else if( !strncmp( lt, "<?", 2 ) || !strncmp( lt, "<!", 2 ) ) {
			const char *e = strchr( lt, '>' );
			if( !e )
				return -1;
			ps->p = e + 1;
		} else if( lt[1] == '/' ) {
			const char *e = strchr( lt, '>' );
			if( !e )
				return -1;
			ps->p = e + 1;
			return 0;
		} else {
			if( !parse_element( ps, node, depth + 1 ) )
				return -1;
		}
	}
}

static XmlNode *parse_element( Parser *ps, XmlNode *parent, int depth )
{
	const char *p = ps->p + 1, *start;
	XmlNode *n;
	char *name;

	if( depth > MAX_DEPTH )
		return NULL;
	start = p;
	while( name_char( *p ) )
		p++;
	if( p == start )
		return NULL;
	name = local_name( start, p - start );
	if( !name )
		return NULL;
	n = new_node( ps, parent, name );
	if( !n )
		return NULL;
	for( ;; ) {
		const char *an;
		char q;
		const char *vs;
		XmlAttr *a;

		p = skip_ws( p );
		if( !*p )
			return NULL;
		if( *p == '/' && p[1] == '>' ) {
			ps->p = p + 2;
			return n;
		}
		if( *p == '>' ) {
			ps->p = p + 1;
			return parse_content( ps, n, depth ) < 0 ? NULL : n;
		}
		an = p;
		while( name_char( *p ) )
			p++;
		if( p == an )
			return NULL;
		{
			char *aname = local_name( an, p - an );
			p = skip_ws( p );
			if( *p != '=' || !aname ) {
				free( aname );
				return NULL;
			}
			p = skip_ws( p + 1 );
			q = *p;
			if( q != '"' && q != '\'' ) {
				free( aname );
				return NULL;
			}
			vs = ++p;
			while( *p && *p != q )
				p++;
			if( !*p ) {
				free( aname );
				return NULL;
			}
			a = grow( n->attrs, n->nb_attrs, sizeof(*a) );
			if( !a ) {
				free( aname );
				return NULL;
			}
			n->attrs = a;
			n->attrs[n->nb_attrs].name = aname;
			n->attrs[n->nb_attrs].value = decode( vs, p - vs );
			if( !n->attrs[n->nb_attrs].value ) {
				free( aname );
				return NULL;
			}
			n->nb_attrs++;
			p++;
		}
	}
}

XmlNode *xml_parse( const char *text )
{
	Parser ps = { text, 0 };
	XmlNode *root = NULL;
	XmlNode holder = { 0 };
	const char *p = text;

	// skip the prolog (BOM, declaration, comments, doctype) up to the root element
	if( !strncmp( p, "\xEF\xBB\xBF", 3 ) )
		p += 3;
	for( ;; ) {
		p = skip_ws( p );
		if( !strncmp( p, "<?", 2 ) || (!strncmp( p, "<!", 2 ) && strncmp( p, "<!--", 4 )) ) {
			p = strchr( p, '>' );
			if( !p )
				return NULL;
			p++;
		} else if( !strncmp( p, "<!--", 4 ) ) {
			p = strstr( p + 4, "-->" );
			if( !p )
				return NULL;
			p += 3;
		} else
			break;
	}
	if( *p != '<' )
		return NULL;
	ps.p = p;
	root = parse_element( &ps, &holder, 0 );
	if( !root ) {
		if( holder.nb_children )
			xml_free( holder.children[0] );
		free( holder.children );
		return NULL;
	}
	root->parent = NULL;
	free( holder.children );
	return root;
}

void xml_free( XmlNode *n )
{
	int i;

	if( !n )
		return;
	for( i = 0; i < n->nb_children; i++ )
		xml_free( n->children[i] );
	for( i = 0; i < n->nb_attrs; i++ ) {
		free( n->attrs[i].name );
		free( n->attrs[i].value );
	}
	free( n->children );
	free( n->attrs );
	free( n->text );
	free( n->name );
	free( n );
}

const char *xml_attr( const XmlNode *n, const char *name )
{
	int i;

	for( i = 0; n && i < n->nb_attrs; i++ ) {
		if( !strcmp( n->attrs[i].name, name ) )
			return n->attrs[i].value;
	}
	return NULL;
}

XmlNode *xml_child_at( const XmlNode *n, const char *name, int index )
{
	int i;

	for( i = 0; n && i < n->nb_children; i++ ) {
		if( !strcmp( n->children[i]->name, name ) && !index-- )
			return n->children[i];
	}
	return NULL;
}

XmlNode *xml_child( const XmlNode *n, const char *name )
{
	return xml_child_at( n, name, 0 );
}

int xml_count( const XmlNode *n, const char *name )
{
	int i, c = 0;

	for( i = 0; n && i < n->nb_children; i++ )
		c += !strcmp( n->children[i]->name, name );
	return c;
}

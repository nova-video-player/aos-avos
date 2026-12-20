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

#include <stdlib.h>
#include <string.h>

#include <libxml/parser.h>
#include <libxml/tree.h>

#include "xml_tree.h"

#define MAX_DEPTH       64
#define MAX_NODES       200000

static void *grow( void *array, int count, size_t size )
{
	// room for one more than count, doubling
	if( count && (count & (count - 1)) )
		return array;
	return realloc( array, (count ? count * 2 : 4) * size );
}

// A name without a namespace prefix left in it (libxml2 keeps it when the prefix is not declared)
static char *xstrdup( const xmlChar *s )
{
	const char *colon = s ? strchr( (const char *)s, ':' ) : NULL;

	return s ? strdup( colon ? colon + 1 : (const char *)s ) : NULL;
}

static int append_text( XmlNode *n, const xmlChar *s )
{
	size_t old = n->text ? strlen( n->text ) : 0, add = strlen( (const char *)s );
	char *t = realloc( n->text, old + add + 1 );

	if( !t )
		return -1;
	memcpy( t + old, s, add + 1 );
	n->text = t;
	return 0;
}

// Copies the libxml2 element into the tree
static XmlNode *convert( const xmlNode *src, XmlNode *parent, int depth, int *nodes, int mixed )
{
	XmlNode *n;
	const xmlAttr *a;
	const xmlNode *c;

	if( depth > MAX_DEPTH || ++*nodes > MAX_NODES )
		return NULL;
	n = calloc( 1, sizeof(*n) );
	if( !n )
		return NULL;
	n->parent = parent;
	n->name = xstrdup( src->name );
	if( !n->name ) {
		xml_free( n );
		return NULL;
	}
	for( a = src->properties; a; a = a->next ) {
		XmlAttr *v = grow( n->attrs, n->nb_attrs, sizeof(*v) );
		xmlChar *value = xmlNodeListGetString( src->doc, a->children, 1 );

		if( !v ) {
			xmlFree( value );
			xml_free( n );
			return NULL;
		}
		n->attrs = v;
		n->attrs[n->nb_attrs].name = xstrdup( a->name );
		n->attrs[n->nb_attrs].value = value ? strdup( (const char *)value ) : strdup( "" );
		xmlFree( value );
		if( !n->attrs[n->nb_attrs].name || !n->attrs[n->nb_attrs].value ) {
			free( n->attrs[n->nb_attrs].name );
			free( n->attrs[n->nb_attrs].value );
			xml_free( n );
			return NULL;
		}
		n->nb_attrs++;
	}
	for( c = src->children; c; c = c->next ) {
		if( c->type == XML_ELEMENT_NODE ) {
			XmlNode **v = grow( n->children, n->nb_children, sizeof(*v) );
			XmlNode *child;

			if( !v ) {
				xml_free( n );
				return NULL;
			}
			n->children = v;
			child = convert( c, n, depth + 1, nodes, mixed );
			if( !child ) {
				xml_free( n );
				return NULL;
			}
			n->children[n->nb_children++] = child;
		} else if( (c->type == XML_TEXT_NODE || c->type == XML_CDATA_SECTION_NODE) && c->content && mixed ) {
			// text between the elements stays where it is: a child named "#text"
			XmlNode **v = grow( n->children, n->nb_children, sizeof(*v) );
			XmlNode *t;

			if( !v || ++*nodes > MAX_NODES ) {
				xml_free( n );
				return NULL;
			}
			n->children = v;
			t = calloc( 1, sizeof(*t) );
			if( t ) {
				t->parent = n;
				t->name = strdup( "#text" );
				t->text = strdup( (const char *)c->content );
			}
			if( !t || !t->name || !t->text ) {
				xml_free( t );
				xml_free( n );
				return NULL;
			}
			n->children[n->nb_children++] = t;
		} else if( (c->type == XML_TEXT_NODE || c->type == XML_CDATA_SECTION_NODE) && c->content ) {
			if( append_text( n, c->content ) < 0 ) {
				xml_free( n );
				return NULL;
			}
		}
	}
	return n;
}

static XmlNode *parse( const char *text, int mixed )
{
	// no network, no external subset, entities of a DOCTYPE are not substituted
	const int options = XML_PARSE_NONET | XML_PARSE_NOWARNING | XML_PARSE_NOERROR;
	xmlDocPtr doc;
	xmlNodePtr root;
	XmlNode *tree = NULL;
	int nodes = 0;

	if( !text )
		return NULL;
	doc = xmlReadMemory( text, (int)strlen( text ), NULL, NULL, options );
	if( !doc )
		return NULL;
	root = xmlDocGetRootElement( doc );
	if( root )
		tree = convert( root, NULL, 0, &nodes, mixed );
	xmlFreeDoc( doc );
	return tree;
}

XmlNode *xml_parse( const char *text )
{
	return parse( text, 0 );
}

XmlNode *xml_parse_mixed( const char *text )
{
	return parse( text, 1 );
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

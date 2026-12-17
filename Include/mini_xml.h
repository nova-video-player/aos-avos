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


#ifndef MINI_XML_H
#define MINI_XML_H

//	A small XML reader for the manifests of adaptive streams (MPD, Smooth Streaming). It builds the
//	element tree of a document in memory. Namespace prefixes are dropped from names, entities are
//	decoded, comments, processing instructions, doctypes and CDATA markers are skipped (CDATA is
//	kept as text).

typedef struct XmlAttr {
	char *name, *value;
} XmlAttr;

typedef struct XmlNode {
	char            *name;
	char            *text;          // text directly inside, all pieces joined, NULL when none
	XmlAttr         *attrs;
	int              nb_attrs;
	struct XmlNode **children;
	int              nb_children;
	struct XmlNode  *parent;
} XmlNode;

// Parses text (NUL terminated). NULL when it is not well formed enough or too deep or large.
XmlNode *xml_parse( const char *text );
void     xml_free( XmlNode *root );

const char *xml_attr( const XmlNode *node, const char *name );        // NULL when absent
XmlNode    *xml_child( const XmlNode *node, const char *name );       // first child with that name
// The index-th child with that name, NULL beyond the last one
XmlNode    *xml_child_at( const XmlNode *node, const char *name, int index );
int         xml_count( const XmlNode *node, const char *name );

#endif

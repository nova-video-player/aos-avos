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

#ifndef HTTP_CREDENTIALS_H
#define HTTP_CREDENTIALS_H

// Authorization and cookies that come with a stream belong to the server that stream is on.
// A manifest names segments, keys and subtitles on any host, and servers redirect, so the
// headers are never part of the plain options of a request: they are kept apart, with the
// origin (scheme, host and port) they were given for, and added only to a request to that origin.
// A request that carries them does not follow redirects, FFmpeg would repeat the headers at
// the new address. If it fails, it is repeated without them and may be redirected anywhere.

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>

#define HTTP_CRED_ORIGIN "avos_origin"		// private keys of the dictionary, never sent to FFmpeg
#define HTTP_CRED_LINES  "avos_credentials"	// "Name: value\r\n" lines

static inline int http_is_credential_header( const char *name )
{
	return !strcasecmp( name, "Authorization" ) || !strcasecmp( name, "Proxy-Authorization" ) ||
			!strcasecmp( name, "Cookie" ) || !strcasecmp( name, "Cookie2" );
}

// "https://host:443" of an http(s) url, lower case and with the default port, no user name or password.
// Returns 0 when the url has no such origin.
static inline int http_origin( const char *url, char *out, size_t size )
{
	char proto[16], auth[256], host[256];
	int port = -1, i;

	if( !url || !out || !size )
		return 0;
	av_url_split( proto, sizeof( proto ), auth, sizeof( auth ), host, sizeof( host ), &port, NULL, 0, url );
	if( strcasecmp( proto, "http" ) && strcasecmp( proto, "https" ) )
		return 0;
	if( !host[0] )
		return 0;
	if( port < 0 )
		port = strcasecmp( proto, "https" ) ? 80 : 443;
	for( i = 0; proto[i]; i++ )
		proto[i] = (char)tolower( (unsigned char)proto[i] );
	for( i = 0; host[i]; i++ )
		host[i] = (char)tolower( (unsigned char)host[i] );
	return snprintf( out, size, "%s://%s:%d", proto, host, port ) < (int)size;
}

// Keeps the credential lines for the origin of url in the options of a stream.
static inline void http_credentials_keep( AVDictionary **options, const char *url, const char *lines )
{
	char origin[320];

	if( !lines || !lines[0] || !http_origin( url, origin, sizeof( origin ) ) )
		return;
	av_dict_set( options, HTTP_CRED_ORIGIN, origin, 0 );
	av_dict_set( options, HTTP_CRED_LINES, lines, 0 );
}

// The options of one request to url, from the options of the stream.
// *plain gets them without the credentials. *with is set only when url is on the origin the
// credentials were given for: it has them, and no redirects. Returns 1 then, 0 otherwise.
static inline int http_request_options( const AVDictionary *http, const char *url, AVDictionary **plain,
		AVDictionary **with )
{
	const AVDictionaryEntry *e = NULL;
	const AVDictionaryEntry *origin = av_dict_get( http, HTTP_CRED_ORIGIN, NULL, 0 );
	const AVDictionaryEntry *lines = av_dict_get( http, HTTP_CRED_LINES, NULL, 0 );
	char mine[320];

	*plain = NULL;
	*with = NULL;
	while( (e = av_dict_iterate( http, e )) ) {
		if( !strcmp( e->key, HTTP_CRED_ORIGIN ) || !strcmp( e->key, HTTP_CRED_LINES ) )
			continue;
		av_dict_set( plain, e->key, e->value, 0 );
	}
	if( !origin || !lines || !http_origin( url, mine, sizeof( mine ) ) || strcmp( origin->value, mine ) )
		return 0;
	av_dict_copy( with, *plain, 0 );
	av_dict_set( with, "headers", lines->value, AV_DICT_APPEND );
	av_dict_set( with, "max_redirects", "0", 0 );
	return 1;
}

#endif

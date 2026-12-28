// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0

#include "subtitle_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const struct {
	int start, end;
	const char *text;
} expected[] = {
	{ 1000, 3000, "中文\\N日本語\\Nsecond line\\Nthird cue" },
	{ 1000, 4000, "same start" },
	{ 2000, 4000, "same end" },
	{ 2000, 4000, "{\\an8}top" },
	{ 2000, 4000, "bottom\\Nlast" },
};

static void check_cue( void *ctx, const char *text, int start, int end )
{
	size_t *count = ctx;
	size_t i = (*count)++;
	if( i >= sizeof( expected ) / sizeof( expected[0] ) ||
	    start != expected[i].start || end != expected[i].end || strcmp( text, expected[i].text ) ) {
		fprintf( stderr, "FAIL cue %zu: %d-%d %s\n", i, start, end, text );
		exit( 1 );
	}
}

int main( int argc, char **argv )
{
	const char *roots[] = { "./", NULL };
	if( argc != 2 || chdir( argv[1] ) ) return 1;
	FILE *file = fopen( "film.srt", "wb" );
	if( !file ) return 1;
	fputs( "\xef\xbb\xbf" "1\r\n00:00:01,000 --> 00:00:03,000\r\n中文\r\n\r\n"
	       "2\r\n00:00:01,000 --> 00:00:03,000\r\n日本語\r\nsecond line\r\n\r\n"
	       "3\r\n00:00:01,000 --> 00:00:03,000\r\nthird cue\r\n\r\n"
	       "4\r\n00:00:01,000 --> 00:00:04,000\r\nsame start\r\n\r\n"
	       "5\r\n00:00:02,000 --> 00:00:04,000\r\nsame end\r\n\r\n"
	       "6\r\n00:00:02,000 --> 00:00:04,000\r\n{\\an8}top\r\n\r\n"
	       "7\r\n00:00:02,000 --> 00:00:04,000\r\nbottom\r\n\r\n"
	       "8\r\n00:00:02,000 --> 00:00:04,000\r\nlast", file );
	if( fclose( file ) ) return 1;

	subtitle_files *files = subtitle_check_files( roots, "film.mp4" );
	if( !files || files->count != 1 ) return 1;
	subt_orig *sub = files->files;
	size_t count = 0;
	sub->format->feed( sub, check_cue, &count, NULL, NULL );
	subtitle_free_files( files );
	if( count != sizeof( expected ) / sizeof( expected[0] ) ) return 1;
	puts( "ok simultaneous SRT cues preserve file order, overlaps and positioning" );
	return 0;
}

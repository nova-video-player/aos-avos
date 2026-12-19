#
# Copyright 2026 Courville Software
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#


"""WebVTT subtitle tracks of manifests: cues, timestamp map, segments, duplicates."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
FFMPEG_PREFIX = os.environ.get('FFMPEG_PREFIX')

C_TEST = r'''
#include "sub_tracks.h"
#include "hls_fetch.h"
#include <libavutil/mem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *files[][2] = {
 {"http://h/a.vtt", "\xEF\xBB\xBFWEBVTT\r\n\r\nNOTE hidden\r\n\r\n1\r\n00:01.500 --> 00:03.000 align:start\r\nOne\r\nline two\r\n\r\n01:00:00.000 --> 01:00:01.000\r\nLate\r\n\r\n00:05.000 --> 00:04.000\r\nBackwards\r\n"},
 {"http://h/p.m3u8", "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\ns0.vtt\n#EXTINF:4,\ns1.vtt\n#EXT-X-ENDLIST\n"},
 {"http://h/s0.vtt", "WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:900000,LOCAL:00:00:00.000\n\n00:00:01.000 --> 00:00:02.000\nA\n\n00:00:03.500 --> 00:00:04.500\nSpan\n"},
 {"http://h/s1.vtt", "WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:900000,LOCAL:00:00:00.000\n\n00:00:03.500 --> 00:00:04.500\nSpan\n\n00:00:05.000 --> 00:00:06.000\nB\n"},
 {"http://h/live.m3u8", "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\ns0.vtt\n"},
 {"http://h/bad.vtt", "not webvtt at all"},
};

uint8_t *hls_http_get( const AVDictionary *http, int (*interrupt)( void * ), void *opaque, const char *url,
		int64_t offset, int64_t length, size_t max, size_t *size, char **final_url )
{
	unsigned i;
	for( i = 0; i < sizeof(files) / sizeof(files[0]); i++ ) {
		if( !strcmp( url, files[i][0] ) ) {
			size_t n = strlen( files[i][1] );
			uint8_t *b = av_malloc( n + 1 );
			memcpy( b, files[i][1], n + 1 );
			*size = n;
			if( final_url ) *final_url = strdup( url );
			return b;
		}
	}
	return NULL;
}

static int fails;
#define CHECK(c) do{ if(!(c)){ printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } }while(0)

static SUB_TRACK *open_track( const char *url, const char *lang )
{
	SUB_SOURCE s = { (char *)url, (char *)lang, "Title" };
	return sub_track_open( &s, NULL, NULL, NULL );
}

static int all_cues( SUB_TRACK *t, SUB_CUE *out, int max )
{
	int n = 0, done = 0;
	int64_t start = INT64_MIN + 1;
	SUB_CUE c;
	while( n < max && sub_track_next( t, start, done, &c ) ) {
		out[n++] = c;
		if( c.start_ms == start ) done++; else { start = c.start_ms; done = 1; }
	}
	return n;
}

int main(void)
{
	SUB_CUE c[8];
	SUB_TRACK *t = open_track( "http://h/a.vtt", "en" );
	int n, tries;

	CHECK( t );
	n = all_cues( t, c, 8 );
	CHECK( n == 2 );
	CHECK( c[0].start_ms == 1500 && c[0].dur_ms == 1500 && !c[0].absolute );
	CHECK( !strcmp( c[0].text, "One\nline two" ) );
	CHECK( c[1].start_ms == 3600000 && !strcmp( c[1].text, "Late" ) );
	CHECK( !strcmp( sub_track_language( t ), "en" ) && !strcmp( sub_track_title( t ), "Title" ) );
	sub_track_close( &t );

	// segments are read in the background; the cue shown in both segments comes once, on the stream timeline
	t = open_track( "http://h/p.m3u8", NULL );
	CHECK( t );
	for( tries = 0; tries < 200; tries++ ) {
		n = all_cues( t, c, 8 );
		if( n >= 3 ) break;
		usleep( 10000 );
	}
	CHECK( n == 3 );
	CHECK( c[0].absolute && c[0].start_ms == 11000 && !strcmp( c[0].text, "A" ) );
	CHECK( c[1].start_ms == 13500 && !strcmp( c[1].text, "Span" ) );
	CHECK( c[2].start_ms == 15000 && !strcmp( c[2].text, "B" ) );
	sub_track_close( &t );

	CHECK( !open_track( "http://h/live.m3u8", NULL ) );
	CHECK( !open_track( "http://h/bad.vtt", NULL ) );
	CHECK( !open_track( "http://h/missing.vtt", NULL ) );
	return fails;
}
'''


@unittest.skipUnless(FFMPEG_PREFIX, 'FFMPEG_PREFIX is needed to build with FFmpeg')
class SubTracksTest(unittest.TestCase):
    def test_cues_segments_and_refusals(self):
        env = dict(os.environ, PKG_CONFIG_PATH=f'{FFMPEG_PREFIX}/lib/pkgconfig')
        libs = subprocess.run(['pkg-config', '--cflags', '--libs', '--static', 'libavutil'],
                              capture_output=True, text=True, check=True, env=env).stdout.split()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 't.c'
            exe = Path(tmp) / 't'
            src.write_text(C_TEST)
            subprocess.run(['gcc', '-std=gnu99', '-fsanitize=address,undefined', '-I', str(ROOT / 'Include'),
                            str(src), str(ROOT / 'Source/sub_tracks.c'), str(ROOT / 'Source/hls_playlist.c'),
                            '-o', str(exe)] + libs + ['-lpthread', '-lm'], check=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()

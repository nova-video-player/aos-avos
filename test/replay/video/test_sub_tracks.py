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

static char *written( const char *url, int64_t start_ms, int *rc )
{
	SUB_SOURCE s = { (char *)url, "en", "Title" };
	static char path[] = "/tmp/sub_tracks_test.vtt";
	char *buffer = calloc( 1, 4096 );
	FILE *f;

	*rc = sub_source_write( &s, NULL, NULL, NULL, start_ms, path );
	f = fopen( path, "rb" );
	if( f ) { fread( buffer, 1, 4095, f ); fclose( f ); remove( path ); }
	return buffer;
}

int main(void)
{
	int rc;
	char *t = written( "http://h/a.vtt", 0, &rc );

	CHECK( rc == 0 );
	// cues in the file keep their text and times; NOTE blocks, backwards cues and settings are gone
	CHECK( strstr( t, "WEBVTT\n\n00:00:01.500 --> 00:00:03.000\nOne\nline two\n\n01:00:00.000 --> 01:00:01.000\nLate\n\n" ) );
	CHECK( !strstr( t, "hidden" ) && !strstr( t, "Backwards" ) && !strstr( t, "align" ) );
	free( t );

	// the segments of an on demand playlist: one file, the cue in both segments once, times from the start
	// of the media (MPEGTS 900000 is 10 s on the timeline of the stream, which starts at 10 s)
	t = written( "http://h/p.m3u8", 10000, &rc );
	CHECK( rc == 0 );
	CHECK( strstr( t, "00:00:01.000 --> 00:00:02.000\nA\n\n00:00:03.500 --> 00:00:04.500\nSpan\n\n00:00:05.000 --> 00:00:06.000\nB\n\n" ) );
	free( t );
	// the stream starts at 0: the same cues are 10 s later
	t = written( "http://h/p.m3u8", 0, &rc );
	CHECK( strstr( t, "00:00:11.000 --> 00:00:12.000\nA\n" ) );
	free( t );

	free( written( "http://h/live.m3u8", 0, &rc ) );
	CHECK( rc != 0 );
	free( written( "http://h/bad.vtt", 0, &rc ) );
	CHECK( rc != 0 );
	free( written( "http://h/missing.vtt", 0, &rc ) );
	CHECK( rc != 0 );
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

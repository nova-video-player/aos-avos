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

from test_sub_text import init_segment, segment, wvtt_sample

ROOT = Path(__file__).resolve().parents[3]
FFMPEG_PREFIX = os.environ.get('FFMPEG_PREFIX')

C_TEST = r'''
#include "sub_tracks.h"
#include "hls_fetch.h"
#include <libavutil/mem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*BINARY*/
static const struct { const char *url; const unsigned char *data; unsigned size; } blobs[] = {
 {"http://h/init.mp4", INIT, sizeof(INIT)}, {"http://h/seg1.m4s", SEG1, sizeof(SEG1)}, {"http://h/seg2.m4s", SEG2, sizeof(SEG2)},
};

static const char *files[][2] = {
 {"http://h/f.m3u8", "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:4,\nseg1.m4s\n#EXTINF:4,\nseg2.m4s\n#EXT-X-ENDLIST\n"},
 {"http://h/t.ttml", "<tt xmlns=\"http://www.w3.org/ns/ttml\"><body><div><p begin=\"1s\" end=\"2s\">One<br/><br/>Two</p></div></body></tt>"},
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
	for( i = 0; i < sizeof(blobs) / sizeof(blobs[0]); i++ ) {
		if( !strcmp( url, blobs[i].url ) ) {
			uint8_t *b = av_malloc( blobs[i].size + 1 );
			memcpy( b, blobs[i].data, blobs[i].size );
			b[blobs[i].size] = 0;
			*size = blobs[i].size;
			if( final_url ) *final_url = strdup( url );
			return b;
		}
	}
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
	CHECK( strstr( t, "WEBVTT\n\n00:00:01.500 --> 00:00:03.000 align:start\nOne\nline two\n\n01:00:00.000 --> 01:00:01.000\nLate\n\n" ) );
	CHECK( !strstr( t, "hidden" ) && !strstr( t, "Backwards" ) );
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

	// TTML: an empty line inside a cue would end it in the file
	t = written( "http://h/t.ttml", 0, &rc );
	CHECK( rc == 0 );
	CHECK( strstr( t, "00:00:01.000 --> 00:00:02.000\nOne\nTwo\n\n" ) );
	free( t );
	// fragmented MP4 text, the init section from the EXT-X-MAP of the playlist; times are on the timeline
	// of the stream (the media starts at 2 s, so the cue of the first second is before it)
	t = written( "http://h/f.m3u8", 2000, &rc );
	CHECK( rc == 0 );
	CHECK( strstr( t, "WEBVTT\n\n00:00:03.000 --> 00:00:04.000\nSecond\n\n" ) );
	free( t );
	// the segments given by a DASH manifest
	{
		char *segs[] = { "http://h/seg2.m4s", "http://h/seg1.m4s" };
		SUB_SOURCE d = { "http://h/none", "en", NULL, "http://h/init.mp4", segs, 2 };
		FILE *f;
		char buffer[512] = {0};

		rc = sub_source_write( &d, NULL, NULL, NULL, 0, "/tmp/sub_tracks_dash.vtt" );
		CHECK( rc == 0 );
		f = fopen( "/tmp/sub_tracks_dash.vtt", "rb" );
		if( f ) { fread( buffer, 1, 511, f ); fclose( f ); remove( "/tmp/sub_tracks_dash.vtt" ); }
		CHECK( strstr( buffer, "00:00:01.000 --> 00:00:02.000 line:0\nFirst\n\n00:00:05.000 --> 00:00:06.000\nSecond\n\n" ) );
	}
	free( written( "http://h/live.m3u8", 0, &rc ) );
	CHECK( rc != 0 );
	free( written( "http://h/bad.vtt", 0, &rc ) );
	CHECK( rc != 0 );
	free( written( "http://h/missing.vtt", 0, &rc ) );
	CHECK( rc != 0 );
	return fails;
}
'''


def c_array(name, data):
    return 'static const unsigned char %s[] = {%s};\n' % (name, ','.join(str(b) for b in data))


def binary_blobs():
    init = init_segment(b'wvtt', 1000)
    seg1 = segment([wvtt_sample('First', 'line:0')], 1000 + 0, [1000])      # 1 s .. 2 s
    seg2 = segment([wvtt_sample('Second')], 5000, [1000])                   # 5 s .. 6 s
    return c_array('INIT', init) + c_array('SEG1', seg1) + c_array('SEG2', seg2)


@unittest.skipUnless(FFMPEG_PREFIX, 'FFMPEG_PREFIX is needed to build with FFmpeg')
class SubTracksTest(unittest.TestCase):
    def test_cues_segments_and_refusals(self):
        env = dict(os.environ, PKG_CONFIG_PATH=f'{FFMPEG_PREFIX}/lib/pkgconfig')
        libs = subprocess.run(['pkg-config', '--cflags', '--libs', '--static', 'libavutil'],
                              capture_output=True, text=True, check=True, env=env).stdout.split()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 't.c'
            exe = Path(tmp) / 't'
            src.write_text(C_TEST.replace('/*BINARY*/', binary_blobs()))
            subprocess.run(['gcc', '-std=gnu99', '-fsanitize=address,undefined', '-I', str(ROOT / 'Include'),
                            str(src), str(ROOT / 'Source/sub_tracks.c'), str(ROOT / 'Source/hls_playlist.c'),
                            str(ROOT / 'Source/sub_text.c'), str(ROOT / 'Source/sub_ttml.c'), str(ROOT / 'Source/sub_mp4.c'), str(ROOT / 'Source/xml_tree.c'), '-I', '/usr/include/libxml2',
                            '-o', str(exe)] + libs + ['-lpthread', '-lm', '-lxml2'], check=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()

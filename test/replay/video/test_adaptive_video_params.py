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

"""The key frames of an adaptive stream tell the size and codec extradata of their quality.

The parser compares them with what the decoder has and opens the decoder again when a quality has another size
or profile (stream_parser_ffmpeg.c, _adaptive_video_changed). Here two qualities of an HLS stream with fMP4
segments are opened one after the other, as the fetcher does at a quality switch.
"""
import functools
import http.server
import os
import shutil
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
FFMPEG_PREFIX = os.environ.get('FFMPEG_PREFIX')
FFMPEG = shutil.which('ffmpeg')

C_TEST = r'''
#include "adaptive_stream.h"
#include "adaptive_fetch.h"
#include <libavcodec/avcodec.h>
#include <stdio.h>
#include <stdlib.h>

static int buffered( void *o ) { return 0; }
static int interrupt( void *o ) { return 0; }

int main( int argc, char **argv )
{
	ADAPTIVE_FETCH_PARAMS params = { .buffered_ms = buffered, .interrupt = interrupt, .max_height = atoi( argv[2] ) };
	const char *why = NULL;
	ADAPTIVE_STREAM *s = adaptive_stream_open( argv[1], &params, &why );
	AVFormatContext *fmt = avformat_alloc_context();
	AVPacket *pkt = av_packet_alloc();
	int keys = 0, video = -1;

	if( !s || adaptive_stream_open_input( s, &fmt, NULL ) < 0 ) { printf( "open failed %s\n", why ? why : "" ); return 1; }
	for( unsigned i = 0; i < fmt->nb_streams; i++ )
		if( fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ) { video = i; break; }
	while( keys < 3 && adaptive_stream_read( s, pkt ) >= 0 ) {
		if( pkt->stream_index == video && (pkt->flags & AV_PKT_FLAG_KEY) ) {
			size_t extra = 0, meta = 0;
			const uint8_t *e = av_packet_get_side_data( pkt, AV_PKT_DATA_NEW_EXTRADATA, &extra );
			const uint8_t *m = av_packet_get_side_data( pkt, AV_PKT_DATA_STRINGS_METADATA, &meta );
			AVDictionary *d = NULL;
			AVDictionaryEntry *size = NULL;
			if( m && av_packet_unpack_dictionary( m, meta, &d ) >= 0 )
				size = av_dict_get( d, ADAPTIVE_VIDEO_SIZE, NULL, 0 );
			const AVCodecParameters *par = fmt->streams[video]->codecpar;
			printf( "key size %s extra %zu same_extra %d data ", size ? size->value : "-", extra,
				e && (int)extra == par->extradata_size && !memcmp( e, par->extradata, extra ) );
			for( size_t i = 0; e && i < extra; i++ )
				printf( "%02x", e[i] );
			printf( "\n" );
			av_dict_free( &d );
			keys++;
		}
		av_packet_unref( pkt );
	}
	adaptive_stream_close_input( s, &fmt );
	adaptive_stream_close( &s );
	av_packet_free( &pkt );
	return 0;
}
'''


@unittest.skipUnless(FFMPEG_PREFIX and FFMPEG, 'FFMPEG_PREFIX and an ffmpeg with libx264 are needed')
class AdaptiveVideoParamsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        www = tmp / 'www'
        www.mkdir()
        for name, width, height, kbit in (('hi', 320, 180, 400), ('lo', 160, 90, 150)):
            cmd = [FFMPEG, '-hide_banner', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i',
                   f'testsrc2=size={width}x{height}:rate=25:duration=6', '-pix_fmt', 'yuv420p', '-c:v', 'libx264',
                   '-preset', 'ultrafast', '-b:v', f'{kbit}k', '-g', '50', '-keyint_min', '50', '-sc_threshold', '0',
                   '-f', 'hls', '-hls_time', '2', '-hls_playlist_type', 'vod', '-hls_segment_type', 'fmp4',
                   '-hls_fmp4_init_filename', f'{name}_init.mp4', '-hls_segment_filename', str(www / f'{name}_%03d.m4s'),
                   str(www / f'{name}.m3u8')]
            if subprocess.run(cmd, capture_output=True).returncode:
                raise unittest.SkipTest('ffmpeg cannot make the test stream (libx264?)')
        (www / 'master.m3u8').write_text(
            '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=500000,RESOLUTION=320x180,CODECS="avc1.42c00d"\nhi.m3u8\n'
            '#EXT-X-STREAM-INF:BANDWIDTH=200000,RESOLUTION=160x90,CODECS="avc1.42c00a"\nlo.m3u8\n')
        class Quiet(http.server.SimpleHTTPRequestHandler):
            def log_message(self, *args):
                pass

        handler = functools.partial(Quiet, directory=str(www))
        cls.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f'http://127.0.0.1:{cls.server.server_port}/master.m3u8'

        src = tmp / 'p.c'
        cls.exe = tmp / 'p'
        src.write_text(C_TEST.replace('#include <stdlib.h>', '#include <stdlib.h>\n#include <string.h>'))
        env = dict(os.environ, PKG_CONFIG_PATH=f'{FFMPEG_PREFIX}/lib/pkgconfig')
        xml = subprocess.run(['pkg-config', '--cflags', '--libs', 'libxml-2.0'], capture_output=True, text=True,
                             check=True).stdout.split()
        libs = subprocess.run(['pkg-config', '--cflags', '--libs', '--static', 'libavformat', 'libavcodec', 'libavutil'],
                              env=env, capture_output=True, text=True, check=True).stdout.split()
        s = ROOT / 'Source'
        sources = ['adaptive_stream.c', 'adaptive_fetch.c', 'stream_manifest.c', 'hls_playlist.c', 'hls_params.c',
                   'dash.c', 'smooth.c', 'xml_tree.c', 'manifest_subtitles.c', 'sub_text.c']
        subprocess.run(['gcc', '-fsanitize=address,undefined', '-D_GNU_SOURCE', '-I', str(ROOT / 'Include'), str(src),
                        *[str(s / f) for f in sources], '-o', str(cls.exe), *libs, '-lpthread', '-lm', *xml],
                       check=True, env=env)

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.tmp.cleanup()

    def keys(self, max_height):
        result = subprocess.run([str(self.exe), self.url, str(max_height)], capture_output=True, text=True,
                                env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), timeout=60)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        return [line for line in result.stdout.splitlines() if line.startswith('key ')]

    def test_key_frames_tell_their_quality(self):
        for height, size in ((1080, '320x180'), (100, '160x90')):
            keys = self.keys(height)
            self.assertEqual(3, len(keys), keys)
            for key in keys:
                self.assertIn(f'key size {size} ', key)
                self.assertNotIn('extra 0 ', key)
                self.assertIn(' same_extra 1 ', key)

    def test_the_qualities_have_other_extradata(self):
        self.assertNotEqual(self.keys(1080)[0].split()[-1], self.keys(100)[0].split()[-1])


if __name__ == '__main__':
    unittest.main()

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
"""Authorization and cookies of a stream go to the server of that stream and nowhere else.

A manifest names files on any host, and servers redirect. The fetcher (adaptive_fetch.c, open_url) adds the
credentials only to a request to the origin they were given for, without following redirects; if that fails
the file is asked for again without them. Two local servers stand for the origin and for a CDN.
"""
import http.server
import os
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
FFMPEG_PREFIX = os.environ.get('FFMPEG_PREFIX')

C_TEST = r'''
#include "adaptive_fetch.h"
#include "http_credentials.h"
#include <stdio.h>

static int interrupt( void *o ) { return 0; }

int main( int argc, char **argv )
{
	AVDictionary *http = NULL;
	size_t size = 0;
	char *final_url = NULL;
	uint8_t *body;

	av_dict_set( &http, "user_agent", "test", 0 );
	av_dict_set( &http, "headers", "X-Plain: yes\r\n", 0 );
	http_credentials_keep( &http, argv[1], "Authorization: Bearer secret\r\nCookie: sid=1\r\n" );
	body = hls_http_get( http, interrupt, NULL, argv[2], -1, -1, 1024, &size, &final_url );
	printf( "%s\n", body ? (char *)body : "FAILED" );
	return body ? 0 : 1;
}
'''


class Recorder(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.seen.append((self.path, dict(self.headers)))
        target = self.server.redirects.get(self.path)
        if target:
            self.send_response(302)
            self.send_header('Location', target)
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        body = f'{self.server.name}{self.path}'.encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def start(name):
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Recorder)
    server.name, server.seen, server.redirects = name, [], {}
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


@unittest.skipUnless(FFMPEG_PREFIX, 'FFMPEG_PREFIX is needed')
class HttpCredentialsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        src = tmp / 'p.c'
        cls.exe = tmp / 'p'
        src.write_text(C_TEST)
        env = dict(os.environ, PKG_CONFIG_PATH=f'{FFMPEG_PREFIX}/lib/pkgconfig')
        xml = subprocess.run(['pkg-config', '--cflags', '--libs', 'libxml-2.0'], capture_output=True, text=True,
                             check=True).stdout.split()
        libs = subprocess.run(['pkg-config', '--cflags', '--libs', '--static', 'libavformat', 'libavcodec', 'libavutil'],
                              env=env, capture_output=True, text=True, check=True).stdout.split()
        s = ROOT / 'Source'
        sources = ['adaptive_fetch.c', 'hls_playlist.c', 'hls_params.c', 'xml_tree.c', 'sub_text.c', 'stream_manifest.c',
                   'dash.c', 'smooth.c', 'manifest_subtitles.c', 'adaptive_stream.c']
        subprocess.run(['gcc', '-D_GNU_SOURCE', '-I', str(ROOT / 'Include'), str(src), *[str(s / f) for f in sources],
                        '-o', str(cls.exe), *libs, '-lpthread', '-lm', *xml], check=True, env=env)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def setUp(self):
        self.origin, self.cdn = start('origin'), start('cdn')
        self.addCleanup(self.origin.shutdown)
        self.addCleanup(self.cdn.shutdown)

    def url(self, server, path):
        return f'http://127.0.0.1:{server.server_port}{path}'

    def get(self, stream, request):
        result = subprocess.run([str(self.exe), stream, request], capture_output=True, text=True, timeout=60)
        return result.returncode, result.stdout.strip()

    @staticmethod
    def has_credentials(headers):
        return any(name.lower() in ('authorization', 'cookie') for name in headers)

    def test_the_origin_gets_them(self):
        code, body = self.get(self.url(self.origin, '/m.m3u8'), self.url(self.origin, '/seg1.ts'))
        self.assertEqual((0, 'origin/seg1.ts'), (code, body))
        headers = self.origin.seen[0][1]
        self.assertEqual('Bearer secret', headers['Authorization'])
        self.assertEqual('sid=1', headers['Cookie'])
        self.assertEqual('yes', headers['X-Plain'])

    def test_another_host_gets_none(self):
        code, body = self.get(self.url(self.origin, '/m.m3u8'), self.url(self.cdn, '/seg1.ts'))
        self.assertEqual((0, 'cdn/seg1.ts'), (code, body))
        self.assertEqual(1, len(self.cdn.seen))
        self.assertFalse(self.has_credentials(self.cdn.seen[0][1]), self.cdn.seen)
        self.assertEqual('yes', self.cdn.seen[0][1]['X-Plain'])

    def test_a_redirect_to_another_host_gets_none(self):
        self.origin.redirects['/seg1.ts'] = self.url(self.cdn, '/signed/seg1.ts')
        code, body = self.get(self.url(self.origin, '/m.m3u8'), self.url(self.origin, '/seg1.ts'))
        self.assertEqual((0, 'cdn/signed/seg1.ts'), (code, body))
        self.assertTrue(self.cdn.seen)
        for _, headers in self.cdn.seen:
            self.assertFalse(self.has_credentials(headers), self.cdn.seen)

    def test_a_redirect_chain_through_the_origin_gets_none_elsewhere(self):
        self.origin.redirects['/a'] = self.url(self.cdn, '/b')
        self.cdn.redirects['/b'] = self.url(self.origin, '/c')
        code, body = self.get(self.url(self.origin, '/m.m3u8'), self.url(self.origin, '/a'))
        self.assertEqual((0, 'origin/c'), (code, body))
        self.assertFalse(self.has_credentials(self.cdn.seen[0][1]))
        self.assertFalse(self.has_credentials(self.origin.seen[-1][1]), self.origin.seen)


if __name__ == '__main__':
    unittest.main()

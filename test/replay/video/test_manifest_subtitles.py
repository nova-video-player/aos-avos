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


"""Subtitles: the translation of WebVTT cue text, and the subtitles of manifests (WebVTT, TTML, MP4 text) as files."""
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
FFMPEG_PREFIX = os.environ.get('FFMPEG_PREFIX')

C_TEST = r"""
#include "sub_text.h"
#include "manifest_subtitles.h"
#include "adaptive_fetch.h"
#include <libavutil/mem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *dir;

// The files of the server are the files of a directory: http://h/name is dir/name
uint8_t *hls_http_get( const AVDictionary *http, int (*interrupt)( void * ), void *opaque, const char *url,
		int64_t offset, int64_t length, size_t max, size_t *size, char **final_url )
{
	char path[512];
	FILE *f;
	uint8_t *b;
	long n;

	if( strncmp( url, "http://h/", 9 ) )
		return NULL;
	snprintf( path, sizeof(path), "%s/%s", dir, url + 9 );
	f = fopen( path, "rb" );
	if( !f )
		return NULL;
	fseek( f, 0, SEEK_END );
	n = ftell( f );
	fseek( f, 0, SEEK_SET );
	b = av_malloc( n + 1 );
	if( fread( b, 1, n, f ) != (size_t)n )
		exit( 2 );
	b[n] = 0;
	fclose( f );
	*size = n;
	if( final_url )
		*final_url = strdup( url );
	return b;
}

int main( int argc, char **argv )
{
	if( !strcmp( argv[1], "vtt" ) ) {
		char *t = sub_vtt_cue_to_ass( argv[2], argc > 3 ? argv[3] : NULL );
		for( char *p = t; *p; p++ )
			putchar( *p == '\n' ? '|' : *p );
		putchar( '\n' );
		free( t );
		return 0;
	}
	{
		// write <dir> <media start ms> <name> [init segment...]: the subtitle file made of a source
		SUB_SOURCE s = { 0 };
		char url[256], *segments[16];
		char buffer[8192] = { 0 };
		FILE *f;
		int rc, i;

		dir = argv[2];
		snprintf( url, sizeof(url), "http://h/%s", argv[4] );
		s.url = url;
		s.language = "en";
		if( argc > 5 ) {
			s.init = strcmp( argv[5], "-" ) ? strdup( "http://h/init.mp4" ) : NULL;
			for( i = 6; i < argc && s.nb_segments < 16; i++ ) {
				segments[s.nb_segments] = malloc( 300 );
				snprintf( segments[s.nb_segments++], 300, "http://h/%s", argv[i] );
			}
			s.segments = segments;
		}
		if( getenv( "TIMESCALE" ) )
			s.timescale = (uint32_t)atol( getenv( "TIMESCALE" ) );
		rc = sub_source_write( &s, NULL, NULL, NULL, atoll( argv[3] ), "/tmp/manifest_subtitles_test.vtt" );
		f = fopen( "/tmp/manifest_subtitles_test.vtt", "rb" );
		if( f ) {
			size_t n = fread( buffer, 1, sizeof(buffer) - 1, f );
			buffer[n] = 0;
			fclose( f );
			remove( "/tmp/manifest_subtitles_test.vtt" );
		}
		if( rc ) {
			puts( "refused" );
			for( i = 0; i < s.nb_segments; i++ )
				free( segments[i] );
			free( s.init );
			return 0;
		}
		for( char *p = buffer; *p; p++ )
			putchar( *p == '\n' ? '|' : *p );
		putchar( '\n' );
		for( i = 0; i < s.nb_segments; i++ )
			free( segments[i] );
		free( s.init );
	}
	return 0;
}
"""

def box(kind, payload=b''):
    return struct.pack('>I4s', 8 + len(payload), kind) + payload


def full(kind, version_flags, payload):
    return box(kind, struct.pack('>I', version_flags) + payload)


def init_segment(fmt, timescale):
    mdhd = full(b'mdhd', 0, struct.pack('>IIII', 0, 0, timescale, 0) + b'\x55\xc4\x00\x00')
    entry = box(fmt, b'\0' * 6 + struct.pack('>H', 1))
    stsd = full(b'stsd', 0, struct.pack('>I', 1) + entry)
    moov = box(b'moov', box(b'trak', box(b'mdia', mdhd + box(b'minf', box(b'stbl', stsd)))))
    return box(b'ftyp', b'iso6\0\0\0\0iso6') + moov


def segment(samples, base_time, timescale_durations):
    """samples: list of bytes; timescale_durations: durations in the track time scale."""
    mdat_payload = b''.join(samples)
    tfhd = full(b'tfhd', 0x020000, struct.pack('>I', 1))
    tfdt = full(b'tfdt', 0x01000000, struct.pack('>Q', base_time))
    count = len(samples)
    # flags: data offset, duration, size
    trun_body = struct.pack('>I', count) + b'\0\0\0\0'
    for s, d in zip(samples, timescale_durations):
        trun_body += struct.pack('>II', d, len(s))
    trun = full(b'trun', 0x000301, trun_body)
    traf_size = 8 + len(tfhd) + len(tfdt) + len(trun)
    moof_size = 8 + 8 + 16 + traf_size - 8  # placeholder, fixed below
    mfhd = full(b'mfhd', 0, struct.pack('>I', 1))
    moof_len = 8 + len(mfhd) + traf_size
    trun_body = struct.pack('>I', count) + struct.pack('>i', moof_len + 8)
    for s, d in zip(samples, timescale_durations):
        trun_body += struct.pack('>II', d, len(s))
    trun = full(b'trun', 0x000301, trun_body)
    traf = box(b'traf', tfhd + tfdt + trun)
    moof = box(b'moof', mfhd + traf)
    assert len(moof) == moof_len
    return box(b'styp', b'msdh\0\0\0\0msdh') + moof + box(b'mdat', mdat_payload)


def wvtt_sample(text, settings=None):
    inner = box(b'payl', text.encode())
    if settings:
        inner = box(b'sttg', settings.encode()) + inner
    return box(b'vttc', inner)


TTML = """<?xml version="1.0" encoding="UTF-8"?>
<tt xmlns="http://www.w3.org/ns/ttml" xmlns:tts="http://www.w3.org/ns/ttml#styling"
    xmlns:ttp="http://www.w3.org/ns/ttml#parameter" xml:lang="en" ttp:tickRate="10000000" ttp:frameRate="25">
 <head>
  <styling>
   <style xml:id="yellow" tts:color="yellow"/>
   <style xml:id="ital" tts:fontStyle="italic"/>
   <style xml:id="c" tts:textAlign="center"/>
  </styling>
  <layout>
   <region xml:id="top" tts:origin="10% 10%" tts:extent="80% 20%" tts:displayAlign="before"/>
   <region xml:id="bot" tts:origin="10% 70%" tts:extent="80% 20%" tts:displayAlign="after"/>
  </layout>
 </head>
 <body region="bot"><div begin="00:00:10.000">
  <p begin="00:00:01.500" end="00:00:03.000">Hello <span style="yellow">yellow <span style="ital">both</span></span>
     world<br/>second {line}</p>
  <p begin="5s" dur="2s" region="top" tts:textAlign="right"><span tts:fontWeight="bold" tts:textDecoration="underline">Top</span></p>
  <p begin="50000000t" end="60000000t" tts:color="#FF0000">Ticks &amp; red</p>
  <p begin="00:00:20:10" end="00:00:21:00" tts:color="rgb(0,128,255)">Frames</p>
  <p begin="1500ms" end="2s" style="c">   </p>
 </div></body>
</tt>
"""



def vtt_file(*cues, header='WEBVTT\n'):
    return (header + '\n' + '\n\n'.join(cues) + '\n').encode()


class SubTracksTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not FFMPEG_PREFIX:
            raise unittest.SkipTest('FFMPEG_PREFIX is needed to build with FFmpeg')
        env = dict(os.environ, PKG_CONFIG_PATH=f'{FFMPEG_PREFIX}/lib/pkgconfig')
        libs = subprocess.run(['pkg-config', '--cflags', '--libs', '--static', 'libavutil', 'libxml-2.0'],
                              capture_output=True, text=True, check=True, env=env).stdout.split()
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        src = tmp / 't.c'
        cls.exe = tmp / 't'
        src.write_text(C_TEST)
        subprocess.run(['gcc', '-std=gnu99', '-fsanitize=address,undefined', '-I', str(ROOT / 'Include'), str(src),
                        str(ROOT / 'Source/manifest_subtitles.c'), str(ROOT / 'Source/sub_text.c'),
                        str(ROOT / 'Source/hls_playlist.c'), str(ROOT / 'Source/xml_tree.c'),
                        '-o', str(cls.exe)] + libs + ['-lpthread', '-lm'], check=True)
        cls.files = tmp / 'files'
        cls.files.mkdir()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_exe(self, *args, **env):
        result = subprocess.run([str(self.exe), *args], capture_output=True, text=True, env=dict(os.environ, **env))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout.rstrip('\n')

    def put(self, name, data):
        (self.files / name).write_bytes(data.encode() if isinstance(data, str) else data)

    def write(self, name, start=0, *segments, **env):
        return self.run_exe('write', str(self.files), str(start), name, *segments, **env)

    # -- the translation of the text of a WebVTT cue

    def test_vtt_tags_and_settings(self):
        v = lambda *a: self.run_exe('vtt', *a)
        self.assertEqual(v('<b>Bold</b> <i>it<u>al</u></i> &amp; <c.yellow>y</c> {x}\nnext', 'line:10% align:end'),
                         '{\\an9}{\\b1}Bold{\\b0} {\\i1}it{\\u1}al{\\i0\\u0} & {\\c&H00FFFF&}y{\\c} \uff5bx\uff5d|next')
        self.assertEqual(v('plain'), 'plain')
        self.assertEqual(v('a', 'line:50% position:10%'), '{\\an4}a')
        self.assertEqual(v('a', 'line:-1'), 'a')
        self.assertEqual(v('a', 'line:0'), '{\\an8}a')
        self.assertEqual(v('<v Bob>Hi</v>'), 'Bob: Hi')
        # blocks of ASS that are in the text stay, colours of TTML are such blocks
        self.assertEqual(v('{\\c&H0000FF&}red{\\c}'), '{\\c&H0000FF&}red{\\c}')

    # -- WebVTT files and playlists

    def test_vtt_file(self):
        self.put('a.vtt', b'\xef\xbb\xbfWEBVTT\r\n\r\nNOTE hidden\r\n\r\n1\r\n00:01.500 --> 00:03.000 align:start\r\nOne\r\nline two\r\n\r\n'
                 b'01:00:00.000 --> 01:00:01.000\r\nLate\r\n\r\n00:05.000 --> 00:04.000\r\nBackwards\r\n')
        # kept as written, with the settings; no NOTE, no backwards cue
        self.assertEqual(self.write('a.vtt'), 'WEBVTT||00:00:01.500 --> 00:00:03.000 align:start|One|line two||'
                         '01:00:00.000 --> 01:00:01.000|Late||')

    def test_playlist_segments(self):
        m = 'WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:900000,LOCAL:00:00:00.000\n\n'
        self.put('p.m3u8', '#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\ns0.vtt\n#EXTINF:4,\ns1.vtt\n#EXT-X-ENDLIST\n')
        self.put('s0.vtt', m + '00:00:01.000 --> 00:00:02.000\nA\n\n00:00:03.500 --> 00:00:04.500\nSpan\n')
        self.put('s1.vtt', m + '00:00:03.500 --> 00:00:04.500\nSpan\n\n00:00:05.000 --> 00:00:06.000\nB\n')
        # MPEGTS 900000 is 10 s on the timeline of the stream, which starts at 10 s: times from the start of the media,
        # the cue that is in both segments once
        self.assertEqual(self.write('p.m3u8', 10000), 'WEBVTT||00:00:01.000 --> 00:00:02.000|A||'
                         '00:00:03.500 --> 00:00:04.500|Span||00:00:05.000 --> 00:00:06.000|B||')
        # the stream starts at 0: 10 s later
        self.assertIn('00:00:11.000 --> 00:00:12.000|A|', self.write('p.m3u8', 0))

    def test_refused(self):
        self.put('live.m3u8', '#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\ns0.vtt\n')
        self.put('bad.vtt', 'not webvtt at all')
        self.put('badmp4', box(b'ftyp', b'iso6') + b'garbage')
        for name in ('live.m3u8', 'bad.vtt', 'missing.vtt', 'badmp4'):
            self.assertEqual(self.write(name), 'refused', name)

    # -- TTML

    def test_ttml(self):
        self.put('t.ttml', TTML)
        # the div begins at 10 s; 25 frames per second; 10 million ticks per second; the empty paragraph is dropped
        # settings are those of a cue; the colours blocks of ASS, the rest tags of WebVTT
        self.assertEqual(self.write('t.ttml'),
                         'WEBVTT||00:00:11.500 --> 00:00:13.000|Hello {\\c&H00FFFF&}yellow <i>both</i>{\\c} world|second \uff5bline\uff5d||'
                         '00:00:15.000 --> 00:00:17.000 line:0% align:end|<b><u>Top</u></b>||'
                         '00:00:15.000 --> 00:00:16.000|{\\c&H0000FF&}Ticks &amp; red{\\c}||'
                         '00:00:30.400 --> 00:00:31.000|{\\c&HFF8000&}Frames{\\c}||')

    def test_ttml_one_line_break_per_cue(self):
        self.put('b.ttml', '<tt xmlns="http://www.w3.org/ns/ttml"><body><div><p begin="1s" end="2s">One<br/><br/>Two</p></div></body></tt>')
        self.assertEqual(self.write('b.ttml'), 'WEBVTT||00:00:01.000 --> 00:00:02.000|One|Two||')

    # -- MP4 text

    def test_wvtt_segments(self):
        self.put('init.mp4', init_segment(b'wvtt', 1000))
        self.put('seg1.m4s', segment([wvtt_sample('<i>One</i>', 'line:10%'), box(b'vtte'), wvtt_sample('Two')], 5000, [1000, 500, 2000]))
        self.put('seg2.m4s', segment([wvtt_sample('Three')], 20000, [1000]))
        # the segments of a manifest, given in any order; times on the timeline of the stream, the media starts at 2 s
        out = self.write('none', 2000, 'init', 'seg2.m4s', 'seg1.m4s')
        self.assertEqual(out, 'WEBVTT||00:00:03.000 --> 00:00:04.000 line:10%|<i>One</i>||00:00:04.500 --> 00:00:06.500|Two||'
                         '00:00:18.000 --> 00:00:19.000|Three||')

    def test_playlist_with_map(self):
        self.put('init.mp4', init_segment(b'wvtt', 1000))
        self.put('seg1.m4s', segment([wvtt_sample('First', 'line:0')], 1000, [1000]))
        self.put('seg2.m4s', segment([wvtt_sample('Second')], 5000, [1000]))
        self.put('f.m3u8', '#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MAP:URI="init.mp4"\n#EXTINF:4,\nseg1.m4s\n#EXTINF:4,\nseg2.m4s\n#EXT-X-ENDLIST\n')
        # the init section from the EXT-X-MAP; the media starts at 2 s: the cue of the first second is before it
        self.assertEqual(self.write('f.m3u8', 2000), 'WEBVTT||00:00:03.000 --> 00:00:04.000|Second||')
        self.assertEqual(self.write('f.m3u8', 0), 'WEBVTT||00:00:01.000 --> 00:00:02.000 line:0|First||00:00:05.000 --> 00:00:06.000|Second||')

    def test_stpp_segments(self):
        self.put('init.mp4', init_segment(b'stpp', 90000))
        doc = ('<tt xmlns="http://www.w3.org/ns/ttml"><body><div><p begin="00:00:07.000" end="00:00:08.000">Hi &lt;</p>'
               '</div></body></tt>').encode()
        self.put('seg1.m4s', segment([doc], 630000, [90000]))
        self.assertEqual(self.write('none', 0, 'init', 'seg1.m4s'), 'WEBVTT||00:00:07.000 --> 00:00:08.000|Hi &lt;||')
        # a file that holds its own moov
        self.put('whole.mp4', (self.files / 'init.mp4').read_bytes() + (self.files / 'seg1.m4s').read_bytes())
        self.assertEqual(self.write('whole.mp4'), 'WEBVTT||00:00:07.000 --> 00:00:08.000|Hi &lt;||')

    def test_smooth_streaming_ttml_fragments(self):
        # fragments without an initialization section, TTML documents as samples, the time scale from the manifest
        doc1 = ('<tt xmlns="http://www.w3.org/ns/ttml"><body><div><p begin="00:00:07.000" end="00:00:08.000">One</p>'
                '</div></body></tt>').encode()
        doc2 = ('<tt xmlns="http://www.w3.org/ns/ttml"><body><div><p begin="00:00:12.500" end="00:00:14.000">Two</p>'
                '</div></body></tt>').encode()
        self.put('f1.m4s', segment([doc1], 60000000, [100000000]))
        self.put('f2.m4s', segment([doc2], 100000000, [100000000]))
        self.assertEqual(self.write('none', 0, '-', 'f2.m4s', 'f1.m4s', TIMESCALE='10000000'),
                         'WEBVTT||00:00:07.000 --> 00:00:08.000|One||00:00:12.500 --> 00:00:14.000|Two||')
        # without the time scale they are not text of a known kind
        self.assertEqual(self.write('none', 0, '-', 'f1.m4s'), 'refused')

    def test_truncated_mp4(self):
        self.put('init.mp4', init_segment(b'wvtt', 1000))
        seg = segment([wvtt_sample('x')], 0, [1000])
        self.put('cut.m4s', seg[:-3])
        self.assertEqual(self.write('none', 0, 'init', 'cut.m4s'), 'refused')


if __name__ == '__main__':
    unittest.main()

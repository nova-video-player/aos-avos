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


"""Subtitle text of manifests as ASS override blocks: WebVTT, TTML, wvtt and stpp samples in MP4."""
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]

C_TEST = r"""
#include "sub_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void show( void *ctx, int64_t s, int64_t e, const char *text, const char *settings )
{
	(void)ctx;
	printf( "%lld %lld ", (long long)s, (long long)e );
	for( ; *text; text++ )
		putchar( *text == '\n' ? '|' : *text );
	if( settings )
		printf( " @%s", settings );
	putchar( '\n' );
}

static char *slurp( const char *path, size_t *size )
{
	FILE *f = fopen( path, "rb" );
	char *b;
	fseek( f, 0, SEEK_END );
	*size = ftell( f );
	fseek( f, 0, SEEK_SET );
	b = malloc( *size + 1 );
	if( fread( b, 1, *size, f ) != *size ) exit( 2 );
	b[*size] = 0;
	fclose( f );
	return b;
}

int main( int argc, char **argv )
{
	size_t size, size2;
	char *a, *b;
	int n;

	if( !strcmp( argv[1], "vtt" ) ) {
		char *t = sub_vtt_cue_to_ass( argv[2], argc > 3 ? argv[3] : NULL );
		for( char *p = t; *p; p++ ) putchar( *p == '\n' ? '|' : *p );
		putchar( '\n' );
		free( t );
		return 0;
	}
	a = slurp( argv[2], &size );
	if( !strcmp( argv[1], "ttml" ) ) {
		n = sub_ttml_parse( a, show, NULL );
	} else {
		b = argc > 3 ? slurp( argv[3], &size2 ) : NULL;
		n = sub_mp4_text_parse( b ? (uint8_t *)a : NULL, size, b ? (uint8_t *)b : (uint8_t *)a, b ? size2 : size, show, NULL );
		free( b );
	}
	printf( "count %d\n", n );
	free( a );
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


def run(*args):
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 't.c'
        exe = Path(tmp) / 't'
        src.write_text(C_TEST)
        subprocess.run(['gcc', '-std=gnu99', '-fsanitize=address,undefined', '-I', str(ROOT / 'Include'),
                        '-I', '/usr/include/libxml2', str(src), str(ROOT / 'Source/sub_text.c'), str(ROOT / 'Source/sub_ttml.c'),
                        str(ROOT / 'Source/sub_mp4.c'), str(ROOT / 'Source/xml_tree.c'),
                        '-o', str(exe), '-lxml2'], check=True)
        paths = []
        for i, a in enumerate(args):
            if isinstance(a, tuple):
                p = Path(tmp) / f'f{i}'
                p.write_bytes(a[0])
                paths.append(str(p))
            else:
                paths.append(a)
        result = subprocess.run([str(exe)] + paths, capture_output=True, text=True)
        assert result.returncode == 0, result.stdout + result.stderr
        return result.stdout.splitlines()


class SubTextTest(unittest.TestCase):
    def test_vtt_tags_and_settings(self):
        out = run('vtt', '<b>Bold</b> <i>it<u>al</u></i> &amp; <c.yellow>y</c> {x}\nnext', 'line:10% align:end')[0]
        self.assertEqual(out, '{\\an9}{\\b1}Bold{\\b0} {\\i1}it{\\u1}al{\\i0\\u0} & {\\c&H00FFFF&}y{\\c} \uff5bx\uff5d|next')
        self.assertEqual(run('vtt', 'plain')[0], 'plain')
        self.assertEqual(run('vtt', 'a', 'line:50% position:10%')[0], '{\\an4}a')
        self.assertEqual(run('vtt', 'a', 'line:-1')[0], 'a')
        self.assertEqual(run('vtt', 'a', 'line:0')[0], '{\\an8}a')
        self.assertEqual(run('vtt', '<v Bob>Hi</v>')[0], 'Bob: Hi')

    def test_ttml(self):
        # the div begins at 10 s; 25 frames per second; 10 million ticks per second; the empty paragraph is dropped
        self.assertEqual(run('ttml', (TTML.encode(),)), [
            '11500 13000 Hello {\\c&H00FFFF&}yellow {\\i1}both {\\i0\\c}world|second \uff5bline\uff5d',
            '15000 17000 {\\an9}{\\b1\\u1}Top',
            '15000 16000 {\\c&H0000FF&}Ticks &amp; red',
            '30400 31000 {\\c&HFF8000&}Frames',
            'count 4'])

    def test_ttml_refused(self):
        self.assertEqual(run('ttml', (b'<html><body/></html>',))[-1], 'count -1')
        self.assertEqual(run('ttml', (b'WEBVTT',))[-1], 'count -1')

    def test_wvtt(self):
        init = init_segment(b'wvtt', 1000)
        samples = [wvtt_sample('<i>One</i>', 'line:10%'), box(b'vtte'), wvtt_sample('Two')]
        seg = segment(samples, 5000, [1000, 500, 2000])
        out = run('mp4', (init,), (seg,))
        self.assertEqual(out, ['5000 6000 <i>One</i> @line:10%', '6500 8500 Two', 'count 2'])
        # a file that holds its own moov
        self.assertEqual(run('mp4', (init + seg,))[-1], 'count 2')

    def test_stpp(self):
        init = init_segment(b'stpp', 90000)
        doc = ('<tt xmlns="http://www.w3.org/ns/ttml"><body><div><p begin="00:00:07.000" end="00:00:08.000">Hi</p>'
               '</div></body></tt>').encode()
        seg = segment([doc], 630000, [90000])
        self.assertEqual(run('mp4', (init,), (seg,)), ['7000 8000 Hi', 'count 1'])

    def test_garbage_is_refused(self):
        self.assertEqual(run('mp4', (b'not an mp4 at all',))[-1], 'count -1')
        init = init_segment(b'wvtt', 1000)
        seg = segment([wvtt_sample('x')], 0, [1000])
        # truncated in the middle of the sample: no crash, nothing out
        self.assertIn(run('mp4', (init,), (seg[:-3],))[-1], ('count 0', 'count -1'))


if __name__ == '__main__':
    unittest.main()

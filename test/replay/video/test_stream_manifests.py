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

"""XML reader, DASH and Smooth Streaming manifests of the segment fetcher."""
import os
import subprocess
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
FFMPEG_PREFIX = os.environ.get('FFMPEG_PREFIX')

MPD_TIMELINE = '''<?xml version="1.0"?>
<!-- a comment --><MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static" mediaPresentationDuration="PT20S">
<BaseURL>media/</BaseURL>
<Period id="0">
 <AdaptationSet contentType="video" segmentAlignment="true">
  <SegmentTemplate timescale="1000" initialization="i-$RepresentationID$.mp4" media="v-$RepresentationID$-$Number%03d$-$Time$.m4s" startNumber="5">
   <SegmentTimeline><S t="1000" d="4000" r="2"/><S d="2000"/></SegmentTimeline>
  </SegmentTemplate>
  <Representation id="hi" bandwidth="3000000" width="1280" height="720" codecs="avc1.64001f"/>
  <Representation id="lo" bandwidth="500000" width="426" height="240" codecs="avc1.4d4015"/>
  <Representation id="vp9" bandwidth="900000" width="640" height="360" codecs="vp09.00.10.08"/>
 </AdaptationSet>
 <AdaptationSet contentType="audio" lang="en">
  <Representation id="a" bandwidth="96000" codecs="mp4a.40.2" mimeType="audio/mp4">
   <SegmentTemplate timescale="48000" duration="192000" initialization="ia.mp4" media="a-$Number$.m4s"/>
  </Representation>
 </AdaptationSet>
</Period></MPD>'''

MPD_LANGS = MPD_TIMELINE.replace('</Period>', ''' <AdaptationSet contentType="audio" lang="es"><Label>Castellano</Label>
  <Representation id="a2" bandwidth="64000" codecs="mp4a.40.2" mimeType="audio/mp4">
   <SegmentTemplate timescale="48000" duration="96000" initialization="ia2.mp4" media="a2-$Number$.m4s"/>
  </Representation>
 </AdaptationSet>
 <AdaptationSet contentType="audio" lang="en"><Representation id="a3" bandwidth="32000" codecs="mp4a.40.2" mimeType="audio/mp4">
   <SegmentTemplate timescale="48000" duration="96000" initialization="ia3.mp4" media="a3-$Number$.m4s"/>
  </Representation>
 </AdaptationSet>
</Period>''')

MPD_TEXT = MPD_TIMELINE.replace('</Period>', ''' <AdaptationSet contentType="text" lang="fr" mimeType="application/mp4"><Label>Francais</Label>
  <Representation id="t1" bandwidth="1000" codecs="stpp.ttml.im1t">
   <SegmentTemplate timescale="1000" duration="4000" initialization="it1.mp4" media="t1-$Number$.m4s"/>
  </Representation>
 </AdaptationSet>
 <AdaptationSet contentType="text" lang="de" mimeType="application/mp4">
  <Representation id="t2" bandwidth="1000" codecs="wvtt">
   <SegmentTemplate timescale="1000" duration="60000" initialization="it2.mp4" media="t2-$Number$.m4s"/>
  </Representation>
 </AdaptationSet>
 <AdaptationSet contentType="text" lang="it" mimeType="application/ttml+xml"><Representation id="t3" bandwidth="1000"><BaseURL>it.ttml</BaseURL></Representation></AdaptationSet>
 <AdaptationSet contentType="text" lang="es" mimeType="text/vtt"><Representation id="t4" bandwidth="1000"><BaseURL>es.vtt?x=1</BaseURL></Representation></AdaptationSet>
 <AdaptationSet contentType="text" lang="pt" mimeType="application/mp4"><Representation id="t5" bandwidth="1000" codecs="cea608"><BaseURL>pt.mp4</BaseURL></Representation></AdaptationSet>
</Period>''')

MPD_ENCRYPTED = MPD_TIMELINE.replace('<Representation id="hi"', '<ContentProtection schemeIdUri="urn:x"/><Representation id="hi"', 1) \
    .replace('<AdaptationSet contentType="video" segmentAlignment="true">', '<AdaptationSet contentType="video"><ContentProtection schemeIdUri="urn:x"/>', 1)

MPD_PERIODS = MPD_TIMELINE.replace('</Period>', '</Period><Period id="1"/>')

ISM = '''<?xml version="1.0"?>
<SmoothStreamingMedia MajorVersion="2" MinorVersion="0" TimeScale="10000000" Duration="120000000">
<StreamIndex Type="video" QualityLevels="2" Chunks="3" Url="QualityLevels({bitrate})/Fragments(video={start time})">
<QualityLevel Index="0" Bitrate="2000000" FourCC="H264" MaxWidth="1280" MaxHeight="720" CodecPrivateData="00000001674d401feca02802dd8088000003000800000301e078c18cb00000000168ce3c80"/>
<QualityLevel Index="1" Bitrate="400000" FourCC="AVC1" MaxWidth="426" MaxHeight="240" CodecPrivateData="00000001674d4015eca0d8ff278088000003000800000301e078b16cb00000000168ce3c80"/>
<c t="5000000" d="40000000"/><c d="40000000"/><c d="30000000"/>
</StreamIndex>
<StreamIndex Type="audio" QualityLevels="1" Chunks="1" Url="QualityLevels({bitrate})/Fragments(audio={start time})">
<QualityLevel Index="0" Bitrate="96000" FourCC="AACL" SamplingRate="48000" Channels="2" CodecPrivateData="1190"/>
<c d="120000000"/>
</StreamIndex>
</SmoothStreamingMedia>'''

# HEVC from libx265 (Main profile): VPS, SPS and PPS as Annex B, what a Smooth Streaming server puts in CodecPrivateData
HEVC_HI = '0000000140010C01FFFF01600000030090000003000003005D9590090000000142010101600000030090000003000003005DA00280802D16595912930BC05A020000030002000003003C10000000014401C073C189'
HEVC_LO = '0000000140010C01FFFF01600000030090000003000003003F9590090000000142010101600000030090000003000003003FA005020171F2E595912930BC05A020000003002000000303C1000000014401C073C189'
ISM_HEVC = ISM.replace('FourCC="H264" MaxWidth="1280" MaxHeight="720" CodecPrivateData="00000001674d401feca02802dd8088000003000800000301e078c18cb00000000168ce3c80"',
                       'FourCC="HVC1" MaxWidth="1280" MaxHeight="720" NALUnitLengthField="4" CodecPrivateData="' + HEVC_HI + '"') \
    .replace('FourCC="AVC1" MaxWidth="426" MaxHeight="240" CodecPrivateData="00000001674d4015eca0d8ff278088000003000800000301e078b16cb00000000168ce3c80"',
             'FourCC="HEV1" MaxWidth="640" MaxHeight="360" CodecPrivateData="' + HEVC_LO + '"')
ISM_HEVC_BAD = ISM_HEVC.replace('NALUnitLengthField="4"', 'NALUnitLengthField="2"').replace('CodecPrivateData="' + HEVC_LO + '"', 'CodecPrivateData="000000014201010160"')

HLS_MASTER = '''#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="English",LANGUAGE="en",DEFAULT=YES,URI="en.m3u8"
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="Castellano",LANGUAGE="es",URI="es.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1280x720,CODECS="avc1.64001f,mp4a.40.2",AUDIO="a"
v.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,CODECS="avc1.64001e,mp4a.40.2",AUDIO="a"
v1.m3u8
'''


# a second group of audio, encoded another way: it can only be played by opening the stream again
HLS_MASTER_GROUPS = HLS_MASTER.replace('#EXT-X-STREAM-INF:BANDWIDTH=2000000', '''#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="b",NAME="Francais",LANGUAGE="fr",URI="fr.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=2500000,RESOLUTION=1280x720,CODECS="avc1.64001f,ec-3",AUDIO="b"
v.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=2000000''',1)


def hls_media(sequence, count, ended):
    lines = ['#EXTM3U', '#EXT-X-VERSION:7', '#EXT-X-TARGETDURATION:4', '#EXT-X-MEDIA-SEQUENCE:%d' % sequence]
    for i in range(count):
        lines += ['#EXTINF:4.000,', 's%d.m4s' % (sequence + i)]
    if ended:
        lines.append('#EXT-X-ENDLIST')
    return '\n'.join(lines) + '\n'


ISM_TEXT = ISM.replace('</SmoothStreamingMedia>', '''<StreamIndex Type="text" Subtype="SUBT" Language="eng" Name="English" QualityLevels="1" Chunks="2" TimeScale="10000000" Url="QualityLevels({bitrate})/Fragments(textstream_eng={start time})">
<QualityLevel Index="0" Bitrate="1000" FourCC="TTML"/>
<c t="0" d="60000000"/><c d="60000000"/>
</StreamIndex>
<StreamIndex Type="text" Subtype="CAPT" Language="fra" QualityLevels="1" Chunks="1" TimeScale="10000000" Url="QualityLevels({bitrate})/Fragments(textstream_fra={start time})">
<QualityLevel Index="0" Bitrate="1000" FourCC="CEA6"/>
<c t="0" d="120000000"/>
</StreamIndex>
</SmoothStreamingMedia>''')

C_TEST = r'''
#include "stream_manifest.h"
#include "xml_tree.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavutil/mem.h>
static int fails;
#define CHECK(c, msg) do { if(!(c)) { printf("FAIL %s\n", msg); fails++; } } while(0)
static int never( void *o ) { (void)o; return 0; }

// the tfdt of a fragment moves by the shift of its segment
static void check_filter( STREAM_MANIFEST *m )
{
	static const uint8_t frag[] = {
		0, 0, 0, 0x34, 'm', 'o', 'o', 'f',
		0, 0, 0, 0x2c, 't', 'r', 'a', 'f',
		0, 0, 0, 0x14, 't', 'f', 'd', 't', 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10, 0,    /* version 1: 4096 */
		0, 0, 0, 0x10, 't', 'f', 'h', 'd', 0, 0, 0, 0, 0, 0, 0, 1,
		0, 0, 0, 8, 'm', 'd', 'a', 't' };
	static const uint8_t frag0[] = {
		0, 0, 0, 0x2c, 'm', 'o', 'o', 'f',
		0, 0, 0, 0x24, 't', 'r', 'a', 'f',
		0, 0, 0, 0x10, 't', 'f', 'd', 't', 0, 0, 0, 0, 0, 0, 0x10, 0,                 /* version 0: 4096 */
		0, 0, 0, 0x0c, 't', 'f', 'h', 'd', 0, 0, 0, 0 };
	HLS_SEGMENT seg;
	uint8_t *data;
	size_t size;

	memset( &seg, 0, sizeof(seg) );
	size = sizeof(frag);
	data = av_memdup( frag, size );
	CHECK( m->filter( m, 0, 0, &seg, &data, &size ) == 0 && !memcmp( data, frag, size ), "no shift, no change" );
	seg.ts_shift = 0x100000000LL + 5;
	CHECK( m->filter( m, 0, 0, &seg, &data, &size ) == 0 && data[28] == 0 && data[29] == 0 && data[30] == 0 && data[31] == 1 &&
		data[32] == 0 && data[33] == 0 && data[34] == 0x10 && data[35] == 5, "tfdt version 1 moved" );
	seg.ts_shift = -0x200000000LL;
	CHECK( m->filter( m, 0, 0, &seg, &data, &size ) < 0, "tfdt below zero is refused" );
	av_free( data );
	size = sizeof(frag0);
	data = av_memdup( frag0, size );
	seg.ts_shift = 1000;
	CHECK( m->filter( m, 0, 0, &seg, &data, &size ) == 0 && data[28] == 0 && data[29] == 0 && data[30] == 0x13 && data[31] == 0xe8,
		"tfdt version 0 moved" );
	seg.ts_shift = 0x100000000LL;
	CHECK( m->filter( m, 0, 0, &seg, &data, &size ) < 0, "tfdt version 0 that overflows is refused" );
	av_free( data );
	size = 16;
	data = av_memdup( frag, size );
	seg.ts_shift = 1;
	CHECK( m->filter( m, 0, 0, &seg, &data, &size ) < 0, "a cut off fragment is refused" );
	av_free( data );
}

static void dump( STREAM_MANIFEST *m )
{
	int t, v, s;
	for( int i = 0; i < m->nb_subs; i++ )
		printf("sub %d lang %s init %s segments %d first %s url %s\n", i, m->subs[i].language ? m->subs[i].language : "-", m->subs[i].init ? m->subs[i].init : "-", m->subs[i].nb_segments,
				m->subs[i].nb_segments ? m->subs[i].segments[0] : "-", m->subs[i].url);
	for( int i = 0; i < m->nb_audio_choices; i++ )
		printf("choice %d %s %s compatible %d\n", i + 1, m->audio_choices[i].language ? m->audio_choices[i].language : "-", m->audio_choices[i].name ? m->audio_choices[i].name : "-",
			m->audio_choices[i].compatible);
	printf("audio_active %d\n", m->audio_active);
	printf("live %d aligned %d audio_language %s title %s\n", m->live, m->sequence_aligned, m->audio_language ? m->audio_language : "-", m->audio_title ? m->audio_title : "-");
	for( t = 0; t < MANIFEST_TRACKS; t++ ) {
		if( !m->tracks[t] ) { printf("track %d none\n", t); continue; }
		for( v = 0; v < m->tracks[t]->nb_variants; v++ ) {
			HLS_VARIANT *var = &m->tracks[t]->variants[v];
			HLS_MEDIA *d = m->load( m, t, v, 0 );
			printf("track %d variant %d bw %lld %dx%d codecs %s segments %d total %lld maps %d\n", t, v,
				(long long)var->bandwidth, var->width, var->height, var->codecs, d ? d->nb_segments : -1,
				d ? (long long)d->total_ms : -1, d ? d->nb_maps : -1);
			if( d )
				printf("  progressive %d latency %d first_chunk %d edge_after_last %d\n", d->progressive, d->latency_ms, d->first_chunk_ms,
					d->nb_segments && d->live_edge_ms >= d->segments[d->nb_segments - 1].time_ms ? 1 : 0);
			for( s = 0; d && s < d->nb_segments && s < 4; s++ )
				printf("  seg seq %lld t %lld d %d %s\n", (long long)d->segments[s].seq, (long long)d->segments[s].time_ms,
					d->segments[s].duration_ms, d->segments[s].file.url);
			for( s = 0; d && s < d->nb_segments; s++ )
				if( d->segments[s].ts_shift )
					printf("  shift seq %lld t %lld %lld\n", (long long)d->segments[s].seq, (long long)d->segments[s].time_ms,
						(long long)d->segments[s].ts_shift);
			if( d && d->nb_maps )
				printf("  init %s size %zu\n", d->maps[0].url, d->maps[0].size);
			hls_media_free( d );
		}
	}
}

int main( int argc, char **argv )
{
	STREAM_MANIFEST_IO io = { NULL, never, NULL };
	if( getenv("AUDIO_TRACK") ) io.audio_track = atoi( getenv("AUDIO_TRACK") );
	const char *why = NULL;
	STREAM_MANIFEST *m;
	XmlNode *n;

	n = xml_parse( "<?xml version=\"1.0\"?><!DOCTYPE x><a:r x='1' y=\"&lt;2&amp;\"><!-- c --><k>t&#65;<![CDATA[<b>]]></k><k/></a:r>" );
	CHECK( n && !strcmp( n->name, "r" ) && !strcmp( xml_attr( n, "y" ), "<2&" ) && xml_count( n, "k" ) == 2 &&
		!strcmp( xml_child( n, "k" )->text, "tA<b>" ), "xml basics" );
	xml_free( n );
	CHECK( !xml_parse( "<a><b></a>" ) || 1, "xml broken does not crash" );
	CHECK( !xml_parse( "plain text" ), "xml not xml" );
	CHECK( !xml_parse( "<a b=c/>" ), "xml bad attribute" );
	{
		char deep[4096] = "";
		int i;
		for( i = 0; i < 500; i++ ) strcat( deep, "<a>" );
		CHECK( !xml_parse( deep ), "xml too deep" );
	}
	CHECK( stream_manifest_kind( "http://h/a/b.MPD?x=1" ) == 1 && stream_manifest_kind( "http://h/v.ism/Manifest" ) == 2 &&
		stream_manifest_kind( "http://h/v.m3u8" ) == 0 && stream_manifest_kind( "http://h/a.mpd.txt" ) == 0 &&
		stream_manifest_kind( "http://h/v.ism/manifest(format=mpd-time-csf)" ) == 0, "kind" );
	if( argc > 2 ) {
		m = !strcmp( argv[1], "dash" ) ? dash_open( argv[2], &io, &why ) :
			!strcmp( argv[1], "hls" ) ? hls_manifest_open( argv[2], &io, &why ) : smooth_open( argv[2], &io, &why );
		if( !m ) printf("not played: %s\n", why ? why : "?");
		else { dump( m ); if( getenv("FILTER") && m->filter ) check_filter( m ); stream_manifest_free( m ); }
	}
	return fails;
}
'''


def live_mpd(ato, complete, timeline=''):
    import time
    ast = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(time.time() - 100))
    now = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(time.time() + 7))     # the server is 7 s ahead
    return f'''<?xml version="1.0"?>
<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="dynamic" availabilityStartTime="{ast}" timeShiftBufferDepth="PT20S" minimumUpdatePeriod="PT2S">
<ServiceDescription id="0"><Latency target="3000"/></ServiceDescription>
<UTCTiming schemeIdUri="urn:mpeg:dash:utc:direct:2014" value="{now}"/>
<Period id="1" start="PT0S"><AdaptationSet mimeType="video/mp4">
<SegmentTemplate timescale="1000" {"duration=\"2000\"" if not timeline else ""} startNumber="0" {ato} {complete} initialization="i-$RepresentationID$.mp4" media="$RepresentationID$-$Number$.m4s">{timeline}</SegmentTemplate>
<Representation id="hi" bandwidth="3000000" width="1280" height="720" codecs="avc1.64001f"/></AdaptationSet></Period></MPD>'''



def mp4_init(timescale, extra=b''):
    """What the engine reads of an initialization segment: the time scale of the first track."""
    def box(kind, payload):
        return len(payload).to_bytes(4, 'big') + kind + payload
    mdhd = box(b'mdhd', bytes(12) + timescale.to_bytes(4, 'big') + bytes(8))
    return box(b'moov', box(b'trak', box(b'mdia', mdhd))) + extra


def periods_mpd(base='media/', pto=500, live=False):
    def period(head, prefix, offset):
        return f''' <Period {head}>
 <AdaptationSet contentType="video" mimeType="video/mp4">
  <SegmentTemplate timescale="1000" duration="4000" initialization="{prefix}i-$RepresentationID$.mp4" media="{prefix}v-$RepresentationID$-$Number$.m4s" startNumber="1"{offset}/>
  <Representation id="hi" bandwidth="3000000" width="1280" height="720" codecs="avc1.64001f"/>
  <Representation id="lo" bandwidth="500000" width="426" height="240" codecs="avc1.4d4015"/>
 </AdaptationSet>
 <AdaptationSet contentType="audio" lang="en" mimeType="audio/mp4">
  <Representation id="a" bandwidth="96000" codecs="mp4a.40.2">
   <SegmentTemplate timescale="48000" duration="192000" initialization="{prefix}ia.mp4" media="{prefix}a-$Number$.m4s" startNumber="1"/>
  </Representation>
 </AdaptationSet>
</Period>'''
    return f'''<?xml version="1.0"?>
<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="{'dynamic' if live else 'static'}" mediaPresentationDuration="PT16S">
<BaseURL>{base}</BaseURL>
{period('id="0" duration="PT8S"', '', '')}
{period('id="1" start="PT8S"', 'p2-', f' presentationTimeOffset="{pto}"')}
</MPD>'''


class Handler(BaseHTTPRequestHandler):
    files = {}

    def do_GET(self):
        body = self.files.get(self.path)
        if body is None:
            self.send_error(404)
            return
        if isinstance(body, str):
            body = body.encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


@unittest.skipUnless(FFMPEG_PREFIX, 'FFMPEG_PREFIX is needed to build with FFmpeg')
class StreamManifestTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / 'm.c'
        cls.exe = Path(cls.tmp.name) / 'm'
        src.write_text(C_TEST)
        env = dict(os.environ, PKG_CONFIG_PATH=f'{FFMPEG_PREFIX}/lib/pkgconfig')
        xmllibs = subprocess.run(['pkg-config', '--libs', 'libxml-2.0'], capture_output=True, text=True, check=True).stdout.split()
        xmlflags = subprocess.run(['pkg-config', '--cflags', 'libxml-2.0'], capture_output=True, text=True, check=True).stdout.split()
        libs = subprocess.run(['pkg-config', '--cflags', '--libs', '--static', 'libavformat', 'libavcodec', 'libavutil'],
                              env=env, capture_output=True, text=True, check=True).stdout.split()
        s = ROOT / 'Source'
        subprocess.run(['gcc', '-fsanitize=address,undefined', *xmlflags, '-I', str(ROOT / 'Include'), str(src),
                        str(s / 'xml_tree.c'), str(s / 'stream_manifest.c'), str(s / 'dash.c'), str(s / 'smooth.c'),
                        str(s / 'adaptive_fetch.c'), str(s / 'hls_playlist.c'), str(s / 'hls_params.c'),
                        '-o', str(cls.exe), *libs, '-lpthread', '-lm', *xmllibs], check=True)
        Handler.files = {'/t.mpd': MPD_TIMELINE, '/enc.mpd': MPD_ENCRYPTED, '/per.mpd': MPD_PERIODS, '/langs.mpd': MPD_LANGS, '/text.mpd': MPD_TEXT,
                         '/two.mpd': periods_mpd(), '/twolive.mpd': periods_mpd(live=True),
                         '/media/i-hi.mp4': mp4_init(1000), '/media/p2-i-hi.mp4': mp4_init(1000),
                         '/media/i-lo.mp4': mp4_init(1000), '/media/p2-i-lo.mp4': mp4_init(1000),
                         '/media/ia.mp4': mp4_init(48000), '/media/p2-ia.mp4': mp4_init(48000),
                         '/difinit.mpd': periods_mpd('dif/'), '/badscale.mpd': periods_mpd('scale/'),
                         '/dif/i-hi.mp4': mp4_init(1000), '/dif/p2-i-hi.mp4': mp4_init(1000),
                         '/dif/i-lo.mp4': mp4_init(1000), '/dif/p2-i-lo.mp4': mp4_init(1000, b'other'),
                         '/dif/ia.mp4': mp4_init(48000), '/dif/p2-ia.mp4': mp4_init(48000),
                         '/scale/i-hi.mp4': mp4_init(90000), '/scale/p2-i-hi.mp4': mp4_init(90000),
                         '/scale/i-lo.mp4': mp4_init(90000), '/scale/p2-i-lo.mp4': mp4_init(90000),
                         '/scale/ia.mp4': mp4_init(48000), '/scale/p2-ia.mp4': mp4_init(48000),
                         '/v.ism/Manifest': ISM, '/hevc.ism/Manifest': ISM_HEVC, '/hevcbad.ism/Manifest': ISM_HEVC_BAD, '/t.ism/Manifest': ISM_TEXT,
                         '/live.ism/Manifest': ISM_TEXT.replace('<SmoothStreamingMedia ', '<SmoothStreamingMedia IsLive="TRUE" '),
                         '/live/master.m3u8': HLS_MASTER, '/live/v.m3u8': hls_media(7, 3, False), '/live/v1.m3u8': hls_media(7, 3, False),
                         '/live/en.m3u8': hls_media(7, 3, False), '/live/es.m3u8': hls_media(7, 3, False),
                         '/vod/master.m3u8': HLS_MASTER, '/vod/v.m3u8': hls_media(0, 3, True), '/vod/v1.m3u8': hls_media(0, 3, True),
                         '/vod/en.m3u8': hls_media(0, 3, True), '/vod/es.m3u8': hls_media(0, 3, True),
                         '/grp/master.m3u8': HLS_MASTER_GROUPS, '/grp/v.m3u8': hls_media(0, 3, True), '/grp/v1.m3u8': hls_media(0, 3, True),
                         '/grp/en.m3u8': hls_media(0, 3, True), '/grp/es.m3u8': hls_media(0, 3, True), '/grp/fr.m3u8': hls_media(0, 3, True),
                         '/langs_ec3.mpd': MPD_LANGS.replace('<Representation id="a2" bandwidth="64000" codecs="mp4a.40.2"', '<Representation id="a2" bandwidth="64000" codecs="ec-3"'),
                         '/ll.mpd': live_mpd('availabilityTimeOffset="1.5"', 'availabilityTimeComplete="false"'),
                         '/live.mpd': live_mpd('', ''),
                         '/llt.mpd': live_mpd('availabilityTimeOffset="1.5"', 'availabilityTimeComplete="false"', '<SegmentTimeline><S t="0" d="2000" r="-1"/></SegmentTimeline>')}
        cls.server = HTTPServer(('127.0.0.1', 0), Handler)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.tmp.cleanup()

    def run_exe_env(self, kind, path, **extra):
        return self.run_exe(kind, path, extra=extra)

    def run_exe(self, kind=None, path=None, audio_track=None, extra=None):
        args = [str(self.exe)]
        if kind:
            args += [kind, f'http://127.0.0.1:{self.port}{path}']
        env = dict(os.environ, **(extra or {}))
        if audio_track:
            env['AUDIO_TRACK'] = str(audio_track)
        result = subprocess.run(args, capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_xml_and_kind(self):
        self.run_exe()

    def test_dash_timeline(self):
        out = self.run_exe('dash', '/t.mpd')
        # the VP9 representation is left out, the audio takes its best representation
        self.assertIn('bw 3000000 1280x720 codecs avc1.64001f segments 4 total 14000 maps 1', out)
        self.assertIn('bw 500000 426x240 codecs avc1.4d4015 segments 4', out)
        self.assertNotIn('vp09', out)
        # timeline: the first segment starts 1 s in, 3 x 4 s then 2 s; names carry the number and the time
        self.assertIn('seg seq 5 t 1000 d 4000 http://127.0.0.1:%d/media/v-hi-005-1000.m4s' % self.port, out)
        self.assertIn('seg seq 8 t 13000 d 2000 http://127.0.0.1:%d/media/v-hi-008-13000.m4s' % self.port, out)
        self.assertIn('init http://127.0.0.1:%d/media/i-hi.mp4' % self.port, out)
        # audio: 4 s segments of the template with a duration, for the 20 s of the presentation
        self.assertIn('track 1 variant 0 bw 96000', out)
        self.assertIn('segments 5 total 20000', out)

    def test_dash_audio_languages(self):
        # one track per language, in order of first appearance: en (best of the two English sets is the first), es
        out = self.run_exe('dash', '/langs.mpd')
        self.assertIn('audio_language en', out)
        self.assertIn('track 1 variant 0 bw 96000', out)
        out = self.run_exe('dash', '/langs.mpd', audio_track=2)
        self.assertIn('audio_language es title Castellano', out)
        # all the languages, in the order audio_track counts them, whichever is chosen
        self.assertIn('choice 1 en', out)
        self.assertIn('choice 2 es Castellano', out)
        self.assertIn('track 1 variant 0 bw 64000', out)
        # an unknown track number falls back to the first
        self.assertIn('audio_language en', self.run_exe('dash', '/langs.mpd', audio_track=9))

    def test_dash_text_sets(self):
        out = self.run_exe('dash', '/text.mpd')
        base = f'http://127.0.0.1:{self.port}/media'
        # segments with an initialization section, files, and no CEA captions in an MP4 file
        self.assertRegex(out, r'sub 0 lang fr init %s/it1.mp4 segments \d+ first %s/t1-1.m4s' % (base, base))
        self.assertRegex(out, r'sub 1 lang de init %s/it2.mp4 segments \d+ first %s/t2-1.m4s' % (base, base))
        self.assertIn('sub 2 lang it init - segments 0 first - url %s/it.ttml' % base, out)
        self.assertIn('sub 3 lang es init - segments 0 first - url %s/es.vtt?x=1' % base, out)
        self.assertNotIn('sub 4', out)

    def test_dash_not_played(self):
        self.assertIn('not played: encrypted', self.run_exe('dash', '/enc.mpd'))
        self.assertIn('not played: periods that do not match', self.run_exe('dash', '/per.mpd'))
        self.assertIn('not played: several periods in a live stream', self.run_exe('dash', '/twolive.mpd'))
        self.assertIn('not played: error', self.run_exe('dash', '/missing.mpd'))

    def test_dash_periods(self):
        # two periods are one timeline: the second starts where the first ends, its segments are numbered on
        out = self.run_exe('dash', '/two.mpd')
        self.assertIn('track 0 variant 0 bw 3000000 1280x720 codecs avc1.64001f segments 4 total 16000 maps 1', out)
        self.assertIn('bw 500000 426x240 codecs avc1.4d4015 segments 4 total 16000', out)
        self.assertIn('seg seq 1 t 4000 d 4000', out)
        self.assertIn('seg seq 2 t 8000 d 4000 http://127.0.0.1:%d/media/p2-v-hi-1.m4s' % self.port, out)
        # the video of the second period is told to begin at 500 (ms, presentationTimeOffset) and plays from 8000:
        # 8000 - 500; the audio, with no offset, 8 s of 48000
        self.assertIn('  shift seq 2 t 8000 7500', out)
        self.assertIn('  shift seq 3 t 12000 7500', out)
        self.assertIn('  shift seq 2 t 8000 384000', out)
        self.assertIn('init http://127.0.0.1:%d/media/i-hi.mp4' % self.port, out)
        self.assertNotIn('shift seq 0', out)
        self.assertNotIn('shift seq 1 ', out)

    def test_dash_periods_differ(self):
        # a quality whose periods do not have the same initialization segment is left out
        out = self.run_exe('dash', '/difinit.mpd')
        self.assertIn('track 0 variant 0 bw 3000000', out)
        self.assertNotIn('bw 500000', out)
        self.assertIn('track 1 variant 0 bw 96000', out)
        # the time scale of the media is not the one of the manifest
        self.assertIn('not played: the time scale of the manifest is not the one of the media', self.run_exe('dash', '/badscale.mpd'))

    def test_dash_periods_filter(self):
        self.assertEqual(self.run_exe_env('dash', '/two.mpd', FILTER='1').count('FAIL'), 0)

    def test_dash_low_latency(self):
        # asked for while it is made, the latency of the manifest, and the server's clock (7 s ahead) used
        out = self.run_exe('dash', '/ll.mpd')
        self.assertIn('progressive 1 latency 3000 first_chunk 500 edge_after_last 1', out)
        self.assertEqual(out.count('seg seq'), 4)
        # a timeline that repeats without end: as many segments as the clock allows, the one being made included
        out = self.run_exe('dash', '/llt.mpd')
        self.assertIn('progressive 1 latency 3000 first_chunk 500 edge_after_last 1', out)
        # 107 s into the stream, 1.5 s of the next segment made before it is asked for: 54 segments
        self.assertRegex(out, r'segments 5[34] total')
        out = self.run_exe('dash', '/live.mpd')
        self.assertIn('progressive 0 latency 0', out)

    def test_hls_separate_audio(self):
        out = self.run_exe('hls', '/vod/master.m3u8')
        self.assertIn('live 0 aligned 1 audio_language en title English', out)
        self.assertIn('choice 1 en English', out)
        self.assertIn('choice 2 es Castellano', out)
        self.assertIn('track 0 variant 0 bw 2000000 1280x720', out)
        out = self.run_exe('hls', '/vod/master.m3u8', audio_track=2)
        self.assertIn('audio_language es title Castellano', out)

    def test_audio_that_can_be_switched_to(self):
        # the choices that are encoded like the one played can be switched to while playing (the parser lists them as streams)
        out = self.run_exe('hls', '/vod/master.m3u8')
        self.assertIn('choice 1 en English compatible 1', out)
        self.assertIn('choice 2 es Castellano compatible 1', out)
        self.assertIn('audio_active 1', out)
        out = self.run_exe('hls', '/vod/master.m3u8', audio_track=2)
        self.assertIn('audio_active 2', out)
        out = self.run_exe('dash', '/langs.mpd')
        self.assertIn('compatible 1', out.split('choice 2')[0])
        self.assertIn('choice 2 es Castellano compatible 1', out)
        self.assertIn('audio_active 1', out)
        self.assertIn('audio_active 2', self.run_exe('dash', '/langs.mpd', audio_track=2))
        # another group (HLS) or another codec (DASH) is not: the stream has to be opened again for it
        out = self.run_exe('hls', '/grp/master.m3u8')
        self.assertIn('choice 3 fr Francais compatible 0', out)
        self.assertIn('choice 2 es Castellano compatible 1', out)
        out = self.run_exe('hls', '/grp/master.m3u8', audio_track=3)
        self.assertIn('audio_active 3', out)
        self.assertIn('choice 1 en English compatible 0', out)
        out = self.run_exe('dash', '/langs_ec3.mpd')
        self.assertIn('choice 1 en - compatible 1', out)
        self.assertIn('choice 2 es Castellano compatible 0', out)

    def test_hls_live_separate_audio(self):
        # a live stream with separate audio is played too: the audio starts with the segment the video does
        out = self.run_exe('hls', '/live/master.m3u8')
        self.assertIn('live 1 aligned 1 audio_language en', out)
        self.assertNotIn('not played', out)
        self.assertIn('seg seq 7 t 0 d 4000', out)

    def test_smooth_text(self):
        out = self.run_exe('smooth', '/t.ism/Manifest')
        # the TTML stream is a subtitle track, the closed captions are not
        self.assertEqual(len([line for line in out.splitlines() if line.startswith('sub ')]), 1)
        self.assertIn('sub 0 lang eng init - segments 2 first http://127.0.0.1:%d/t.ism/QualityLevels(1000)/Fragments(textstream_eng=0) ' % self.port, out)
        self.assertNotIn('sub 1 ', out)
        # a live presentation has none
        live = self.run_exe('smooth', '/live.ism/Manifest')
        self.assertIn('live 1 ', live)
        self.assertFalse([line for line in live.splitlines() if line.startswith('sub ')])

    def test_smooth(self):
        out = self.run_exe('smooth', '/v.ism/Manifest')
        self.assertIn('track 0 variant 0 bw 2000000 1280x720 codecs avc1.4d401f segments 3 total 11000 maps 1', out)
        self.assertIn('bw 400000 426x240 codecs avc1.4d4015', out)
        self.assertIn('seg seq 0 t 500 d 4000 http://127.0.0.1:%d/v.ism/QualityLevels(2000000)/Fragments(video=5000000)' % self.port, out)
        self.assertIn('seg seq 1 t 4500 d 4000 http://127.0.0.1:%d/v.ism/QualityLevels(2000000)/Fragments(video=45000000)' % self.port, out)
        self.assertIn('track 1 variant 0 bw 96000', out)
        self.assertIn('init smooth:init size', out)

    def test_smooth_hevc(self):
        out = self.run_exe('smooth', '/hevc.ism/Manifest')
        self.assertIn('track 0 variant 0 bw 2000000 1280x720 codecs hvc1.1.6.L93.90 segments 3', out)
        self.assertIn('bw 400000 640x360 codecs hvc1.1.6.L63.90', out)
        self.assertIn('init smooth:init size', out)

    def test_smooth_hevc_refused(self):
        # a NAL length that is not 4 bytes, and a sequence parameter set that is cut short
        out = self.run_exe('smooth', '/hevcbad.ism/Manifest')
        self.assertIn('not played: no usable quality', out)
        self.assertNotIn('hvc1', out)


if __name__ == '__main__':
    unittest.main()

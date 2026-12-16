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

"""HLS playlist parsing and URL resolution of the segment fetcher."""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]

C_TEST = r'''
#include "hls_playlist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int fails;
#define EQ(b,r,e) do{char*x=hls_resolve_url(b,r);if(strcmp(x,e)){printf("FAIL %s + %s -> %s (want %s)\n",b,r,x,e);fails++;}free(x);}while(0)
int main(void){
 EQ("http://h/a/b/m.m3u8","s1.ts","http://h/a/b/s1.ts");
 EQ("http://h/a/b/m.m3u8?x=1","s1.ts?y=2","http://h/a/b/s1.ts?y=2");
 EQ("http://h/a/b/m.m3u8","../c/s.ts","http://h/a/c/s.ts");
 EQ("http://h/a/b/m.m3u8","../../../s.ts","http://h/s.ts");
 EQ("http://h/a/b/m.m3u8","/s.ts","http://h/s.ts");
 EQ("http://h/a/b/m.m3u8","./s.ts","http://h/a/b/s.ts");
 EQ("http://h/a/b/m.m3u8","//o/x.ts","http://o/x.ts");
 EQ("https://h:8080/m.m3u8","https://o/x.ts","https://o/x.ts");
 EQ("http://h","x.ts","http://h/x.ts");
 EQ("http://h/a/m.m3u8","?q=1","http://h/a/m.m3u8?q=1");
 EQ("http://h/a/b/m.m3u8","sub/","http://h/a/b/sub/");
 EQ("http://h/a/b/m.m3u8","..","http://h/a/");
 const char *master="#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=3200000,AVERAGE-BANDWIDTH=2900000,RESOLUTION=1280x720,CODECS=\"avc1.64001f,mp4a.40.2\"\nv/720.m3u8\r\n#EXT-X-STREAM-INF:BANDWIDTH=520000,RESOLUTION=426x240\nlow.m3u8?a=b\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",URI=\"au.m3u8\"\n";
 HLS_MASTER*m=hls_parse_master(master,"http://h/x/master.m3u8");
 if(m->nb_variants!=2||m->variants[0].bandwidth!=3200000||m->variants[0].height!=720||strcmp(m->variants[0].url,"http://h/x/v/720.m3u8")||strcmp(m->variants[0].codecs,"avc1.64001f,mp4a.40.2")||m->variants[0].average!=2900000||strcmp(m->variants[1].url,"http://h/x/low.m3u8?a=b")||!m->separate_audio){puts("FAIL master");fails++;}
 hls_master_free(m);
 const char *media="#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:10\n#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"800@0\"\n#EXTINF:4.000,\n#EXT-X-BYTERANGE:1000@800\nf.mp4\n#EXTINF:3.5,\n#EXT-X-BYTERANGE:500\nf.mp4\n#EXT-X-DISCONTINUITY\n#EXTINF:2,\ns3.m4s\n#EXT-X-ENDLIST\n";
 HLS_MEDIA*d=hls_parse_media(media,"http://h/p/m.m3u8");
 if(!d||d->nb_segments!=3||d->first_seq!=10||d->target_ms!=4000||!d->ended||d->total_ms!=9500||d->segments[0].file.offset!=800||d->segments[1].file.offset!=1800||d->segments[1].file.length!=500||d->segments[2].discontinuity!=1||d->segments[2].file.offset!=-1||d->segments[1].seq!=11||d->nb_maps!=1||d->maps[0].length!=800||d->segments[0].map!=0||d->discontinuities!=1){puts("FAIL media");fails++;}
 hls_media_free(d);
 if(hls_playlist_kind(master)!=0||hls_playlist_kind(media)!=1||hls_playlist_kind("junk")!=-1){puts("FAIL kind");fails++;}
 return fails;}
'''


class HlsPlaylistTest(unittest.TestCase):
    def test_playlists_and_urls(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'pl.c'
            exe = Path(tmp) / 'pl'
            src.write_text(C_TEST)
            subprocess.run(['gcc', '-fsanitize=address,undefined', '-I', str(ROOT / 'Include'),
                            str(src), str(ROOT / 'Source/hls_playlist.c'), '-o', str(exe)],
                           check=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()

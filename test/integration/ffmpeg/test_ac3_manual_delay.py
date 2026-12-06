"""Compare the recoder bitstream with independently shifted reference PCM."""
import array
import os
from pathlib import Path
import random
import shlex
import struct
import subprocess
import tempfile
import unittest

from paths import INCLUDE_DIR, REPO_ROOT, SOURCE_DIR


# Input records contain a picker delay and 10 ms of interleaved S16 at 48 kHz.
# A negative delay emulates a seek. Keep pre-seek packets out of the comparison.
HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "global.h"
#include "stream_filter_audio.h"
#include "ac3_recode.h"
STREAM_FILTER_AUDIO *stream_filter_audio_ac3_new(const int *delay_ms);
void libavos_set_ac3_recode_target_stereo(int stereo) { (void)stereo; }
int main(int argc, char **argv) {
    assert(argc == 2);
    int channels = atoi(argv[1]), target = 0, input_frames = 0, encoded = 0;
    assert(channels == 2 || channels == 6);
    int16_t pcm[480 * 6];
    STREAM_FILTER_AUDIO *f = stream_filter_audio_ac3_new(&target);
    int32_t setting;
    while (fread(&setting, sizeof(setting), 1, stdin)) {
        if (setting < 0) {
            assert(f->flush(f) == 0 && !encoded);
            input_frames = 0;
            continue;
        }
        target = setting;
        assert(fread(pcm, sizeof(*pcm) * channels, 480, stdin) == 480);
        AUDIO_FRAME frame = {.data=(void *)pcm, .format=WAVE_FORMAT_PCM, .channels=channels,
            .size=480*channels*2, .bits=16, .samplesPerSec=48000};
        assert(f->filter(f, &frame) == 0);
        if (frame.size) assert(fwrite(frame.data, 1, frame.size, stdout) == (size_t)frame.size);
        encoded += frame.fakeSize/(channels*2);
        input_frames += 480;
        assert(encoded == input_frames / 1536 * 1536);
        assert(f->delay(f) == (1536 + input_frames % 1536) * 1000 / 48000);
    }
    for (;;) {
        AUDIO_FRAME frame;
        assert(f->drain(f, &frame, 1) == 0);
        if (!frame.size) break;
        assert(fwrite(frame.data, 1, frame.size, stdout) == (size_t)frame.size);
    }
    f->delete(f);
    return 0;
}
'''


class Ac3ManualDelayTest(unittest.TestCase):
    def test_live_delay_seek_and_eof(self):
        flags = shlex.split(subprocess.check_output(
            ['pkg-config', '--cflags', '--libs', 'libavcodec', 'libavutil', 'libswresample'], text=True))
        with tempfile.TemporaryDirectory() as work:
            harness = Path(work) / 'encode.c'
            harness.write_text(HARNESS)
            binary = harness.with_suffix('')
            subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-DSTANDALONE',
                            '-DCONFIG_RELEASE', '-DCONFIG_FFMPEG_AUDIO', '-I' + str(INCLUDE_DIR),
                            '-I' + str(REPO_ROOT / 'common/Include'), str(harness),
                            str(SOURCE_DIR / 'stream_filter_audio_ac3.c'), '-o', str(binary), *flags], check=True)

            for channels in (2, 6):
                rng = random.Random(2038)
                blocks = [array.array('h', (rng.randrange(-10000, 10001) for _ in range(480 * channels))).tobytes()
                          for _ in range(62)]
                silence = bytes(len(blocks[0]))

                def encode(records):
                    data = b''.join(struct.pack('=i', delay) + block for delay, block in records)
                    return subprocess.check_output([str(binary), str(channels)], input=data)

                # 0 -> 100 -> 50 -> 0 ms while playing, then +20 ms before EOF.
                settings = [0]*10 + [100]*20 + [50]*20 + [0]*10 + [20]*2
                reference = (blocks[:10] + [silence]*10 + blocks[10:20] + blocks[25:45]
                             + blocks[50:60] + [silence]*2 + blocks[60:])
                expected = encode((0, block) for block in reference)
                self.assertTrue(expected)
                self.assertEqual(encode(zip(settings, blocks)), expected)

                # A seek discards held sound. Even a clip shorter than the
                # maximum delay must play its final samples, after the silence.
                records = [(2000, blocks[0]), (-1, b''), (2000, blocks[1])]
                self.assertEqual(encode(records), encode((0, b) for b in [silence]*200 + blocks[1:2]))

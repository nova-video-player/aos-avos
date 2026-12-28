"""Recognize AV1 key frames coded as a hidden frame plus a shown overlay."""
import unittest

from native_replay import extract, run_c, source


class Av1HiddenKeyframeTest(unittest.TestCase):
    def test_hidden_key_must_refresh_every_slot_and_be_followed_by_a_shown_frame(self):
        parser = source('stream_parser_ffmpeg.c')
        start = parser.index('// Bounds-checked MSB-first reader for AV1 headers')
        detector = (parser[start:parser.index('static int _av1_has_hidden_key(')]
                    + extract(parser, 'static int _av1_has_hidden_key('))
        run_c(r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
''' + detector + r'''
/* OBU headers with obu_has_size_field set */
#define TD    0x12, 0x00                /* temporal delimiter */
/* sequence header written by aomenc: 1280x720, order hints, per-frame screen content tools */
#define SEQ   0x0a, 0x0b, 0x00, 0x00, 0x00, 0x2d, 0x4c, 0xff, 0xb3, 0xcc, 0xaf, 0x90, 0x04
/* same with aomenc --timing-info=model: decoder model info and buffer removal times */
#define SEQ_MODEL 0x0a, 0x1e, \
    0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x61, 0x78, 0x00, 0x00, 0x00, 0x0a, 0x53, \
    0x00, 0x00, 0x17, 0x5f, 0x91, 0x5f, 0x90, 0xbd, 0x4c, 0xff, 0xb3, 0xcc, 0xaf, 0x90, 0x04
#define HIDDEN_KEY_MODEL 0x32, 0x06, 0x00, 0x00, 0x80, 0x1f, 0xe4, 0xa5
#define FRAME 0x32, 0x04                /* OBU_FRAME, 4-byte payload */
/* KEY_FRAME, show_frame=0 */
#define HIDDEN_KEY     FRAME, 0x00, 0x00, 0xff, 0x24    /* refresh_frame_flags=0xff */
#define HIDDEN_KEY_SCC FRAME, 0x09, 0x00, 0x7f, 0x8c    /* same, with allow_screen_content_tools=1 */
#define FORWARD_KEY    FRAME, 0x08, 0x30, 0x10, 0x25    /* refresh_frame_flags=0x10 */
#define SHOWN_KEY      FRAME, 0x10, 0x00, 0x93, 0xe0    /* KEY_FRAME, show_frame=1 */
#define HIDDEN_INTER   FRAME, 0x28, 0x00, 0xff, 0x00    /* INTER_FRAME, show_frame=0 */
#define SHOWN_INTER    FRAME, 0x30, 0x01, 0x80, 0x00    /* INTER_FRAME, show_frame=1 */
#define SHOW_EXISTING  0x1a, 0x01, 0x80                 /* OBU_FRAME_HEADER, show_existing_frame=1 */
#define CHECK(expected, ...) do { \
    const uint8_t packet[] = { __VA_ARGS__ }; \
    assert(_av1_has_hidden_key(packet, sizeof(packet)) == (expected)); \
} while (0)

int main(void) {
    /* keyframe-filtering=2, with and without a temporal delimiter */
    CHECK(1, SEQ, HIDDEN_KEY, SHOWN_INTER);
    CHECK(1, TD, SEQ, HIDDEN_KEY, SHOWN_INTER);
    CHECK(1, SEQ, HIDDEN_KEY, HIDDEN_INTER, SHOWN_INTER);
    CHECK(1, SEQ, HIDDEN_KEY, SHOW_EXISTING);
    /* the last OBU may omit its size */
    CHECK(1, SEQ, HIDDEN_KEY, 0x30, 0x30, 0x00);
    CHECK(1, SEQ, HIDDEN_KEY_SCC, SHOWN_INTER);
    CHECK(1, SEQ_MODEL, HIDDEN_KEY_MODEL, SHOWN_INTER);

    /* shown key frames are already flagged by FFmpeg */
    CHECK(0, SEQ, SHOWN_KEY);
    /* aomenc --enable-fwd-kf=1: older references stay alive */
    CHECK(0, TD, SEQ, FORWARD_KEY, HIDDEN_INTER, SHOWN_INTER);
    /* refresh_frame_flags cannot be located without a sequence header */
    CHECK(0, HIDDEN_KEY, SHOWN_INTER);
    /* nothing to display yet */
    CHECK(0, SEQ, HIDDEN_KEY);
    /* ordinary frames */
    CHECK(0, SHOWN_INTER);
    CHECK(0, HIDDEN_INTER, SHOWN_INTER);
    CHECK(0, SEQ, HIDDEN_INTER, SHOWN_INTER);

    /* malformed input: size past the end, endless leb128, missing extension or size */
    CHECK(0, SEQ, 0x32, 0x7f, 0x08);
    /* key frame header or sequence header cut short */
    CHECK(0, SEQ, 0x32, 0x02, 0x00, 0x00, SHOWN_INTER);
    CHECK(0, 0x0a, 0x02, 0x00, 0x00, HIDDEN_KEY, SHOWN_INTER);
    CHECK(0, 0x32, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff);
    CHECK(0, 0x34);
    CHECK(0, 0x32);
    assert(_av1_has_hidden_key((const uint8_t *)"", 0) == 0);
    return 0;
}
''')

    def test_video_packets_are_flagged_before_they_are_queued(self):
        parser = source('stream_parser_ffmpeg.c')
        call = parser.index('_av1_has_hidden_key(packet.data, packet.size)')
        flag = parser.index('packet.flags |= AV_PKT_FLAG_KEY;', call)
        self.assertLess(flag, parser.index('enqueue_media_packet(s, &ff_p->vq', call))


if __name__ == '__main__':
    unittest.main()

"""Recognize AV1 key frames coded as a hidden frame plus a shown overlay."""
import unittest

from native_replay import extract, run_c, source


class Av1HiddenKeyframeTest(unittest.TestCase):
    def test_hidden_key_needs_sequence_header_and_shown_frame(self):
        parser = source('stream_parser_ffmpeg.c')
        run_c(r'''
#include <assert.h>
#include <stdint.h>
''' + extract(parser, 'static int _av1_has_hidden_key(') + r'''
/* OBU headers with obu_has_size_field set */
#define TD    0x12, 0x00                /* temporal delimiter */
#define SEQ   0x0a, 0x02, 0x00, 0x00    /* sequence header */
#define FRAME 0x32, 0x02                /* OBU_FRAME, 2-byte payload */
#define HIDDEN_KEY   FRAME, 0x08, 0x00  /* KEY_FRAME, show_frame=0 */
#define SHOWN_KEY    FRAME, 0x10, 0x00  /* KEY_FRAME, show_frame=1 */
#define HIDDEN_INTER FRAME, 0x28, 0x00  /* INTER_FRAME, show_frame=0 */
#define SHOWN_INTER  FRAME, 0x30, 0x00  /* INTER_FRAME, show_frame=1 */
#define SHOW_EXISTING 0x1a, 0x01, 0x80  /* OBU_FRAME_HEADER, show_existing_frame=1 */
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

    /* shown key frames are already flagged by FFmpeg */
    CHECK(0, SEQ, SHOWN_KEY);
    /* a hidden key frame without a sequence header can be a forward key frame */
    CHECK(0, HIDDEN_KEY, SHOWN_INTER);
    /* nothing to display yet */
    CHECK(0, SEQ, HIDDEN_KEY);
    /* ordinary frames */
    CHECK(0, SHOWN_INTER);
    CHECK(0, HIDDEN_INTER, SHOWN_INTER);
    CHECK(0, SEQ, HIDDEN_INTER, SHOWN_INTER);

    /* malformed input: size past the end, endless leb128, missing extension or size */
    CHECK(0, SEQ, 0x32, 0x7f, 0x08);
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

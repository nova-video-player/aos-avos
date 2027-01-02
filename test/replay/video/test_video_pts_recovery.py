# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0
"""Replay accepted inputs and MediaCodec output timestamps without a device."""
import unittest

from native_replay import extract, run_c, source


class VideoPtsRecoveryTest(unittest.TestCase):
    def test_presentation_order_and_recovery(self):
        run_c(r'''
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include "video_pts_recovery.h"

// Display slots 0 1 2 3 4 5 6 ... arrive in packet order 0 3 1 2 6 4 5 ...
static int packet(int i) {
    return i == 0 ? 0 : (i % 3 == 1 ? i + 2 : i - 1);
}

static int stamp(int i, int num, int den) {
    // Include a nonzero start offset and a genuine timing gap.
    return 53 + (int)((int64_t)i * 1000 * den / num) + (i >= 49 ? 14 : 0);
}

static void replay(int num, int den, int ordered_input, int ordered_output) {
    VIDEO_PTS_RECOVERY r;
    video_pts_reset(&r);
    int sent = 0;
    for (int i = 0; i < 301; i++) {
        while (sent < 301 && sent <= i + 8) {
            video_pts_submit(&r, stamp(ordered_input ? sent : packet(sent), num, den));
            sent++;
        }
        int raw = stamp(ordered_output ? i : packet(i), num, den);
        int result = video_pts_output(&r, raw);
        // The first group reveals the reversal. Correct the next group immediately.
        assert(result == (i < 4 || ordered_output ? raw : stamp(i, num, den)));
        if (ordered_output) assert(!r.remaining);
    }
    assert(!r.count);
}

static VIDEO_PTS_RECOVERY trained(void) {
    VIDEO_PTS_RECOVERY r = {0};
    video_pts_reset(&r);
    for (int i = 6; i < 10; i++) video_pts_submit(&r, packet(i) * 20);
    for (int i = 6; i < 10; i++)
        assert(video_pts_output(&r, packet(i) * 20) == packet(i) * 20);
    assert(r.remaining == VIDEO_PTS_WINDOW - 1);
    return r;
}

int main(void) {
    const int rates[][2] = {{24000,1001}, {24,1}, {25,1}, {30000,1001},
                            {30,1}, {50,1}, {60000,1001}, {60,1}};
    for (int i = 0; i < 8; i++) {
        for (int input = 0; input <= 1; input++)
            for (int output = 0; output <= 1; output++)
                replay(rates[i][0], rates[i][1], input, output);
    }

    VIDEO_PTS_RECOVERY r = trained();
    video_pts_submit(&r, 240);
    video_pts_submit(&r, 200);
    video_pts_submit(&r, 220);
    assert(video_pts_output(&r, 240) == 200);
    assert(video_pts_output(&r, 200) == 220);
    // Decoder omitted the last picture. Do not stay one frame behind.
    video_pts_submit(&r, 300);
    assert(video_pts_output(&r, 300) == 300 && !r.remaining);

    r = trained();
    video_pts_submit(&r, 240);
    video_pts_submit(&r, 200);
    video_pts_reset(&r);
    assert(!r.count && !r.remaining);
    video_pts_submit(&r, 240);
    video_pts_submit(&r, 200);
    assert(video_pts_output(&r, 240) == 240 && !r.remaining);
    assert(video_pts_output(&r, 200) == 200 && r.remaining == VIDEO_PTS_WINDOW);
    // An isolated reversal must leave the following ordered frames untouched.
    for (int i = 1; i <= VIDEO_PTS_WINDOW; i++)
        video_pts_submit(&r, 240 + 20 * i);
    for (int i = 1; i <= VIDEO_PTS_WINDOW; i++) {
        int raw = 240 + 20 * i;
        assert(video_pts_output(&r, raw) == raw && r.remaining == VIDEO_PTS_WINDOW - i);
    }

    // No lookahead. A timestamp that was already presented cannot be reassigned.
    r = trained();
    video_pts_submit(&r, 240);
    assert(video_pts_output(&r, 240) == 240);
    video_pts_submit(&r, 200);
    assert(video_pts_output(&r, 200) == 200 && !r.remaining);

    // A large backward discontinuity must not arm recovery.
    video_pts_reset(&r);
    for (int raw = 1000; raw >= 0; raw -= 1000) {
        video_pts_submit(&r, raw);
        assert(video_pts_output(&r, raw) == raw && !r.remaining);
    }

    r = trained();
    video_pts_submit(&r, INT_MAX);
    assert(video_pts_output(&r, INT_MAX) == INT_MAX && !r.remaining);
    r = trained();
    video_pts_submit(&r, 200);
    assert(video_pts_output(&r, 230) == 230 && !r.remaining);
    r = trained();
    video_pts_submit(&r, 200);
    video_pts_submit(&r, 200);
    assert(video_pts_output(&r, 200) == 200 && !r.remaining);
    r = trained();
    video_pts_submit(&r, -1);
    assert(video_pts_output(&r, -1) == -1 && !r.remaining);
    r = trained();
    for (int i = 0; i <= VIDEO_PTS_CAPACITY; i++) video_pts_submit(&r, i * 20);
    assert(!r.count && !r.remaining);
    return 0;
}
''')

    def test_decoder_policy(self):
        codec = source('codec_sfdec2.c')
        submit = extract(codec, 'if( ret == d->size && ret > 0 ) {')
        start = codec.index('int fifo_time = -1;')
        output = codec[start:codec.index('f->media_time = out_time;', start)]
        xdm = source('xdm_utils.c')
        run_c(r'''
#include <assert.h>
#include <limits.h>
#include "video_pts_recovery.h"
#include "xdm_utils.h"
#define CLOG(...) ((void)0)
#define DBGCV if (0)
#define DBGCV3 if (0)
typedef struct {
    int pts_reorder_depth, pts_input_seen, pts_input_last, pts_input_monotonic;
    int repair_decode_order_pts, pts_is_dts, reorder_pts, pts_repair_logged;
    int input_eos, vc1_last_display, vc1_frame_ms;
    VIDEO_PTS_RECOVERY output_pts;
    struct XDM_ctx XDM_ctx;
} decoder;
''' + xdm[xdm.index('void XDM_id_flush('):] + r'''
static void submit(decoder *p, int media_time, int ret) {
    struct { int size, type, user_ID; } frame = {1, 0, media_time + 1}, *d = &frame;
''' + submit + r'''
}
static int output(decoder *p, int time) {
    int ret, out_time, out_type, out_ID;
''' + output + r'''
    assert(!ret && out_ID == time + 1);
    return out_time;
}
int main(void) {
    const int order[] = {0, 60, 20, 40, 120, 80, 100, 180, 140, 160, 240, 200, 220};
    for (int mode = 0; mode < 4; mode++) {
        decoder d = {.pts_reorder_depth = 2, .pts_input_monotonic = 1,
                     .repair_decode_order_pts = mode < 2, .reorder_pts = mode != 2};
        video_pts_reset(&d.output_pts);
        XDM_id_flush(&d.XDM_ctx);
        XDM_ts_flush(&d.XDM_ctx);
        for (int i = 0; i < 13; i++) {
            submit(&d, i, 0); // Backpressured input must not consume a slot.
            submit(&d, mode == 0 ? i * 20 : order[i], 1);
        }
        for (int i = 0; i < 13; i++) {
            // Existing HEVC monotonic-input repair and explicit FIFO mode win.
            int raw = mode == 2 ? i * 20 : order[i];
            int expected = mode == 0 || (mode != 2 && i >= 4) ? i * 20 : order[i];
            assert(output(&d, raw) == expected);
        }
        assert(!d.output_pts.count);
    }
    return 0;
}
''')

    def test_vc1_decode_order_timestamps(self):
        """Matroska VC-1 has decode-order timestamps only; show them in order."""
        codec = source('codec_sfdec2.c')
        start = codec.index('p->pts_is_dts = ')
        policy = codec[start:codec.index('p->pts_input_monotonic = 1;', start)]
        start = codec.index('int fifo_time = -1;')
        output = codec[start:codec.index('ret = XDM_id_get(', start)]
        submit = extract(codec, 'if( ret == d->size && ret > 0 ) {')
        xdm = source('xdm_utils.c')
        run_c(r'''
#include <assert.h>
#include <limits.h>
#include "av.h"
#include "video_pts_recovery.h"
#include "xdm_utils.h"
#define CLOG(...) ((void)0)
#define DBGCV if (0)
#define DBGCV3 if (0)
typedef struct {
    int pts_reorder_depth, pts_input_seen, pts_input_last, pts_input_monotonic;
    int repair_decode_order_pts, pts_is_dts, reorder_pts, pts_repair_logged;
    int input_eos, vc1_last_display, vc1_frame_ms;
    VIDEO_PTS_RECOVERY output_pts;
    struct XDM_ctx XDM_ctx;
} decoder;
''' + xdm[xdm.index('void XDM_id_flush('):] + r'''
static void arm(decoder *p, int effective_format) {
''' + policy + r'''
}
static void submit(decoder *p, int media_time) {
    struct { int size, type, user_ID; } frame = {1, 0, 0}, *d = &frame;
    int ret = 1;
''' + submit + r'''
}
static int output(decoder *p, int time) {
    int out_time;
''' + output + r'''
    return out_time;
}
static void replay(int reorder, int drop, int step) {
    // I P B P B P B: the decoder returns I B P B P B P with the input timestamps.
    decoder d = {.pts_reorder_depth = 1, .pts_input_monotonic = 1, .reorder_pts = reorder};
    arm(&d, VIDEO_FORMAT_VC1);
    video_pts_reset(&d.output_pts);
    XDM_id_flush(&d.XDM_ctx);
    XDM_ts_flush(&d.XDM_ctx);
    for (int i = 0; i < 13; i++) submit(&d, i * step);
    for (int i = 0; i < 13; i++) {
        // B-frames keep their timestamp, references follow them. The decoder
        // omits the B-frame with timestamp 6; the later ones must not shift.
        int raw = i == 0 ? 0 : (i % 2 ? i + 1 : i - 1);
        if (drop && raw == 6) continue;
        // The last reference (raw 11) is released on drain after slot 12 was used.
        if (i == 12) d.input_eos = 1;
        int expected = i == 0 ? 0 : drop && raw == 5 ? 6 : i + 1;
        assert(output(&d, raw * step) == expected * step);
    }
}
int main(void) {
    for (int reorder = 0; reorder <= 1; reorder++) {
        replay(reorder, 0, 42);
        replay(reorder, 1, 42);
        replay(reorder, 0, 40);
    }
    // Formats with correct timestamps, and streams without B-frames, stay as they are.
    decoder d = {.pts_reorder_depth = 1};
    arm(&d, VIDEO_FORMAT_H264);
    assert(!d.repair_decode_order_pts);
    d.pts_reorder_depth = 0;
    arm(&d, VIDEO_FORMAT_VC1);
    assert(!d.repair_decode_order_pts);
    return 0;
}
''')

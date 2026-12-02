# Copyright 2026 Courville Software
# SPDX-License-Identifier: Apache-2.0

"""Replay the mixer queue and PCM lead measured during issue 2038."""
import unittest

from native_replay import extract, run_c, source


class AtempoRefillTest(unittest.TestCase):
    def test_refill_requires_low_queue_and_bounded_lead(self):
        text = source('stream_sync.c')
        constants = '\n'.join(line for line in text.splitlines() if line.startswith((
            '#define STREAM_PCM_AUDIO_LEAD_GATE_MS', '#define STREAM_ATEMPO_REFILL_RESERVE_MS')))
        run_c(r'''
#define CONFIG_SFDEC
#include <stdio.h>
#include "global.h"
#include "stream.h"
#include "audio_interface.h"
#include <assert.h>
#include <math.h>
#define DBG if (0)
#define serprintf printf
#undef RST_TO_TS_DELTA
#define RST_TO_TS_DELTA(x,type) (x)
static int stream_dbg_delay, heard = 2914647, mode, age, state, applied;
static int source = AT_PRESENTED_FRAMES_SRC_PLAYHEAD;
static UINT64 head = 109928738;
static float speed = 0.95f;
static int passthrough(STREAM *s) { (void)s; return mode; }
''' + constants + '\n' + extract(text, 'static int _stream_atempo_queue_low(') + r'''
static int _stream_get_heard_audio_ts_calibrated(STREAM *s, int fallback, int *latency,
        int *pcm_source, int *low) {
    (void)fallback; (void)latency; (void)pcm_source;
    *low = !applied && _stream_atempo_queue_low(s, speed, head, 48000, source, age, state);
    return heard;
}
''' + extract(text, 'int stream_sync_pcm_audio_lead_gate(') + r'''
int main(void) {
    STREAM_SINK_AUDIO sink = {.get_passthrough = passthrough};
    STREAM_FILTER_AUDIO filter = {0};
    STREAM s = {.audio_sink = &sink, .put_time_mode = 1, .audio_time = 2914731,
        .sync_v_time = 2914431, .audio_filter_atempo = &filter,
        .video_speed_num = 95, .video_speed_den = 100, .atempo_ledger_output_frames = 109928942};
    // 216 ms of apparent audio lead with just 204 frames / 4.25 ms left.
    assert(!stream_sync_pcm_audio_lead_gate(&s, 0));
#define MUST_HOLD(field,value) do { __typeof__(field) saved = field; field = value; \
    assert(stream_sync_pcm_audio_lead_gate(&s, 0)); field = saved; } while (0)
    MUST_HOLD(head, s.atempo_ledger_output_frames - 1921);
    MUST_HOLD(head, s.atempo_ledger_output_frames + 1);
    MUST_HOLD(state, -1); MUST_HOLD(state, 1);
    MUST_HOLD(age, 1); MUST_HOLD(source, AT_PRESENTED_FRAMES_SRC_TIMESTAMP);
    MUST_HOLD(applied, 1); MUST_HOLD(s.atempo_ledger_lat_valid, 1);
    MUST_HOLD(s.audio_filter_atempo, NULL); MUST_HOLD(s.atempo_commit_count, 1);
    MUST_HOLD(s.video_speed_num, 100); MUST_HOLD(speed, 1.0f);
    MUST_HOLD(s.audio_start_pending, 1); MUST_HOLD(s.audio_resume_pending, 1);
    MUST_HOLD(s.seek_paused, 1); MUST_HOLD(s.audio_reconfiguring, 1);
    MUST_HOLD(s.sync_v_time, heard - 241); MUST_HOLD(s.av_delay, -10);
    head = s.atempo_ledger_output_frames; state = 1;
    assert(!stream_sync_pcm_audio_lead_gate(&s, 0));
    // Existing positive manual delay and compressed-mode exemptions.
    s.av_delay = 50; assert(!stream_sync_pcm_audio_lead_gate(&s, 0));
    s.av_delay = 0; s.sync_v_time = heard - 500;
    assert(!stream_sync_pcm_audio_lead_gate(&s, 1));
    mode = 1; assert(!stream_sync_pcm_audio_lead_gate(&s, 0));
    mode = 2; assert(!stream_sync_pcm_audio_lead_gate(&s, 0));
    return 0;
}
''')

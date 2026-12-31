// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0

#ifndef VIDEO_PTS_RECOVERY_H
#define VIDEO_PTS_RECOVERY_H

// Detect suspected packet-order timestamps on display-order pictures (#2101).
// Only detect reversals on output. B-pictures routinely make input PTS go
// backwards even on a perfectly working decoder. All calls hold the codec lock.
enum {
	VIDEO_PTS_CAPACITY = 32,
	VIDEO_PTS_WINDOW = 16,
	VIDEO_PTS_MAX_SPAN_MS = 250,
};

typedef struct {
	// Keep the original key for matching even when its presentation slot
	// has already been used by a picture returned earlier.
	struct { int raw, display; } pending[VIDEO_PTS_CAPACITY];
	int count, previous, peak, last_display;
	int remaining;
} VIDEO_PTS_RECOVERY;

static inline void video_pts_reset(VIDEO_PTS_RECOVERY *r)
{
	r->count = r->remaining = 0;
	r->previous = r->peak = r->last_display = -1;
}

static inline void video_pts_submit(VIDEO_PTS_RECOVERY *r, int pts)
{
	if (pts < 0 || r->count == VIDEO_PTS_CAPACITY) {
		video_pts_reset(r);
		return;
	}
	r->pending[r->count].raw = r->pending[r->count].display = pts;
	r->count++;
}

static inline int video_pts_output(VIDEO_PTS_RECOVERY *r, int pts)
{
	int match = -1, first = 0;
	for (int i = 0; i < r->count; i++) {
		if (r->pending[i].raw == pts) {
			if (match >= 0) { // Ambiguous frame identity.
				video_pts_reset(r);
				return pts;
			}
			match = i;
		}
		if (r->pending[i].display < r->pending[first].display)
			first = i;
	}
	if (match < 0) {
		// Discard uncertain assignments once, then let older outputs drain
		// without repeatedly erasing new inputs after a reset.
		if (r->previous >= 0)
			video_pts_reset(r);
		return pts;
	}

	int display = pts;
	if (r->previous >= 0 && (r->peak - pts > VIDEO_PTS_MAX_SPAN_MS ||
	    pts - r->previous > VIDEO_PTS_MAX_SPAN_MS)) {
		video_pts_reset(r);
		return pts;
	}

	// Start at the next picture after a backward output PTS. Never wait for more
	// input, invent a cadence, or give out an already presented timestamp.
	if (r->remaining) {
		display = r->pending[first].display;
		// A new reference arrived before the previous group was consumed.
		// A dropped or invisible frame must not shift all subsequent PTS.
		if ((pts > r->peak && display <= r->peak) ||
		    display <= r->last_display || pts - display > VIDEO_PTS_MAX_SPAN_MS ||
		    display - pts > VIDEO_PTS_MAX_SPAN_MS) {
			video_pts_reset(r);
			return pts;
		}
		r->pending[first].display = r->pending[match].display;
	}
	r->pending[match] = r->pending[--r->count];

	// One reversal arms recovery. Expire it after a full clean window.
	if (pts < r->previous || display != pts)
		r->remaining = VIDEO_PTS_WINDOW;
	else if (r->remaining)
		r->remaining--;
	r->previous = pts;
	if (pts > r->peak)
		r->peak = pts;
	r->last_display = display;
	return display;
}

#endif

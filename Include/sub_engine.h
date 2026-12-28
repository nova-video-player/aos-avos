// Copyright 2026 Courville Software
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include "sub_types.h"
#include "sub_style.h"
#include "sub_format.h"
#include "sub_render_gl.h"   // SUB_RENDERER, SUB_FILL_RESULT
#include <android/native_window.h>
#include <stdint.h>

typedef struct SUB_ENGINE SUB_ENGINE;

SUB_ENGINE *sub_engine_create(void);
SUB_ENGINE *sub_engine_create_for_locale(const char *device_locale);
void        sub_engine_destroy(SUB_ENGINE *eng);

// `embedded_fonts`/`embedded_fonts_count` are fonts extracted from container
// attachments (e.g. MKV AVMEDIA_TYPE_ATTACHMENT streams -- see av.h's
// ATTACHED_FONT and stream_parser_ffmpeg.c's harvesting of them). Pass
// NULL/0 if the container has none, or fonts aren't relevant to this open
// (e.g. bitmap subtitle tracks). Same synchronous-only lifetime contract as
// codec_private above: only needs to stay valid for the duration of this
// call -- see SUB_EMBEDDED_FONT's doc comment in sub_format.h.
//
// `out_generation`, if non-NULL, is filled -- on success (return 0) -- with
// the track-generation token this newly-opened track now has, i.e. exactly
// what sub_engine_get_track_generation() would return if called immediately
// after this returns, but captured atomically as part of the same open/swap
// instead of by a second, separate, later call. Callers about to hand this
// track off to a long-lived, checkpointed feed job (see the
// TRACK-GENERATION TOKEN section below) should capture it HERE and store it
// with the job itself, rather than calling sub_engine_get_track_generation()
// afterwards from wherever that job actually runs -- a separate later call
// can race a concurrent track switch and pick up a NEWER generation than
// the one this open actually produced, silently reattaching the job to the
// wrong track. Pass NULL if the caller has no such job (e.g. internal
// embedded tracks fed synchronously, single-threaded, off
// stream_sub_dec_thread -- see the token section's own note on this).
// Left unfilled (untouched) if `eng` is NULL; set to 0 on any other failure.
int sub_engine_open_track(SUB_ENGINE *eng, SUB_FMT_ID format_id, int video_w, int video_h,
                           const uint8_t *codec_private, int codec_private_size,
                           const SUB_EMBEDDED_FONT *embedded_fonts, int embedded_fonts_count,
                           uint64_t *out_generation);
// Same contract, with a language hint for system font fallback at track open.
int sub_engine_open_track_lang(SUB_ENGINE *eng, SUB_FMT_ID format_id, int video_w, int video_h,
                               const uint8_t *codec_private, int codec_private_size,
                               const SUB_EMBEDDED_FONT *embedded_fonts, int embedded_fonts_count,
                               const char *language, uint64_t *out_generation);
void sub_engine_close_track(SUB_ENGINE *eng);
int sub_engine_feed(SUB_ENGINE *eng, const uint8_t *data, int size, int64_t pts_ms, int64_t duration_ms);
// External SAMI cues still contain HTML character references in their text.
int sub_engine_feed_text(SUB_ENGINE *eng, const uint8_t *data, int size, int64_t pts_ms, int64_t duration_ms, int sami);
void sub_engine_flush(SUB_ENGINE *eng);
// RENAMED from sub_engine_resize_video(): despite the old name, this has only ever been
// called from sub_engine_surface_resized() below with the on-screen canvas size, never
// with real decoded-video dimensions -- the old name/params actively invited the exact
// video-size-vs-canvas-size confusion behind the GFX positioning bug. See
// sub_engine_set_video_box() further down for the (separate) real video size + on-screen
// video box plumbing.
void sub_engine_resize_canvas(SUB_ENGINE *eng, int canvas_w, int canvas_h);

// --- TRACK-GENERATION TOKEN ---
// open_track()/close_track() each bump an internal counter. Meant for feed
// sources that run asynchronously and across multiple calls relative to the
// currently-open track -- concretely, stream_sub_ext.c's SRT/VTT parse-worker
// pool, which streams a file's cues (or replays a cached list) cue-by-cue on
// a background thread, checkpointing only periodically. Between checkpoints,
// the user can switch tracks: open_track() swaps in a new backend, but the
// old worker -- unaware -- can keep calling sub_engine_feed()/flush(), which
// would silently land in the NEW backend (feed) or wipe out cues the NEW
// worker already fed it (flush), since both simply operate on "whatever
// backend is currently active" with no notion of which track a given call
// was FOR.
//
// Usage: capture the token once, then pass that same fixed value to every
// _gen() call made during that pass. Once open_track()/close_track() moves
// the engine on to a different track, the token goes stale and every _gen()
// call using it becomes a silent no-op instead of touching the new backend.
//
// Preferred capture point: sub_engine_open_track()'s `out_generation`
// out-param, read by whichever thread actually selects/opens the track, and
// stored with the job (e.g. on the SRT/VTT parse-worker's job struct) right
// then -- BEFORE that job can possibly be enqueued/observed by another
// thread. A later, separate sub_engine_get_track_generation() call made
// from wherever the job actually runs (e.g. a background worker thread) has
// a gap: the very track switch this token exists to detect can land between
// "this job is still the selected one" being checked and that separate call
// actually reading the generation, handing the job a NEWER token than the
// track it was really opened against and defeating the whole mechanism.
// sub_engine_get_track_generation() below remains available for callers
// with no such gap to worry about.
//
// Plain sub_engine_feed()/flush() above are unaffected and remain the right
// choice for synchronous, single-threaded callers (e.g. internal/embedded
// tracks fed directly off stream_sub_dec_thread) that can't overlap a track
// switch this way in the first place.
uint64_t sub_engine_get_track_generation(SUB_ENGINE *eng);
int  sub_engine_feed_gen(SUB_ENGINE *eng, uint64_t token, const uint8_t *data, int size, int64_t pts_ms, int64_t duration_ms);
void sub_engine_flush_gen(SUB_ENGINE *eng, uint64_t token);

// Engine clock. MUST return rst ms with the user's subtitle delay already applied, or < 0 when
// there is no valid clock yet -- see the TIMING CONTRACT in sub_format.h. Every pts_ms /
// duration_ms passed to sub_engine_feed*() is in the same rst domain, undelayed.
typedef int64_t (*sub_engine_clock_fn)(void *ctx);
void sub_engine_start(SUB_ENGINE *eng, sub_engine_clock_fn clock_fn, void *clock_ctx);
void sub_engine_stop(SUB_ENGINE *eng);
void sub_engine_set_paused(SUB_ENGINE *eng, int paused);
int  sub_engine_is_paused(SUB_ENGINE *eng);

// Registers the native->Java "subtitle content changed" push for the 3D path; see
// sub_render_change_cb in sub_render_gl.h for exactly when and where it fires. Call once, right
// after sub_engine_create(). sub_engine_get_change_ctx() returns the registered ctx so the
// owner can free it AFTER sub_engine_destroy() (which joins the render thread, after which
// the callback can no longer be running).
void  sub_engine_set_change_callback(SUB_ENGINE *eng, sub_render_change_cb cb, void *ctx);
void *sub_engine_get_change_ctx(SUB_ENGINE *eng);

void sub_engine_attach_surface(SUB_ENGINE *eng, ANativeWindow *window);
void sub_engine_detach_surface(SUB_ENGINE *eng);
void sub_engine_surface_resized(SUB_ENGINE *eng, int width, int height);

// Reports where the video's own on-screen box sits within the subtitle canvas, in canvas
// pixels relative to the canvas's own top-left -- e.g. the visible video rect when
// use_sub_margins has extended the canvas to absorb letterbox/pillarbox bars. Needed so
// GFX (PGS/VobSub) bitmaps, which are decoded in the video's own pixel space, land
// correctly whenever the canvas's aspect ratio or size diverges from the video's
// (letterbox, pillarbox, zoom/crop, stretch). Cached on the engine (same pattern as
// canvas_w/h) so a freshly (re)opened GFX track gets correct geometry immediately rather
// than waiting for the next call here; also forwarded live to whatever backend is
// currently active via SUB_FORMAT_BACKEND::set_video_box, for backends that implement it
// (currently just GFX -- SSA/SRT have no use for this yet). Safe to call at any time,
// including before a track is open.
void sub_engine_set_video_box(SUB_ENGINE *eng, int x, int y, int w, int h);
// Top-aligned projector overflow is valid only for the reported canvas height.
void sub_engine_set_video_box_for_canvas(SUB_ENGINE *eng, int x, int y, int w, int h, int top_crop_canvas_h, int original_four_three);

// Reports how many pixels at the bottom of the subtitle canvas a bitmap cue (PGS/VobSub)
// must stay clear of: the playback controls while they are shown, or the system bottom area
// (navigation bar / gesture area / bottom cutout), whichever reaches higher. 0 = nothing
// reserved (controls hidden). Forwarded to the active backend through
// SUB_FORMAT_BACKEND::set_bottom_inset (GFX only; text subtitles are lifted through their own
// MarginV). Cached on the engine like the canvas size and the video box, and applied by
// sub_engine_poll_frame() together with them. Safe to call at any time.
void sub_engine_set_bottom_inset(SUB_ENGINE *eng, int px);

// Reports the user's vertical position for bitmap cues (PGS/VobSub): value in [-100, 100]
// (clamped), 0 = the placement the engine computes on its own, positive moves the cue up and
// negative moves it down. Always relative to the computed placement: +100 moves the whole cue
// up to the top margin of the subtitle viewport and -100 down to its bottom margin, in between
// is that fraction of the distance available (see gfx_layout.h), so no pixel range is needed.
// The playback controls are cleared afterwards and do not change what a value means. Forwarded
// to the active backend through SUB_FORMAT_BACKEND::set_gfx_position (GFX only; text subtitles
// use sub_engine_set_vertical_offset). Cached and applied like the inset. Safe to call at any
// time.
void sub_engine_set_gfx_position(SUB_ENGINE *eng, int value);

// Reports the user's size for bitmap cues (PGS/VobSub), in percent of the cue's FITTED size:
// value in [SUB_GFX_SCALE_MIN, SUB_GFX_SCALE_MAX] = [50, 300] (clamped), 100 = the cue as the
// engine fits it. The reference is the cue after it has been fitted into the subtitle viewport
// (a wide cue that had to be shrunk to the side margins is 100% at that shrunk size), not the
// authored size. The cue is scaled about its bottom centre and kept inside the viewport
// margins, so a value that would not fit stops having an effect (see gfx_layout.h); the
// vertical position then moves the scaled cue and the playback controls are cleared last.
// Forwarded to the active backend through SUB_FORMAT_BACKEND::set_gfx_scale (GFX only; text
// subtitles use the font size / scale). Cached on the engine (default 100) and applied like
// the inset and the position. Safe to call at any time.
void sub_engine_set_gfx_scale(SUB_ENGINE *eng, int percent);

SUB_USER_STYLE *sub_engine_get_style(SUB_ENGINE *eng);

// --- CUSTOM FONTS FOLDER (MX Player / mpv-android style third-party fonts dir) ---
// Both are simple setters on the engine, snapshotted into SUB_FORMAT_OPEN_PARAMS the
// next time sub_engine_open_track() runs (see sub_engine.c) -- they do not reach into
// whatever backend is already active, so changing them mid-playback of the SAME track
// has no effect until the next open_track() (e.g. next video, or a track switch).
void sub_engine_set_fonts_dir(SUB_ENGINE *eng, const char *dir);          // NULL/"" disables
void sub_engine_set_default_font_name(SUB_ENGINE *eng, const char *name); // NULL/"" falls back to "sans-serif"

typedef struct {
    int64_t frames_rendered;
    int64_t frames_skipped_unchanged;
    int64_t avg_render_us;
    int     active_format;
} SUB_ENGINE_STATS;

void sub_engine_get_stats(const SUB_ENGINE *eng, SUB_ENGINE_STATS *out);

// Render-thread entry point. Renders the active backend at the clock's pts AND publishes the
// result to `r` in ONE engine-lock hold, so a frame from a track can only be installed while
// that track is still the open one (open_track()/close_track() swap the backend and clear the
// renderer in that same lock). Returns 1 if visible content changed, 0 if unchanged.
// Replaces sub_engine_poll_frame(), which returned the frame for the caller to install later
// across an unlocked gap.
int sub_engine_poll_and_publish(SUB_ENGINE *eng, SUB_RENDERER *r);
void sub_engine_free_frame(SUB_FRAME *frame);                          // static global free — for internal use only
void sub_engine_release_frame(SUB_ENGINE *eng, SUB_FRAME *frame);      // backend-aware release — use this in sub_render_gl.c
// pixel_aspect is the source pixel width/height for VobSub and 1 for square pixels.
int sub_engine_feed_bitmap(SUB_ENGINE *eng, uint8_t *pixels, int width, int height, int pitch, int colorspace, int x_offset, int y_offset, float pixel_aspect, int is_pgs, int64_t pts_ms, int64_t duration_ms);

void sub_engine_set_ui_mode(SUB_ENGINE *eng, int mode);

// --- HYBRID 3D BRIDGE ---
// Single pull for the 3D CPU-blend path; see SUB_FILL_RESULT and
// sub_render_gl_fill_bitmap() in sub_render_gl.h for the full contract.
SUB_FILL_RESULT sub_engine_fill_bitmap(SUB_ENGINE *eng, void* pixels, int w, int h, int stride,
                                       uint64_t last_generation, int force, uint64_t *out_generation);
int sub_engine_feed_raw(SUB_ENGINE *eng, const uint8_t *data, int size); // for external ASS/SSA raw file buffer
void sub_engine_wait_for_render(SUB_ENGINE *eng, uint64_t target_generation, int timeout_ms);
uint64_t sub_engine_force_wake_and_get_generation(SUB_ENGINE *eng);

// Current content-change generation -- see sub_render_gl_get_frame_generation(). NOTE: a
// separate read here is NOT safe to record as "the generation of the pixels I just copied";
// use the out_generation that sub_engine_fill_bitmap() returns with them instead.
uint64_t sub_engine_get_frame_generation(SUB_ENGINE *eng);

void sub_frame_ref(SUB_FRAME *frame);
void sub_frame_unref(SUB_FRAME *frame);
void sub_engine_wait_event(SUB_ENGINE *eng, uint64_t last_generation);
void sub_engine_force_wake(SUB_ENGINE *eng);
uint64_t sub_engine_get_generation(SUB_ENGINE *eng);

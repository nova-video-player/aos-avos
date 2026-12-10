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

/*
 * sub_types.h — Core data types shared across the entire subtitle engine.
 *
 * Every format backend (SRT, SSA/libass, VOBSUB, PGS) normalizes its
 * output into SUB_FRAME before handing it to the renderer. This is the
 * single seam the whole redesign pivots on: one renderer, N format
 * backends, all producing the same intermediate shape.
 */

#pragma once

#include <stdint.h>
#include <stdatomic.h>

/* ------------------------------------------------------------------
 * Color / style primitives
 * ------------------------------------------------------------------ */

typedef struct {
    uint8_t r, g, b, a;
} SUB_COLOR;

/* Text styling — applies to glyph-run events (SRT, plain SSA dialogue
 * when not using libass's own override tags; also the basis for user
 * override settings that get merged on top of whatever the format
 * specifies, see sub_style.h). */
typedef struct {
    SUB_COLOR   fg;             /* glyph fill color                     */
    SUB_COLOR   bg;             /* background box color (if bg_enabled) */
    SUB_COLOR   outline;        /* outline/border color                 */
    float       font_size_pt;   /* nominal size, scaled by renderer      */
    float       outline_width;  /* px, 0 = no outline                    */
    float       bg_opacity;     /* 0..1, independent of bg.a for UI convenience */
    int         bg_enabled;     /* draw background box behind text       */
    int         bold;
    int         italic;
    char        font_family[64];/* used by text backends; ignored by libass
                                  * (libass owns its own font selection) */
} SUB_STYLE;

/* ------------------------------------------------------------------
 * SUB_EVENT — one renderable "thing" at a point in time.
 *
 * Two kinds:
 *   SUB_EVENT_TEXT   — glyph run(s) to be shaped/rasterized by the
 *                       renderer itself (SRT, plain-text SSA fallback).
 *                       The renderer owns font shaping for this kind.
 *   SUB_EVENT_BITMAP — pre-rendered RGBA pixels, already positioned.
 *                       Used by libass (ass_render_frame output),
 *                       VOBSUB, and PGS. The renderer just uploads and
 *                       draws a textured quad — no shaping involved.
 * ------------------------------------------------------------------ */

typedef enum {
    SUB_EVENT_TEXT   = 0,
    SUB_EVENT_BITMAP = 1,
} SUB_EVENT_KIND;

typedef struct SUB_EVENT {
    SUB_EVENT_KIND kind;

    /* Placement. Coordinate space depends on which backend produced this event -- see
     * SUB_FRAME's video_w/h vs gfx_stream_w/h below:
     *   SSA/SRT: already in the frame's video_w x video_h (canvas) space -- libass was
     *   told that size via ass_set_frame_size() and positions its own output there
     *   directly. SUB_FRAME.gfx_stream_w/h is left 0 for these frames -- the renderer's
     *   "is this a GFX frame?" check is exactly gfx_stream_w > 0.
     *   GFX (PGS/VobSub): in the SUBTITLE STREAM's own coordinate frame (gfx_stream_w x
     *   gfx_stream_h; PGS PCS plane / VobSub DVD canvas -- NOT the decoded video's size)
     *   -- the renderer must map through SUB_FRAME's video_box_x/y/w/h
     *   before placing these in canvas space. */
    int x, y, w, h;

    union {
        struct {
            const char *utf8_text;   /* owned by the event, freed with it */
            SUB_STYLE   style;       /* resolved style: format defaults
                                       * merged with user settings        */
        } text;

        struct {
            const uint8_t *rgba;     /* tightly packed, w*h*4 bytes        */
            int             stride;   /* bytes per row (may be > w*4)      */
            /* Ownership: the event owns these pixels and sub_frame_unref() frees
             * them with it -- either with a plain free(rgba) (pixel_refs == NULL,
             * e.g. SSA/SRT), or, when pixel_refs is set, by dropping one reference on
             * the shared block rgba lives in (see pixel_refs below). The renderer only
             * reads them. */
        } bitmap;
    } data;

    struct SUB_EVENT *next;  /* multiple simultaneous events per frame (e.g.
                               * top+bottom lines, or multi-region VOBSUB) */

    /* Optional shared ownership of a bitmap event's pixels (kind == SUB_EVENT_BITMAP).
     * NULL (the default -- events are calloc'd) means the event solely owns a plain
     * malloc'd data.bitmap.rgba. When non-NULL, data.bitmap.rgba points INTO a block that
     * several events/frames may share, and pixel_refs is BOTH that block's refcount AND
     * its malloc base address: sub_frame_unref() drops one reference and free()s
     * pixel_refs when the last one goes. The pixels are immutable once published, so
     * sharing across frames/threads is safe. Currently only sub_format_gfx.c uses this
     * (lets it re-stamp a cached bitmap under new geometry without copying it). */
    atomic_int *pixel_refs;
} SUB_EVENT;

/* ------------------------------------------------------------------
 * SUB_FRAME — everything to display at a given PTS.
 * Produced by a format backend, consumed by the renderer.
 * ------------------------------------------------------------------ */

typedef struct {
    _Atomic int refcount;
    int64_t     pts_ms;
    int64_t     duration_ms;   /* renderer hint only; for animated formats
                                 * (libass) this may be a short "valid until
                                 * next submit" window rather than the cue's
                                 * full duration                            */
    int         video_w;       /* reference frame size events are placed in -- the on-screen
                                 * subtitle canvas (letterbox/pillarbox bars included), NOT
                                 * necessarily the decoded video's own pixel size. */
    int         video_h;
    int         gfx_stream_w;   /* GFX (PGS/VobSub) frames ONLY -- 0 on SSA/SRT frames, which is
                                 * exactly the renderer's "is this a GFX frame?" check
                                 * (gfx_stream_w > 0).
                                 * It is the subtitle stream's own coordinate frame, fixed for the
                                 * track's lifetime: the space the SUB_EVENT_BITMAP x/y/w/h are
                                 * expressed in. codec_ffsub.c's open() reads it from the track's
                                 * "size: WxH" init-data line (PGS = the PCS plane, VobSub = the DVD
                                 * subtitle canvas; same pipeline for internal and external tracks);
                                 * with no such line, the format's standard plane (PGS 1920x1080,
                                 * VobSub 720x576). Never the decoded video's size.
                                 * Not the decoded video's size, whatever its name elsewhere:
                                 * SUB_FORMAT_OPEN_PARAMS.real_video_w/h is the video size for
                                 * SSA/SRT, but for GFX the caller feeds this subtitle frame
                                 * through that slot (see sub_format.h). SSA/SRT backends never
                                 * stamp it on a frame. */
    int         gfx_stream_h;
    int         gfx_fit_picture_height; /* Widescreen PGS over an unadjusted 4:3 picture. */
    float       gfx_pixel_aspect; /* Authored pixel width/height. Zero-initialized frames use square pixels. */
    int         video_box_x;   /* NEW: where the video's own on-screen box sits within the
                                 * canvas (video_w x video_h above) -- e.g. the visible video
                                 * rect when video_w/h were extended to absorb letterbox
                                 * bars. Only meaningful when gfx_stream_w > 0. */
    int         video_box_y;
    int         video_box_w;
    int         video_box_h;
    int         gfx_inset_bottom; /* GFX frames ONLY: pixels at the bottom of the canvas the
                                 * cue must stay clear of (playback controls, navigation bar,
                                 * gesture area). Stamped by the GFX backend from
                                 * sub_engine_set_bottom_inset(); 0 = nothing reserved. */
    int         gfx_vpos;      /* GFX frames ONLY: the user's vertical position, -100..100
                                 * (0 = computed placement, positive = up). Stamped by the GFX
                                 * backend from sub_engine_set_gfx_position(). */
    int         gfx_scale;     /* GFX frames ONLY: the user's size for the cue, in percent of
                                 * its FITTED size (SUB_GFX_SCALE_MIN..MAX, 100 = as fitted).
                                 * Stamped by the GFX backend from sub_engine_set_gfx_scale().
                                 * 0 (a frame nobody stamped) reads as 100. */
    SUB_EVENT  *events;        /* linked list, NULL = nothing to show       */
} SUB_FRAME;

/* The user's bitmap-subtitle scale, in percent of the cue's fitted size (see gfx_layout.h). */
#define SUB_GFX_SCALE_MIN      50
#define SUB_GFX_SCALE_MAX      300
#define SUB_GFX_SCALE_DEFAULT  100

/* ------------------------------------------------------------------
 * SUB_FMT_ID — engine backend selector. NOT the same thing as av.h's
 * SUB_FORMAT_* (SUB_FORMAT_SSA, SUB_FORMAT_PGS, SUB_FORMAT_WEBVTT, ...),
 * which identifies the on-disk/container codec format (12 values, used
 * for demux dispatch and codec_ffsub decoder selection). SUB_FMT_ID is
 * the much smaller set of engine backends those 12 formats collapse
 * onto (3 values) — e.g. SUB_FORMAT_WEBVTT, SUB_FORMAT_MOV_TEXT, and
 * SUB_FORMAT_TEXT are all plain text and all map to SUB_FMT_SRT.
 * There is no numeric relationship between the two enums; the mapping
 * from SUB_FORMAT_* to SUB_FMT_ID is semantic and lives in exactly one
 * place: sub_fmt_from_format() in sub_format.h/.c. Do not re-derive it
 * ad hoc at call sites.
 * ------------------------------------------------------------------ */

typedef enum {
    SUB_FMT_SRT     = 0,
    SUB_FMT_SSA     = 1,   /* via libass */
    SUB_FMT_GFX     = 2,   /* NEW: Universal OpenGL Bitmap Backend */
    SUB_FMT_UNKNOWN = -1,
} SUB_FMT_ID;

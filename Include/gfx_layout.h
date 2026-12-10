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

#ifndef GFX_LAYOUT_H
#define GFX_LAYOUT_H
/*
 * GFX (PGS/VobSub) placement on the subtitle canvas. Pure arithmetic with no GL/EGL
 * dependency so the host tests can exercise it; shared by the GL path and the CPU blender
 * (3D) in sub_render_gl.c so they can't drift apart.
 *
 * ev->x/y/w/h are in the subtitle stream's own coordinate frame (gfx_stream_w x gfx_stream_h:
 * the PGS PCS plane / the VobSub DVD canvas). The canvas (video_w x video_h on the frame) is the
 * subtitle VIEWPORT: whatever area SurfaceController gave the subtitle view -- the visible
 * screen when the video is zoomed or cropped, the video box when subtitles may not use the
 * bars, the whole area when they may.
 *
 * Placement is decided by the viewport and the subtitle plane. Zoom, crop and forced video
 * aspect ratios can change the visible viewport. Scaling subtitles with the zoomed video
 * box itself would enlarge them or push them off screen. Positioned ASS/SSA follows the
 * video through its own backend.
 *
 *   1. NOMINAL: correct for the source pixel aspect and centre the plane in the viewport.
 *      Widescreen PGS over original 4:3 video uses the picture height and origin instead.
 *      When the viewport extends into letterbox bars, keep the authored vertical placement:
 *      a wide DVD pixel can expand the plane horizontally, and step 2 fits the visible cue.
 *
 *   2. FIT (margins): the cue must lie inside the viewport minus a small margin on every side.
 *      A cue that does not fit is first moved (down from the top edge, in from the sides);
 *      only if it is larger than that area is it shrunk, uniformly, about its bottom centre
 *      (so it stays low, where subtitles are expected). A cue that already fits is left
 *      exactly where the authored position puts it. These are the cue's FITTED bounds with
 *      the controls hidden: the reference for the user scale (100%) and what the user position
 *      is measured on.
 *
 *   3. USER SCALE: the user's size (gfx_scale, percent, SUB_GFX_SCALE_MIN..MAX = 50..300, 100 =
 *      no change). 100% is the FITTED size from step 2, not the authored one: a cue that had to
 *      be shrunk to fit the side margins is 100% at that shrunk size, so 150% really is one and
 *      a half times what the user sees at 100%, whether or not step 2 had to shrink it. So the
 *      cue is resized uniformly, about the bottom centre of the cue as it stands (the anchor of
 *      every shrink here, and so of the 100% placement), by the shrink step 2 needed times the
 *      user's factor. Every size, whichever scale it comes from, is therefore laid out the one
 *      way, from the same anchor: the same displayed size is always at the same horizontal
 *      place, and the cue moves continuously as the value changes, also across 100 (which is
 *      just factor 1). The resized cue is fitted into the margins to see where it ends up with
 *      the controls hidden (moved in, and shrunk only if it is larger than the area), so a size
 *      that does not fit stops growing at the screen edge instead of leaving the screen; those
 *      scaled, fitted bounds are what the user position is measured on. Exactly 100 (or an
 *      unstamped 0) changes nothing at all: the placement is the one steps 2, 4 and 5 give.
 *
 *   4. USER POSITION: the user's vertical position (gfx_vpos, -100..100) shifts the whole
 *      fitted cue vertically; 0 changes nothing. It is always RELATIVE to the fitted place, so
 *      a positive value only ever moves the cue up and a negative one only ever down:
 *        +100 = up until the TOP of the cue reaches the top margin of the viewport,
 *        -100 = down until the BOTTOM of the cue reaches the bottom margin of the viewport,
 *        in between = that fraction of the distance available in that direction.
 *      The distance is measured on the fitted bounds, so a cue that was shrunk to fit the side
 *      margins still reaches the margin exactly (measuring the unshrunk cue would stop it
 *      short). "The cue" is the union of the frame's bitmap events, so an upper and a lower
 *      bitmap move together with their layout intact and the limit is set by whichever reaches
 *      the margin first. The distance is measured with the controls HIDDEN: the saved value
 *      means the same thing whether or not the controls are showing. Because the distance is
 *      what is left in each direction, a step up and a step down are generally not the same
 *      size, and a cue already at a margin has nothing left to move towards it. Everything is
 *      in viewport fractions: no pixel range comes from the player, so a resize cannot leave
 *      the two out of step.
 *
 *   5. CONTROL CLEARANCE: the cue, moved vertically by what steps 2 to 4 moved it, is fitted
 *      again, now also keeping gfx_inset_bottom (playback controls / system bars) clear at the
 *      bottom: it is moved up above the controls, and only if it is larger than the area left
 *      is it shrunk, again about its bottom centre. A cue that fits keeps exactly the place
 *      steps 2 to 4 gave it, and returns there when the controls hide. Near the bottom
 *      several user positions can therefore land on the same place while the controls are up
 *      (and a scale that fits with the controls hidden can be shrunk a little while they show).
 *      With the controls hidden the inset is 0 and this step changes nothing.
 *
 * codec_ffsub blends every rectangle of a cue into ONE bounding-box bitmap, so a cue is a
 * single event and its rectangles share one scale and translation by construction. The code
 * below still works on the union of the frame's bitmap events, so a frame with several events
 * (should a backend ever produce one) is moved and scaled as one unit with its relative
 * layout preserved.
 */
#include "sub_types.h"

// Fraction of the viewport kept clear at each edge.
#define GFX_EDGE_MARGIN 0.01f

// Cap on the reserved bottom space, as a fraction of the viewport height, so a bogus inset
// can never leave no room for the cue.
#define GFX_MAX_INSET 0.5f

// A cue's union (the frame's bitmap events together) and the event being mapped, as boxes in
// viewport pixels, plus the total uniform scale applied so far on top of the nominal one.
typedef struct { float ux0, uy0, ux1, uy1, ex, ey, ew, eh, k; } GFX_BOX;

// Fit the union into the area ax0..ax1 x ay0..ay1: move it, and shrink it uniformly about its
// bottom centre only if it is larger than the area. The event is carried along.
static inline void gfx_fit_box(GFX_BOX *b, float ax0, float ay0, float ax1, float ay1) {
    const float uw = b->ux1 - b->ux0, uh = b->uy1 - b->uy0;
    float k = 1.0f;                                  // uniform shrink, never an enlargement
    if (uw > ax1 - ax0) k = (ax1 - ax0) / uw;
    if (uh > ay1 - ay0 && (ay1 - ay0) / uh < k) k = (ay1 - ay0) / uh;

    const float anchor_x = (b->ux0 + b->ux1) * 0.5f, anchor_y = b->uy1;   // bottom centre of the union
    const float nx0 = anchor_x + (b->ux0 - anchor_x) * k, nx1 = anchor_x + (b->ux1 - anchor_x) * k;
    const float ny0 = anchor_y + (b->uy0 - anchor_y) * k, ny1 = anchor_y;

    float dx = 0.0f, dy = 0.0f;
    if (nx1 > ax1) dx = ax1 - nx1; else if (nx0 < ax0) dx = ax0 - nx0;
    if (ny1 > ay1) dy = ay1 - ny1; else if (ny0 < ay0) dy = ay0 - ny0;

    b->ex = anchor_x + (b->ex - anchor_x) * k + dx;
    b->ey = anchor_y + (b->ey - anchor_y) * k + dy;
    b->ew *= k; b->eh *= k;
    b->ux0 = nx0 + dx; b->ux1 = nx1 + dx; b->uy0 = ny0 + dy; b->uy1 = ny1 + dy;
    b->k *= k;
}

// Resize the union (and the carried event) uniformly by k about the union's bottom centre,
// without moving it otherwise. The same anchor gfx_fit_box() shrinks about.
static inline void gfx_scale_box(GFX_BOX *b, float k) {
    const float anchor_x = (b->ux0 + b->ux1) * 0.5f, anchor_y = b->uy1;   // bottom centre of the union
    b->ux0 = anchor_x + (b->ux0 - anchor_x) * k;  b->ux1 = anchor_x + (b->ux1 - anchor_x) * k;
    b->uy0 = anchor_y + (b->uy0 - anchor_y) * k;  /* uy1 is the anchor */
    b->ex  = anchor_x + (b->ex  - anchor_x) * k;  b->ey  = anchor_y + (b->ey  - anchor_y) * k;
    b->ew *= k; b->eh *= k;
    b->k  *= k;
}

static inline void gfx_map_to_canvas(const SUB_FRAME *f, const SUB_EVENT *ev,
                                     float *out_x, float *out_y, float *out_w, float *out_h,
                                     float *out_sx, float *out_sy) {
    const float cw = (float)f->video_w, ch = (float)f->video_h;                // viewport
    const float fw = (float)f->gfx_stream_w, fh = (float)f->gfx_stream_h;     // stream frame

    if (cw <= 0.0f || ch <= 0.0f || fw <= 0.0f || fh <= 0.0f) {                // nothing known
        *out_x = (float)ev->x; *out_y = (float)ev->y;
        *out_w = (float)ev->w; *out_h = (float)ev->h;
        *out_sx = *out_sy = 1.0f;
        return;
    }

    // 1. Correct the DVD pixel aspect before fitting. With bars enabled a width-limited
    // anamorphic plane would otherwise shrink vertically back into the picture, undoing
    // the extra subtitle space. Keep the original vertical extent there (see step 2).
    const float par = f->gfx_pixel_aspect > 0.0f ? f->gfx_pixel_aspect : 1.0f;
    const int has_bars = f->video_box_h > 0 && f->video_box_h < f->video_h;
    const float fit_w = has_bars && par > 1.0f ? fw : fw * par;
    float sy = cw / fit_w;
    if (ch / fh < sy) sy = ch / fh;
    float oy = (ch - fh * sy) * 0.5f;
    // A widescreen PGS plane can describe a pillarboxed 4:3 master. Match the
    // picture's height and centre so removing the side bars preserves authored Y.
    // Box and viewport updates arrive separately during rotation.
    if (f->gfx_fit_picture_height && f->video_box_x == 0 && f->video_box_w == f->video_w &&
        f->video_box_h > 0 && f->video_box_y >= 0 && f->video_box_y <= f->video_h - f->video_box_h) {
        sy = f->video_box_h / fh;
        oy = (float)f->video_box_y;
    }
    const float sx = sy * par;
    const float ox = (cw - fw * sx) * 0.5f;

    // Union of the frame's bitmap events (always including ev), nominal placement.
    GFX_BOX b;
    b.ex = ox + ev->x * sx; b.ey = oy + ev->y * sy; b.ew = ev->w * sx; b.eh = ev->h * sy; b.k = 1.0f;
    b.ux0 = b.ex;           b.uy0 = b.ey;           b.ux1 = b.ex + b.ew; b.uy1 = b.ey + b.eh;
    for (const SUB_EVENT *e = f->events; e; e = e->next) {
        if (e->kind != SUB_EVENT_BITMAP) continue;
        const float x0 = ox + e->x * sx, y0 = oy + e->y * sy;
        if (x0 < b.ux0) b.ux0 = x0;
        if (y0 < b.uy0) b.uy0 = y0;
        if (x0 + e->w * sx > b.ux1) b.ux1 = x0 + e->w * sx;
        if (y0 + e->h * sy > b.uy1) b.uy1 = y0 + e->h * sy;
    }

    // 2. the cue's fitted bounds with the controls hidden: the nominal cue fitted into the
    // viewport minus the margins. Measured on a copy; it is the 100% of the user's scale and
    // decides how far the cue may move.
    const float ax0 = cw * GFX_EDGE_MARGIN, ax1 = cw - cw * GFX_EDGE_MARGIN;
    const float my  = ch * GFX_EDGE_MARGIN;
    GFX_BOX hid = b;
    gfx_fit_box(&hid, ax0, my, ax1, ch - my);

    // 3. the user's scale, relative to the FITTED size: the cue is resized by the shrink step 2
    // needed (hid.k, 1 if none) times the user's factor, so 100% is what step 2 produced and not
    // the authored size. It is resized about the same bottom centre as every other shrink here
    // (the nominal cue's), not about the fitted copy's, which step 2 may have nudged sideways: one
    // anchor for every scale, so that the same displayed size is at the same horizontal place
    // whichever scale it comes from, and nothing jumps when the value crosses 100 (factor 1
    // is the placement of the unscaled path, which is why that path can skip all of this). The
    // resized cue is then fitted into the margins once more, to see where it ends up with the
    // controls hidden (it may not fit any more); the user position is measured on that.
    int scale = f->gfx_scale;
    if (scale <= 0) scale = SUB_GFX_SCALE_DEFAULT;                  // an unstamped frame
    if (scale < SUB_GFX_SCALE_MIN) scale = SUB_GFX_SCALE_MIN;
    if (scale > SUB_GFX_SCALE_MAX) scale = SUB_GFX_SCALE_MAX;
    if (scale != SUB_GFX_SCALE_DEFAULT) {
        gfx_scale_box(&b, hid.k * (float)scale * 0.01f);
        hid = b;
        gfx_fit_box(&hid, ax0, my, ax1, ch - my);
    }

    // 4. the user's vertical position: one vertical shift for the whole union, a fraction of the
    // distance left, from the fitted bounds, to the viewport's top / bottom margin.
    float shift = 0.0f;
    {
        int v = f->gfx_vpos;
        if (v > 100) v = 100;
        if (v < -100) v = -100;
        if (v > 0) {
            float room = hid.uy0 - my;                                 // up to the top margin
            if (room < 0.0f) room = 0.0f;
            shift = -(float)v * 0.01f * room;
        } else if (v < 0) {
            float room = (ch - my) - hid.uy1;                          // down to the bottom margin
            if (room < 0.0f) room = 0.0f;
            shift = (float)(-v) * 0.01f * room;
        }
    }
    // The nominal cue (at the user's size) goes where the hidden fit put it, vertically, plus the
    // user's shift. With the controls hidden the fit below then changes nothing, so the result is
    // the fitted cue plus the shift exactly; and at 0 it is the plain placement.
    shift += hid.uy1 - b.uy1;
    b.uy0 += shift; b.uy1 += shift; b.ey += shift;

    // 5. control clearance: fit with the reserved bottom space taken off the bottom.
    float inset = (float)f->gfx_inset_bottom;
    if (inset < 0.0f) inset = 0.0f;
    if (inset > ch * GFX_MAX_INSET) inset = ch * GFX_MAX_INSET;
    gfx_fit_box(&b, ax0, my, ax1, ch - inset - my);

    *out_x = b.ex;
    *out_y = b.ey;
    *out_w = b.ew;
    *out_h = b.eh;
    *out_sx = sx * b.k; *out_sy = sy * b.k;
}

#endif

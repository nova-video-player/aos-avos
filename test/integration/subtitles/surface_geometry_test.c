// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0

// Screen-space examples shared with SurfaceGeometryTest. No window, GL context or fonts.
#include "gfx_layout.h"
#include "ssa_geometry.h"
#include "sub_format.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int x, y, w, h; } Rect;
typedef struct { float x, y, w, h; } Cue;
static const char *name;
static int failures;

static void equal_within(const char *field, double got, double expected, double tolerance) {
    if (!isfinite(got) || fabs(got - expected) > tolerance) {
        printf("FAIL %s %s: got %.3f, expected %.3f\n", name, field, got, expected);
        failures++;
    }
}

static void equal(const char *field, double got, double expected) {
    equal_within(field, got, expected, .01);
}

// Inspect the actual SRT-generated style at the boundary where it enters libass.
// Parsing a track gives us alignment and script margins without rasterizing glyphs.
static int inspect_srt_header(SUB_FORMAT_BACKEND *be, const SUB_FORMAT_OPEN_PARAMS *p) {
    (void)be;
    ASS_Library *lib = ass_library_init();
    ASS_Track *track = ass_new_track(lib);
    ass_process_codec_private(track, (char *)p->codec_private, p->codec_private_size);
    if (track->n_styles > 0) {
        const ASS_Style *s = &track->styles[track->n_styles - 1];
        equal("SRT bottom center", s->Alignment, 2);
        equal("SRT automatic paragraph direction", s->Encoding, -1);
        equal("SRT left style margin", s->MarginL, 20);
        equal("SRT right style margin", s->MarginR, 20);
        equal("SRT initial bottom style margin", s->MarginV, 10);
    } else {
        equal("SRT generated style", track->n_styles, 1);
    }
    ass_free_track(track);
    ass_library_done(lib);
    return 0;
}

static int close_recorder(SUB_FORMAT_BACKEND *be) { (void)be; return 0; }

SUB_FORMAT_BACKEND *sub_format_ssa_create(void) {
    SUB_FORMAT_BACKEND *be = calloc(1, sizeof(*be));
    be->open = inspect_srt_header;
    be->close = close_recorder;
    return be;
}

extern SUB_FORMAT_BACKEND *sub_format_srt_create(void);

static Cue check_bitmap(const char *kind, SUB_FRAME *frame, SUB_EVENT event, Rect canvas, Cue expected) {
    Cue actual;
    float sx, sy;
    frame->events = &event;
    gfx_map_to_canvas(frame, &event, &actual.x, &actual.y, &actual.w, &actual.h, &sx, &sy);
    actual.x += canvas.x;
    actual.y += canvas.y;
    if (fabsf(actual.x - expected.x) > .01f || fabsf(actual.y - expected.y) > .01f ||
        fabsf(actual.w - expected.w) > .01f || fabsf(actual.h - expected.h) > .01f ||
        !isfinite(actual.x + actual.y + actual.w + actual.h)) {
        printf("FAIL %s %s: got %.3f %.3f %.3f %.3f, expected %.3f %.3f %.3f %.3f\n",
               name, kind, actual.x, actual.y, actual.w, actual.h, expected.x, expected.y, expected.w, expected.h);
        failures++;
    }
    frame->events = NULL;
    return actual;
}

// A cue authored high on the plane and a user moving that cue all the way up are
// different operations. Only the latter should always reach the canvas's 1% margin.
static void check_upper_cues(Rect c, Rect v, int original, double par) {
    for (int pgs = 0; pgs <= 1; pgs++) {
        int pw = pgs ? 1920 : 720, ph = pgs ? 1080 : 576;
        SUB_FRAME f = {.video_w = c.w, .video_h = c.h, .video_box_x = v.x - c.x,
                       .video_box_y = v.y - c.y, .video_box_w = v.w, .video_box_h = v.h,
                       .gfx_stream_w = pw, .gfx_stream_h = ph, .gfx_pixel_aspect = pgs ? 1 : par,
                       .gfx_fit_picture_height = pgs && original};
        SUB_EVENT e = {.kind = SUB_EVENT_BITMAP, .x = 3 * pw / 8, .y = ph / 8, .w = pw / 4, .h = ph / 8};
        // The known cue occupies the middle quarter horizontally and is 1/8 plane high.
        // On an extended canvas a wide DVD pixel can expand horizontally into the margins.
        double pixel_width = pgs ? 1 : par;
        double plane_width = pw * (v.h < c.h && pixel_width > 1 ? 1 : pixel_width);
        double scale = fmin(c.w / plane_width, (double)c.h / ph);
        double center_y = c.y + c.h * .5;
        if (pgs && original) {
            scale = (double)v.h / ph;
            center_y = v.y + v.h * .5;
        }
        double w = .25 * pw * pixel_width * scale;
        Cue expected = {c.x + (c.w - w) * .5, fmax(c.y + .01 * c.h, center_y - .375 * ph * scale),
                        w, ph * scale / 8};
        check_bitmap(pgs ? "authored upper PGS" : "authored upper VobSub", &f, e, c, expected);
        f.gfx_vpos = 100;
        expected.y = c.y + .01 * c.h;
        Cue moved = check_bitmap(pgs ? "PGS moved to canvas top" : "VobSub moved to canvas top", &f, e, c, expected);
        // The picture can be displaced by a side cutout. Its midpoint is the reading
        // axis even in a black bar. Cropping an odd width can round the origin by half a pixel.
        double center_x = v.x + v.w * .5;
        equal_within("upper dialogue centered on video", moved.x + moved.w * .5, center_x, .501);
        // A sign authored one eighth of the plane to the right of that dialogue keeps
        // its displacement at the upper limit as well.
        e.x += pw / 8;
        expected.x += pw / 8 * pixel_width * scale;
        check_bitmap(pgs ? "upper off-center PGS sign" : "upper off-center VobSub sign", &f, e, c, expected);
    }
}

static int check_player_matrix(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) { perror(path); return 1; }
    char line[512], scenario[192];
    int rows = 0;
    while (fgets(line, sizeof(line), file)) {
        Rect c, v;
        int original, crop;
        double par;
        if (sscanf(line, "%191s%d%d%d%d%d%d%d%d%d%lf%d", scenario, &c.x, &c.y, &c.w, &c.h,
                   &v.x, &v.y, &v.w, &v.h, &original, &par, &crop) != 12) {
            fprintf(stderr, "Invalid player geometry: %s", line);
            fclose(file);
            return 1;
        }
        name = scenario;
        SSA_GEOM g = ssa_geom_compute(c.w, c.h, v.x, v.y, v.w, v.h, 0, 0, crop);
        equal("text canvas height", g.frame_h, c.h);
        equal("text canvas width", g.frame_w, c.w);
        equal("text top margin", g.margin_t, v.y);
        equal("text bottom margin", g.margin_b, c.h - v.y - v.h);
        v.x += c.x;
        v.y += c.y;
        check_upper_cues(c, v, original, par);
        rows++;
    }
    int failed = !rows || ferror(file) || failures;
    fclose(file);
    printf("%s %d player layouts with SRT geometry and authored/user-positioned upper PGS and VobSub cues\n",
           failed ? "FAIL" : "ok", rows);
    return failed;
}

static void check_row(char *line) {
    char *fields[12], *next = line;
    for (size_t i = 0; i < 12; i++) {
        fields[i] = next;
        char *bar = strchr(next, '|');
        if ((bar != NULL) != (i < 11)) { fprintf(stderr, "Malformed geometry row: %s\n", line); exit(2); }
        if (bar) { *bar = '\0'; next = bar + 1; }
    }
    name = fields[0];
    Rect v, c;
    Cue pgs, dvd;
    int rw, rh, pn, pd, original, crop, layout_h;
    if (sscanf(fields[2], "%d%d%d%d", &rw, &rh, &pn, &pd) != 4 ||
        sscanf(fields[6], "%d%d%d%d", &v.x, &v.y, &v.w, &v.h) != 4 ||
        sscanf(fields[7], "%d%d%d%d", &c.x, &c.y, &c.w, &c.h) != 4 ||
        sscanf(fields[8], "%d%d", &original, &crop) != 2 || sscanf(fields[9], "%d", &layout_h) != 1 ||
        sscanf(fields[10], "%f%f%f%f", &pgs.x, &pgs.y, &pgs.w, &pgs.h) != 4 ||
        sscanf(fields[11], "%f%f%f%f", &dvd.x, &dvd.y, &dvd.w, &dvd.h) != 4 || pd <= 0) {
        fprintf(stderr, "Invalid geometry for %s\n", name);
        exit(2);
    }

    int before = failures;
    SSA_GEOM g = ssa_geom_compute(c.w, c.h, v.x - c.x, v.y - c.y, v.w, v.h, rw, rh, crop);
    equal("SRT frame width", g.frame_w, c.w);
    equal("SRT frame height", g.frame_h, c.h);
    equal("SRT left margin", g.margin_l, v.x - c.x);
    equal("SRT top margin", g.margin_t, v.y - c.y);
    equal("SRT right margin", g.margin_r, c.x + c.w - v.x - v.w);
    equal("SRT bottom margin", g.margin_b, c.y + c.h - v.y - v.h);
    equal("SRT dialogue layout height", g.layout_h, layout_h);

    SUB_FRAME f = {.video_w = c.w, .video_h = c.h, .video_box_x = v.x - c.x, .video_box_y = v.y - c.y,
                   .video_box_w = v.w, .video_box_h = v.h, .gfx_fit_picture_height = original,
                   .gfx_stream_w = 1920, .gfx_stream_h = 1080};
    check_bitmap("PGS", &f, (SUB_EVENT){.kind=SUB_EVENT_BITMAP, .x=480, .y=810, .w=960, .h=108}, c, pgs);
    f.gfx_stream_w = 720;
    f.gfx_stream_h = 576;
    f.gfx_pixel_aspect = (float)pn / pd;
    f.gfx_fit_picture_height = 0;
    check_bitmap("VobSub", &f, (SUB_EVENT){.kind=SUB_EVENT_BITMAP, .x=180, .y=432, .w=360, .h=72}, c, dvd);
    check_upper_cues(c, v, original, (double)pn / pd);
    if (failures == before) printf("ok   %s\n", name);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    FILE *fixture = fopen(argv[1], "r");
    if (!fixture) { perror(argv[1]); return 2; }
    name = "SRT";
    SUB_FORMAT_BACKEND *be = sub_format_srt_create();
    SUB_FORMAT_OPEN_PARAMS params = {.video_w = 1080, .video_h = 2400};
    if (be->open(be, &params) != 0) return 2;
    be->close(be);
    free(be);

    char line[1024];
    int rows = 0;
    while (fgets(line, sizeof(line), fixture)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        check_row(line);
        rows++;
    }
    int failed = ferror(fixture) || !rows || failures;
    fclose(fixture);
    const char *matrix = getenv("NOVA_TEST_SURFACE_MATRIX");
    if (matrix && check_player_matrix(matrix)) failed = 1;
    return failed ? 1 : 0;
}

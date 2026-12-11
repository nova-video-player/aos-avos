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

#include "ssa_geometry.h"
#include "host_font.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Text is rendered with the font file the harness found on this machine (HOST_TEST_FONT, see
 * host_font.h): registered with libass directly and with NO system font provider, so the same file
 * is used on Linux and macOS whether or not fontconfig exists. Run by hand without the variable it
 * falls back to the system's "DejaVu Sans" through libass's own font discovery. */
static int g_have_font_file;
static void use_test_font(ASS_Library *lib) {
    const char *path = getenv("HOST_TEST_FONT");
    if (!path || !path[0]) return;
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open test font %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    fclose(f);
    ass_add_font(lib, "hosttestfont", buf, (size_t)n);   /* libass copies the data */
    free(buf);
    g_have_font_file = 1;
}

static void cb(int l, const char *f, va_list v, void *d) { (void)l; (void)f; (void)v; (void)d; }
typedef struct { int x0, y0, x1, y1, n; } BB;

static BB render(const SSA_GEOM *g, const char *script) {
    ASS_Library *lib = ass_library_init(); ass_set_message_cb(lib, cb, NULL);
    ASS_Renderer *r = ass_renderer_init(lib);
    use_test_font(lib);                                   /* before ass_set_fonts() */
    ass_set_fonts(r, NULL, test_font_family(), g_have_font_file ? ASS_FONTPROVIDER_NONE : ASS_FONTPROVIDER_AUTODETECT, NULL, 0);
    ssa_geom_apply(r, g);
    char *filled = with_font(script);
    ASS_Track *t = ass_read_memory(lib, filled, strlen(filled), NULL);
    int ch; ASS_Image *im = ass_render_frame(r, t, 1000, &ch);
    BB b = { 1 << 30, 1 << 30, -1, -1, 0 };
    for (; im; im = im->next)
        for (int y = 0; y < im->h; y++)
            for (int x = 0; x < im->w; x++)
                if (im->bitmap[y * im->stride + x]) {
                    int X = im->dst_x + x, Y = im->dst_y + y;
                    if (X < b.x0) b.x0 = X;
                    if (Y < b.y0) b.y0 = Y;
                    if (X > b.x1) b.x1 = X;
                    if (Y > b.y1) b.y1 = Y;
                    b.n++;
                }
    ass_free_track(t); ass_renderer_done(r); ass_library_done(lib);
    free(filled);
    return b;
}

#define HDR(px, py, sbas, outl) \
 "[Script Info]\nScriptType: v4.00+\nPlayResX: " #px "\nPlayResY: " #py "\nScaledBorderAndShadow: " sbas "\n\n" \
 "[V4+ Styles]\nFormat: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,Alignment,MarginL,MarginR,MarginV,Encoding\n" \
 "Style: Default," FONT_PLACEHOLDER ",48,&H00FFFFFF,&H00FFFFFF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1," #outl ",0,2,10,10,30,1\n\n" \
 "[Events]\nFormat: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
#define EV(txt) "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,," txt "\n"

static int fails = 0;
static void check(const char *what, int got, int want) {
    if (got != want) { printf("      FAIL %-34s got %d, want %d\n", what, got, want); fails++; }
}

// scenario: canvas + box + coded size. Every check compares against the same script rendered
// on a frame that IS the video box (no bars), shifted by the box origin.
static void scenario(const char *name, int cw, int ch, int bx, int by, int bw, int bh, int rw, int rh) {
    printf("\n== %s   canvas %dx%d  box (%d,%d) %dx%d  coded %dx%d\n", name, cw, ch, bx, by, bw, bh, rw, rh);
    SSA_GEOM g   = ssa_geom_compute(cw, ch, bx, by, bw, bh, rw, rh, 0);
    SSA_GEOM ref = ssa_geom_compute(g.content_w, g.content_h, 0, 0, g.content_w, g.content_h, rw, rh, 0);
    printf("   -> margins t=%d b=%d l=%d r=%d  content %dx%d  storage %dx%d\n",
           g.margin_t, g.margin_b, g.margin_l, g.margin_r, g.content_w, g.content_h, g.storage_w, g.storage_h);

    // Ordinary top-center dialogue uses the canvas top even when the picture starts
    // lower. The positioned signs below should instead move with the picture.
    const char *top_dialogue = HDR(1920,1080,"yes",0) EV("{\\an8}HHHH");
    BB top = render(&g, top_dialogue), top_ref = render(&ref, top_dialogue);
    check("top dialogue is visible", top.n > 0 && top_ref.n > 0, 1);
    check("top dialogue uses the canvas top", top.y0, top_ref.y0);

    struct { const char *n; const char *s; int dy_bottom; } T[] = {
        { "1920x1080  regular bottom", HDR(1920,1080,"yes",0) EV("HHHH"), 1 },
        { "1280x720   regular bottom", HDR(1280,720,"yes",0)  EV("HHHH"), 1 },
        { "384x288    regular bottom", HDR(384,288,"no",0)    EV("HHHH"), 1 },
        { "1920x1080  \\an7\\pos(0,0)",  HDR(1920,1080,"yes",0) EV("{\\an7\\pos(0,0)}HHHH"), 0 },
        { "1920x1080  \\an3\\pos(W,H)",  HDR(1920,1080,"yes",0) EV("{\\an3\\pos(1920,1080)}HHHH"), 0 },
        { "384x288 SBAS=no outline=6",   HDR(384,288,"no",6)    EV("HHHH"), 1 },
    };
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        BB a = render(&g, T[i].s), r = render(&ref, T[i].s);
        // Regular bottom-aligned text is deliberately placed against the FRAME bottom (use_margins),
        // so vs. a bars-free reference it shifts down by the total bar height; positioned text is
        // placed against the video box, so it shifts by the box origin only.
        int want_y0 = r.y0 + (T[i].dy_bottom ? g.margin_t + g.margin_b : g.margin_t);
        int want_y1 = r.y1 + (T[i].dy_bottom ? g.margin_t + g.margin_b : g.margin_t);
        printf("   %-28s ink %3dx%-3d @(%4d,%4d)   ref %3dx%-3d\n", T[i].n,
               a.x1 - a.x0 + 1, a.y1 - a.y0 + 1, a.x0, a.y0, r.x1 - r.x0 + 1, r.y1 - r.y0 + 1);
        check("ink width  == ref", a.x1 - a.x0 + 1, r.x1 - r.x0 + 1);
        check("ink height == ref", a.y1 - a.y0 + 1, r.y1 - r.y0 + 1);
        check("x offset   == ref + box_x", a.x0, r.x0 + g.margin_l);
        check("y top      as expected", a.y0, want_y0);
        check("y bottom   as expected", a.y1, want_y1);
    }
}


// Video box taller than the visible canvas, either centred or top-aligned.
//  - ORDINARY dialogue must look exactly like it does on a plain visible-screen canvas: same size,
//    same place, fully inside the frame.
//  - \pos / \move events must keep their mapping to the VIDEO: identical to a render on a frame
//    that IS the whole box, shifted up by the clipped amount.
static void overflow_scenario(const char *name, int cw, int ch, int bw, int bh, int rw, int rh, int top_aligned) {
    int by = top_aligned ? 0 : (ch - bh) / 2;
    printf("\n== %s   canvas %dx%d  box (0,%d) %dx%d  coded %dx%d\n", name, cw, ch, by, bw, bh, rw, rh);
    SSA_GEOM g      = ssa_geom_compute(cw, ch, 0, by, bw, bh, rw, rh, top_aligned ? ch : 0);
    SSA_GEOM screen = ssa_geom_compute(cw, ch, 0, 0, cw, ch, rw, rh, 0);          // plain visible screen
    SSA_GEOM boxref = ssa_geom_compute(bw, bh, 0, 0, bw, bh, rw, rh, 0);          // frame == whole box
    printf("   -> margins t=%d b=%d l=%d r=%d  content %dx%d layout_h %d (screen layout_h %d)\n",
           g.margin_t, g.margin_b, g.margin_l, g.margin_r, g.content_w, g.content_h, g.layout_h, screen.layout_h);
    check("overflow accepted (top margin)", g.margin_t == by, 1);
    check("overflow accepted (negative bottom margin)", g.margin_b, ch - bh - by);
    check("layout_h is the visible height",           g.layout_h, ch);

    const char *reg[] = { HDR(1920,1080,"yes",0) EV("HHHH"), HDR(1280,720,"yes",0) EV("HHHH"),
                          HDR(384,288,"no",0) EV("HHHH") };
    for (unsigned i = 0; i < sizeof reg / sizeof *reg; i++) {
        BB a = render(&g, reg[i]), r = render(&screen, reg[i]);
        printf("   regular #%u   ink %3dx%-3d @(%4d,%4d)..(%4d,%4d)  screen-ref %3dx%-3d @(%4d,%4d)\n", i,
               a.x1 - a.x0 + 1, a.y1 - a.y0 + 1, a.x0, a.y0, a.x1, a.y1, r.x1 - r.x0 + 1, r.y1 - r.y0 + 1, r.x0, r.y0);
        check("regular: ink height == screen ref", a.y1 - a.y0 + 1, r.y1 - r.y0 + 1);
        check("regular: y top == screen ref",      a.y0, r.y0);
        check("regular: y bottom == screen ref",   a.y1, r.y1);
        check("regular: fully on screen (top)",    a.y0 >= 0, 1);
        check("regular: fully on screen (bottom)", a.y1 < ch, 1);
    }
    const char *pos[] = { HDR(1920,1080,"yes",0) EV("{\\an5\\pos(960,540)}HHHH"),
                          HDR(1920,1080,"yes",0) EV("{\\an5\\pos(300,900)}HHHH"),
                          HDR(384,288,"no",0)    EV("{\\an5\\pos(192,144)}HHHH") };
    for (unsigned i = 0; i < sizeof pos / sizeof *pos; i++) {
        BB a = render(&g, pos[i]), r = render(&boxref, pos[i]);
        printf("   \\pos #%u      ink %3dx%-3d @(%4d,%4d)   box-ref %3dx%-3d @(%4d,%4d)  (+margin_t %d)\n", i,
               a.x1 - a.x0 + 1, a.y1 - a.y0 + 1, a.x0, a.y0, r.x1 - r.x0 + 1, r.y1 - r.y0 + 1, r.x0, r.y0, g.margin_t);
        if (r.y0 + by >= ch || r.y1 + by < 0) {
            check("pos: cue outside the visible video is clipped", a.n, 0);
            continue;
        }
        check("pos: ink width  == box ref",  a.x1 - a.x0 + 1, r.x1 - r.x0 + 1);
        check("pos: ink height == box ref",  a.y1 - a.y0 + 1, r.y1 - r.y0 + 1);
        check("pos: x == box ref",           a.x0, r.x0);
        check("pos: y == box ref + margin_t", a.y0, r.y0 + g.margin_t);
    }
}

// Portrait: the video is scaled to the full height and is wider than the screen (Fit / Auto),
// so the box overflows HORIZONTALLY (negative x). Same contract as the vertical case:
//  - \pos events stay glued to the video (box origin x offset, same size);
//  - ordinary dialogue is laid out against the visible canvas: centred, fully on screen, at the
//    bottom. (Its size is libass's fit scale, layout_h / reference layout_h; sync_styles()
//    compensates for that in production, so it is the position and containment checked here.)
static void overflow_x_scenario(const char *name, int cw, int ch, int bw, int bh, int rw, int rh) {
    int bx = (cw - bw) / 2;                         // negative
    printf("\n== %s   canvas %dx%d  box (%d,0) %dx%d  coded %dx%d\n", name, cw, ch, bx, bw, bh, rw, rh);
    SSA_GEOM g      = ssa_geom_compute(cw, ch, bx, 0, bw, bh, rw, rh, 0);
    SSA_GEOM screen = ssa_geom_compute(cw, ch, 0, 0, cw, ch, rw, rh, 0);
    SSA_GEOM boxref = ssa_geom_compute(bw, bh, 0, 0, bw, bh, rw, rh, 0);
    printf("   -> margins l=%d r=%d t=%d b=%d  content %dx%d layout_h %d (screen layout_h %d)\n",
           g.margin_l, g.margin_r, g.margin_t, g.margin_b, g.content_w, g.content_h, g.layout_h, screen.layout_h);
    check("overflow accepted (negative left margin)",  g.margin_l == bx, 1);
    check("overflow accepted (negative right margin)", abs(g.margin_r - bx) <= 1, 1);
    check("layout_h < visible height (fit scale)",     g.layout_h < ch, 1);

    const char *reg[] = { HDR(1920,1080,"yes",0) EV("HHHH"), HDR(1280,720,"yes",0) EV("HHHH") };
    for (unsigned i = 0; i < sizeof reg / sizeof *reg; i++) {
        BB a = render(&g, reg[i]);
        printf("   regular #%u   ink %3dx%-3d @(%4d,%4d)..(%4d,%4d)\n", i,
               a.x1 - a.x0 + 1, a.y1 - a.y0 + 1, a.x0, a.y0, a.x1, a.y1);
        check("regular: ink drawn",                a.n > 0, 1);
        check("regular: fully on screen (left)",   a.x0 >= 0, 1);
        check("regular: fully on screen (right)",  a.x1 < cw, 1);
        check("regular: fully on screen (bottom)", a.y1 < ch, 1);
        check("regular: horizontally centred",     abs((a.x0 + a.x1) / 2 - cw / 2) <= 2, 1);
        check("regular: at the bottom of the screen", a.y1 > ch - ch / 6, 1);
    }
    const char *pos[] = { HDR(1920,1080,"yes",0) EV("{\\an5\\pos(960,540)}HHHH"),
                          HDR(1920,1080,"yes",0) EV("{\\an5\\pos(1000,700)}HHHH") };
    for (unsigned i = 0; i < sizeof pos / sizeof *pos; i++) {
        BB a = render(&g, pos[i]), r = render(&boxref, pos[i]);
        printf("   \\pos #%u      ink %3dx%-3d @(%4d,%4d)   box-ref %3dx%-3d @(%4d,%4d)  (box origin in canvas: %d)\n", i,
               a.x1 - a.x0 + 1, a.y1 - a.y0 + 1, a.x0, a.y0, r.x1 - r.x0 + 1, r.y1 - r.y0 + 1, r.x0, r.y0, bx);
        check("pos: ink width  == box ref",  a.x1 - a.x0 + 1, r.x1 - r.x0 + 1);
        check("pos: ink height == box ref",  a.y1 - a.y0 + 1, r.y1 - r.y0 + 1);
        check("pos: same spot on the video (x == box ref + box origin)", a.x0, r.x0 + bx);
        check("pos: y == box ref",           a.y0, r.y0);
    }
}

int main(void) {
    // Font sanity: every comparison below is "ink == reference ink", which two EMPTY renders also
    // satisfy. Prove the font works first so a missing font fails loudly instead of passing vacuously.
    {
        SSA_GEOM g = ssa_geom_compute(1920, 1080, 0, 0, 1920, 1080, 1920, 1080, 0);
        BB b = render(&g, HDR(1920,1080,"yes",0) EV("HHHH"));
        check("test font renders glyphs (is a usable font available? see HOST_TEST_FONT in TEST.md)", b.n > 0, 1);
        if (fails) { printf("\nSOME CHECKS FAILED (%d failed checks)\n", fails); return 1; }
    }
    // NOTE on "regular bottom" expectation: with use_margins the text sits against the FRAME
    // bottom, so relative to a video-only reference it moves down by (top bar + bottom bar).
    // For box-only frames (no bars) that shift is 0.
    scenario("portrait phone, 16:9 video, bars used", 1080, 2400, 0, 896, 1080, 608, 1920, 1080);
    scenario("landscape, video fills canvas",          1920, 1080, 0, 0, 1920, 1080, 1920, 1080);
    scenario("4:3 video on 16:9 TV (pillarbox only)",  1440, 1080, 0, 0, 1440, 1080, 1440, 1080);
    scenario("tablet portrait, 21:9 video",            1600, 2560, 0, 1015, 1600, 686, 2560, 1080);
    overflow_scenario("Fit width overflow: 16:9 w/ baked bars on 2404x1080", 2404, 1080, 2404, 1352, 3840, 2160, 0);
    overflow_scenario("Fit width overflow, small phone",                      1920, 1080, 1920, 1200, 3840, 2160, 0);
    scenario("projector 2.39:1 with lower bar", 1920, 1080, 0, 0, 1920, 803, 718, 576);
    overflow_scenario("projector Fit width crop", 1920, 1080, 1920, 1440, 1440, 1080, 1);
    check("unmarked top overflow falls back", ssa_geom_compute(1920,1080,0,0,1920,1440,1440,1080,0).margin_b, 0);
    check("stale projector height falls back", ssa_geom_compute(1920,1080,0,0,1920,1440,1440,1080,720).margin_b, 0);
    check("old projector box in taller canvas falls back",
          ssa_geom_compute(1920,1600,0,0,1920,1440,1440,1080,1080).content_h, 1600);
    overflow_x_scenario("Portrait Fit: 16:9 on 1080x2400",                    1080, 2400, 4267, 2400, 1920, 1080);
    overflow_x_scenario("Portrait Fit: 21:9 on 1080x2400",                    1080, 2400, 5736, 2400, 2560, 1080);
    printf("\n-- degenerate / transient inputs (must not produce negative margins or crash) --\n");
    scenario("transient: landscape box in old portrait canvas", 1080, 2400, 0, 0, 2400, 1080, 1920, 1080);
    scenario("box not known yet (all zero)",           1080, 2400, 0, 0, 0, 0, 1920, 1080);
    scenario("canvas not known yet",                   0, 0, 0, 0, 0, 0, 0, 0);
    scenario("rotated video reported un-rotated",      1080, 2400, 0, 896, 1080, 608, 1080, 1920);
    printf("\n%s (%d failed checks)\n", fails ? "SOME CHECKS FAILED" : "ALL CHECKS PASSED", fails);
    return fails != 0;
}

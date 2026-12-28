// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0

#include "../../../Source/sub_android_fonts.c"
#include <assert.h>

// Use synthetic Fontconfig patterns so the host need not have Android fonts.
static void add_face(FcFontSet *fonts, const char *family, const char *file, int index, unsigned code) {
    FcPattern *font = FcPatternCreate();
    FcCharSet *chars = FcCharSetCreate();
    assert(font && chars);
    assert(FcCharSetAddChar(chars, code));
    assert(FcPatternAddCharSet(font, FC_CHARSET, chars));
    FcCharSetDestroy(chars);
    assert(FcPatternAddBool(font, FC_OUTLINE, FcTrue));
    assert(FcPatternAddString(font, FC_FAMILY, (const FcChar8 *)family));
    assert(FcPatternAddString(font, FC_FILE, (const FcChar8 *)file));
    assert(FcPatternAddInteger(font, FC_INDEX, index));
    assert(FcFontSetAdd(fonts, font));
}

int main(void) {
    char locales[128];
    sub_font_locales(locales, sizeof(locales), "jpn", "en-US");
    assert(!strcmp(locales, "ja,en-US"));
    sub_font_locales(locales, sizeof(locales), "zh-TW", "en-US");
    assert(!strcmp(locales, "zh-TW,en-US"));
    sub_font_locales(locales, sizeof(locales), "und", "ko");
    assert(!strcmp(locales, "ko"));
    sub_font_locales(locales, sizeof(locales), "S01E01", "en-US");
    assert(!strcmp(locales, "en-US"));
    sub_font_locales(locales, sizeof(locales), "ja", NULL);
    assert(!locales[0]);
    puts("ok track locale, device locale and standalone mode");

    FcFontSet *fonts = FcFontSetCreate();
    assert(fonts);
    add_face(fonts, "Noto Serif Hebrew", "serif.ttf", 0, 0x5e9);
    add_face(fonts, "Noto Sans Hebrew", "sans.ttf", 0, 0x5e9);
    add_face(fonts, "Noto Sans CJK HK", "faces.ttc", 4, 0x65e5);
    add_face(fonts, "Noto Sans CJK JP", "faces.ttc", 0, 0x65e5);
    add_face(fonts, "Noto Sans Devanagari", "dev.ttf", 0, 0x939);
    add_face(fonts, "Noto Sans Devanagari UI", "ui.ttf", 2 << 16, 0x939);
    add_face(fonts, "Droid Sans Mono", "mono.ttf", 0, 'A');
    add_face(fonts, "Roboto", "regular.ttf", 5 << 16, 'A');
    assert(FcPatternAddString(fonts->fonts[fonts->nfont - 1], FC_FULLNAME, (const FcChar8 *)SUB_DEFAULT_FONT_FAMILY));
    assert(!strcmp(find_family(fonts, 0x65e5, "faces.ttc", 0), "Noto Sans CJK JP"));
    assert(!strcmp(find_family(fonts, 0x65e5, "faces.ttc", 4), "Noto Sans CJK HK"));
    assert(!strcmp(find_family(fonts, 0x939, "ui.ttf", 0), "Noto Sans Devanagari UI"));
    assert(!find_family(fonts, 0x5e9, "faces.ttc", 0));
    assert(!find_family(fonts, 0x5e9, "unknown.ttf", 0));
    puts("ok Android file, collection index, variable instance and glyph coverage");
    assert(!strcmp(find_family(fonts, 0x5e9, NULL, 0), "Noto Sans Hebrew"));
    assert(!strcmp(find_family(fonts, 0x939, NULL, 0), "Noto Sans Devanagari UI"));
    assert(!strcmp(find_family(fonts, 'A', NULL, 0), SUB_DEFAULT_FONT_FAMILY));
    assert(!find_family(fonts, 0x1f642, NULL, 0));
    puts("ok older Android prefers sans UI faces and defers unsupported text to libass");
    FcFontSetDestroy(fonts);
    return 0;
}

// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0

// Keep API 29 references weak so the same libavos loads on API 23-28.
#ifdef __ANDROID__
#ifndef __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__ 1
#endif
#include <android/font.h>
#include <android/font_matcher.h>
#endif

#include "sub_android_fonts.h"
#include "sub_style.h"
#include <fontconfig/fontconfig.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static bool is_language_tag(const char *tag) {
    if (!tag || !strcasecmp(tag, "und") || strlen(tag) >= 32) return false;
    const char *letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    size_t n = strspn(tag, letters);
    if (n != 2 && n != 3) return false;
    tag += n;
    while (*tag) {
        if (*tag++ != '-') return false;
        n = strspn(tag, letters);
        if (!n || n > 8) return false;
        tag += n;
    }
    return true;
}

// A Han character alone cannot distinguish the Japanese, Korean and Chinese
// faces of a collection. Prefer a known subtitle language over the UI locale.
void sub_font_locales(char *out, size_t size, const char *language, const char *device_locale) {
    if (!size) return;
    if (!device_locale || !*device_locale) {
        out[0] = '\0';
        return;
    }
    if (is_language_tag(language)) {
        if (!strcasecmp(language, "jpn")) language = "ja";
        if (!strcasecmp(language, "kor")) language = "ko";
        if (!strcasecmp(language, "chi") || !strcasecmp(language, "zho")) language = "zh";
        snprintf(out, size, "%s,%s", language, device_locale);
    } else {
        snprintf(out, size, "%s", device_locale);
    }
}

// Search the *untrimmed* system set. FcFontSort(trim=true) can discard
// the sans face if a serif face covering the same characters came first.
// The returned family is borrowed from Fontconfig. libass copies it and
// chooses the actual weight and slant, including for bold/italic overrides.
static const char *find_family(FcFontSet *fonts, unsigned int codepoint,
                               const char *path, size_t collection_index) {
    const char *sans = NULL;
    for (int i = 0; i < fonts->nfont; ++i) {
        FcPattern *font = fonts->fonts[i];
        FcCharSet *chars;
        FcChar8 *family;
        FcBool outline;
        if (FcPatternGetCharSet(font, FC_CHARSET, 0, &chars) != FcResultMatch ||
            !FcCharSetHasChar(chars, codepoint) ||
            FcPatternGetBool(font, FC_OUTLINE, 0, &outline) != FcResultMatch || !outline ||
            FcPatternGetString(font, FC_FAMILY, 0, &family) != FcResultMatch)
            continue;

        const char *name = (const char *)family;
        if (path) {
            FcChar8 *file;
            int index;
            // Fontconfig stores a variable font's named instance in the high bits.
            if (FcPatternGetString(font, FC_FILE, 0, &file) == FcResultMatch &&
                !strcmp(path, (const char *)file) &&
                FcPatternGetInteger(font, FC_INDEX, 0, &index) == FcResultMatch &&
                (index & 0xffffu) == collection_index)
                return name;
        } else {
            // A custom default may lack even Latin letters. Prefer Nova's
            // usual face over an arbitrary "Sans" match such as Droid Sans Mono.
            FcChar8 *full;
            if (FcPatternGetString(font, FC_FULLNAME, 0, &full) == FcResultMatch &&
                !strcmp((const char *)full, SUB_DEFAULT_FONT_FAMILY))
                return SUB_DEFAULT_FONT_FAMILY;
            if (strstr(name, "Sans") && !strstr(name, "Mono") && (!sans || strstr(name, " UI")))
                sans = name;
        }
    }
    return sans;
}

#ifdef __ANDROID__
static const char *match_android(FcFontSet *fonts, unsigned int codepoint, const char *locales)
    __INTRODUCED_IN(29) {
    uint16_t text[2] = { (uint16_t)codepoint, 0 };
    if (codepoint > 0xffff) {
        text[0] = 0xd800 + ((codepoint - 0x10000) >> 10);
        text[1] = 0xdc00 + (codepoint & 0x3ff);
    }

    AFontMatcher *matcher = AFontMatcher_create();
    if (!matcher) return NULL;
    AFontMatcher_setStyle(matcher, 500, false);
    AFontMatcher_setFamilyVariant(matcher, AFAMILY_VARIANT_COMPACT);
    AFontMatcher_setLocales(matcher, locales);
    AFont *font = AFontMatcher_match(matcher, "sans-serif", text, text[1] ? 2 : 1, NULL);
    const char *family = NULL;
    if (font) {
        family = find_family(fonts, codepoint, AFont_getFontFilePath(font), AFont_getCollectionIndex(font));
        AFont_close(font);
    }
    AFontMatcher_destroy(matcher);
    return family;
}
#endif

// Called only when the requested and default faces both lack this glyph.
// libass caches the selected face, so this is not a per-frame font lookup.
const char *sub_android_font_fallback(void *locales, FcConfig *config, unsigned int codepoint) {
    if (!codepoint || codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff))
        return NULL;
    FcFontSet *fonts = FcConfigGetFonts(config, FcSetSystem);
    if (!fonts) return NULL;

#ifdef __ANDROID__
    // Android initializes its font collection in the app process. A standalone
    // native process has no app locale and must not call the platform matcher.
    if (__builtin_available(android 29, *)) {
        if (locales && *(const char *)locales) {
            const char *family = match_android(fonts, codepoint, locales);
            if (family) return family;
        }
    }
#else
    (void)locales;
#endif
    // Older Android, or a platform face not indexed by Fontconfig. NULL
    // leaves libass's general fallback available for all other scripts.
    return find_family(fonts, codepoint, NULL, 0);
}

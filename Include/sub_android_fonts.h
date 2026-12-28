// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stddef.h>

struct _FcConfig;

void sub_font_locales(char *out, size_t size, const char *language, const char *device_locale);
const char *sub_android_font_fallback(void *locales, struct _FcConfig *config, unsigned int codepoint);

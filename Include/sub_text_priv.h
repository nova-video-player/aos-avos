/*
 * Copyright 2026 Courville Software
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef SUB_TEXT_PRIV_H
#define SUB_TEXT_PRIV_H

#include <stddef.h>

//	What the text converters (sub_text.c: WebVTT, sub_ttml.c: TTML) have in common: a growing text with override blocks.

typedef struct {
	char  *s;
	size_t n, cap;
	int    err;
} Buf;

typedef struct {
	int bold, italic, underline;
	int color;                      // 0xBBGGRR, -1 for the colour of the style of the subtitle
} Fmt;


static const Fmt FMT_PLAIN = { 0, 0, 0, -1 };

enum { TOP = 0, MIDDLE = 1, BOTTOM = 2 };
enum { LEFT = 0, CENTER = 1, RIGHT = 2 };

void st_put( Buf *b, const char *s, size_t len );
void st_puts( Buf *b, const char *s );
void st_put_char( Buf *b, const char *p, size_t len );          // a brace is put as its full width form
void st_put_fmt( Buf *b, Fmt *cur, const Fmt *want );           // the block that goes from cur to want
void st_put_place( Buf *b, int vertical, int horizontal );      // {\anN}, nothing for bottom centre
int  st_vertical_of( double percent );
int  st_parse_color( const char *s );                           // 0xBBGGRR, -1 when it is none

#endif

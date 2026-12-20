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

#include <stdlib.h>
#include <string.h>

#include "sub_text.h"

//	Text samples of a fragmented MP4: wvtt (WebVTT cues in boxes) and stpp (a TTML document per sample).

#define MAX_DEPTH 8

typedef struct {
	const uint8_t *p;
	size_t         size;
} Span;

typedef struct {
	uint32_t timescale;
	uint32_t format;                // 'wvtt' or 'stpp', 0 when unknown
} Track;

static uint32_t rd32( const uint8_t *p )
{
	return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static uint64_t rd64( const uint8_t *p )
{
	return ((uint64_t)rd32( p ) << 32) | rd32( p + 4 );
}

// The next box in the span: its type, the content, and the box's start. 0 when there is none.
static int next_box( Span *in, uint32_t *type, Span *content, const uint8_t **start )
{
	uint64_t size;
	size_t head = 8;

	if( in->size < 8 )
		return 0;
	size = rd32( in->p );
	*type = rd32( in->p + 4 );
	if( size == 1 ) {
		if( in->size < 16 )
			return 0;
		size = rd64( in->p + 8 );
		head = 16;
	} else if( size == 0 ) {
		size = in->size;
	}
	if( size < head || size > in->size )
		return 0;
	*start = in->p;
	content->p = in->p + head;
	content->size = size - head;
	in->p += size;
	in->size -= size;
	return 1;
}

#define FOURCC( a, b, c, d ) (((uint32_t)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))

int sub_is_mp4( const uint8_t *data, size_t size )
{
	uint32_t t;

	if( size < 8 )
		return 0;
	t = rd32( data + 4 );
	return t == FOURCC( 'f', 't', 'y', 'p' ) || t == FOURCC( 's', 't', 'y', 'p' ) || t == FOURCC( 'm', 'o', 'o', 'f' ) ||
		t == FOURCC( 'm', 'o', 'o', 'v' ) || t == FOURCC( 's', 'i', 'd', 'x' ) || t == FOURCC( 'e', 'm', 's', 'g' );
}

// moov: mdhd time scale, the format of the sample description
static void read_moov( Span moov, Track *tr, int depth )
{
	Span in = moov, c;
	uint32_t type;
	const uint8_t *start;

	if( depth > MAX_DEPTH )
		return;
	while( next_box( &in, &type, &c, &start ) ) {
		if( type == FOURCC( 't', 'r', 'a', 'k' ) || type == FOURCC( 'm', 'd', 'i', 'a' ) || type == FOURCC( 'm', 'i', 'n', 'f' ) ||
				type == FOURCC( 's', 't', 'b', 'l' ) ) {
			read_moov( c, tr, depth + 1 );
		} else if( type == FOURCC( 'm', 'd', 'h', 'd' ) && c.size >= 24 ) {
			tr->timescale = c.p[0] == 1 ? (c.size >= 32 ? rd32( c.p + 20 ) : 0) : rd32( c.p + 12 );
		} else if( type == FOURCC( 's', 't', 's', 'd' ) && c.size >= 16 ) {
			uint32_t f = rd32( c.p + 12 );

			if( f == FOURCC( 'w', 'v', 't', 't' ) || f == FOURCC( 's', 't', 'p', 'p' ) )
				tr->format = f;
		}
	}
}

typedef struct {
	SUB_CUE_FN fn;
	void      *ctx;
	int        count;
} Out;

static void wvtt_sample( Out *o, Span s, int64_t start, int64_t end )
{
	Span in = s, c;
	uint32_t type;
	const uint8_t *box;

	while( next_box( &in, &type, &c, &box ) ) {
		if( type == FOURCC( 'v', 't', 't', 'c' ) ) {
			Span cin = c, d;
			char *payload = NULL, *settings = NULL, *text;
			uint32_t t2;
			const uint8_t *b2;

			while( next_box( &cin, &t2, &d, &b2 ) ) {
				if( t2 == FOURCC( 'p', 'a', 'y', 'l' ) && !payload ) {
					payload = malloc( d.size + 1 );
					if( payload ) {
						memcpy( payload, d.p, d.size );
						payload[d.size] = 0;
					}
				} else if( t2 == FOURCC( 's', 't', 't', 'g' ) && !settings ) {
					settings = malloc( d.size + 1 );
					if( settings ) {
						memcpy( settings, d.p, d.size );
						settings[d.size] = 0;
					}
				}
			}
			if( payload && *payload ) {
				text = sub_vtt_cue_to_ass( payload, settings );
				if( text && *text ) {
					o->fn( o->ctx, start, end, text );
					o->count++;
				}
				free( text );
			}
			free( payload );
			free( settings );
		}
		// vtte is an empty sample: nothing to show
	}
}

static void stpp_sample( Out *o, Span s )
{
	char *doc = malloc( s.size + 1 );
	int n;

	if( !doc )
		return;
	memcpy( doc, s.p, s.size );
	doc[s.size] = 0;
	n = sub_ttml_parse( doc, o->fn, o->ctx );
	free( doc );
	if( n > 0 )
		o->count += n;
}

// One moof: its samples are found from the data offset of the trun, counted from the start of the moof
// (the usual base of a segment), or are the first bytes of the mdat after it. whole is the file.
static void read_fragment( Out *o, const Track *tr, Span moof, const uint8_t *moof_start, const uint8_t *mdat_data, Span whole )
{
	Span in = moof, c;
	uint32_t type;
	const uint8_t *box;
	const uint8_t *whole_end = whole.p + whole.size;
	const uint8_t *next_data = mdat_data;      // where the samples go on after a trun without data offset

	while( next_box( &in, &type, &c, &box ) ) {
		Span tin, d;
		uint32_t tt, default_duration = 0, default_size = 0;
		uint64_t base_time = 0;
		const uint8_t *b2;

		if( type != FOURCC( 't', 'r', 'a', 'f' ) )
			continue;
		tin = c;
		while( next_box( &tin, &tt, &d, &b2 ) ) {
			if( tt == FOURCC( 't', 'f', 'h', 'd' ) && d.size >= 8 ) {
				uint32_t flags = rd32( d.p ) & 0xFFFFFF;
				size_t off = 8;

				if( flags & 1 )
					off += 8;
				if( flags & 2 )
					off += 4;
				if( (flags & 8) && d.size >= off + 4 )
					default_duration = rd32( d.p + off );
				if( flags & 8 )
					off += 4;
				if( (flags & 0x10) && d.size >= off + 4 )
					default_size = rd32( d.p + off );
			} else if( tt == FOURCC( 't', 'f', 'd', 't' ) && d.size >= 8 ) {
				base_time = d.p[0] == 1 ? (d.size >= 12 ? rd64( d.p + 4 ) : 0) : rd32( d.p + 4 );
			} else if( tt == FOURCC( 't', 'r', 'u', 'n' ) && d.size >= 8 ) {
				uint32_t flags = rd32( d.p ) & 0xFFFFFF, count = rd32( d.p + 4 ), i;
				size_t off = 8;
				uint64_t time = base_time;
				const uint8_t *sp = next_data;

				if( flags & 1 ) {
					if( d.size < off + 4 )
						continue;
					sp = moof_start + (int32_t)rd32( d.p + off );
					off += 4;
				}
				if( flags & 4 )
					off += 4;
				for( i = 0; i < count && i < 100000; i++ ) {
					uint32_t dur = default_duration, size = default_size;

					if( flags & 0x100 ) {
						if( d.size < off + 4 )
							break;
						dur = rd32( d.p + off );
						off += 4;
					}
					if( flags & 0x200 ) {
						if( d.size < off + 4 )
							break;
						size = rd32( d.p + off );
						off += 4;
					}
					if( flags & 0x400 )
						off += 4;
					if( flags & 0x800 )
						off += 4;
					if( sp < whole.p || sp > whole_end || size > (size_t)(whole_end - sp) )
						break;
					if( size ) {
						Span s = { sp, size };
						int64_t start = (int64_t)(time * 1000 / tr->timescale);
						int64_t end = (int64_t)((time + dur) * 1000 / tr->timescale);

						if( tr->format == FOURCC( 'w', 'v', 't', 't' ) )
							wvtt_sample( o, s, start, end );
						else if( tr->format == FOURCC( 's', 't', 'p', 'p' ) )
							stpp_sample( o, s );
					}
					sp += size;
					time += dur;
				}
				next_data = sp;
			}
		}
	}
}

int sub_mp4_text_parse( const uint8_t *init, size_t init_size, const uint8_t *seg, size_t seg_size,
		SUB_CUE_FN fn, void *ctx )
{
	Track tr = { 0, 0 };
	Out o = { fn, ctx, 0 };
	Span in, c;
	uint32_t type;
	const uint8_t *start;

	if( !seg || !sub_is_mp4( seg, seg_size ) )
		return -1;
	in.p = init ? init : seg;
	in.size = init ? init_size : seg_size;
	while( next_box( &in, &type, &c, &start ) ) {
		if( type == FOURCC( 'm', 'o', 'o', 'v' ) )
			read_moov( c, &tr, 0 );
	}
	if( !tr.format || !tr.timescale )
		return -1;
	in.p = seg;
	in.size = seg_size;
	while( in.size ) {
		const uint8_t *moof_start;

		if( !next_box( &in, &type, &c, &moof_start ) )
			break;
		if( type == FOURCC( 'm', 'o', 'o', 'f' ) ) {
			// the data of the fragment is in the mdat after the moof
			Span m = in, mc, whole = { seg, seg_size };
			const uint8_t *ms, *data = NULL;
			uint32_t t2;

			while( next_box( &m, &t2, &mc, &ms ) ) {
				if( t2 == FOURCC( 'm', 'd', 'a', 't' ) ) {
					data = mc.p;
					break;
				}
			}
			if( data )
				read_fragment( &o, &tr, c, moof_start, data, whole );
		}
	}
	return o.count;
}

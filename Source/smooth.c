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


//	Microsoft Smooth Streaming manifests for the segment fetcher: H.264 or HEVC video and AAC audio in
//	fragmented MP4, not encrypted. The manifest has no initialization segment, so one is built from
//	the codec data of the quality, and the fragments get the timestamp they lack (tfdt) from the
//	manifest, so that FFmpeg's MP4 demuxer can read them.

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <libavutil/mem.h>

#define MAX_TEXT_FRAGMENTS 4000

#include "adaptive_fetch.h"
#include "xml_tree.h"
#include "stream_manifest.h"

#define MAX_MANIFEST_BYTES  (4 * 1024 * 1024)
#define MAX_SEGMENTS        100000
#define DEFAULT_TIMESCALE   10000000LL
#define DEFAULT_UPDATE_MS   4000

typedef struct {
	int       stream;               // index of the StreamIndex in the manifest
	int       level;                // and of the QualityLevel
} LevelRef;

typedef struct {
	STREAM_MANIFEST_IO io;
	char              *url;         // of the manifest
	char              *base;        // the manifest without its last element
	XmlNode           *root;
	pthread_mutex_t    mutex;
	int64_t            loaded;
	LevelRef          *refs[MANIFEST_TRACKS];
	int                nb_refs[MANIFEST_TRACKS];
	int64_t            timescale[MANIFEST_TRACKS];
	int                update_ms;
} Smooth;

static int64_t mono_ms( void )
{
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC, &ts );
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ---------------------------------------------------------------- bytes

typedef struct {
	uint8_t *data;
	size_t   size, cap;
	int      error;
} Buf;

static void put( Buf *b, const void *p, size_t n )
{
	if( b->error )
		return;
	if( b->size + n > b->cap ) {
		size_t cap = (b->size + n) * 2 + 64;
		uint8_t *d = realloc( b->data, cap );
		if( !d ) {
			b->error = 1;
			return;
		}
		b->data = d;
		b->cap = cap;
	}
	if( n )
		memcpy( b->data + b->size, p, n );
	b->size += n;
}

static void put8( Buf *b, unsigned v ) { uint8_t c = v; put( b, &c, 1 ); }
static void put16( Buf *b, unsigned v ) { put8( b, v >> 8 ); put8( b, v ); }
static void put32( Buf *b, uint32_t v ) { put16( b, v >> 16 ); put16( b, v & 0xffff ); }
static void zeros( Buf *b, size_t n ) { while( n-- ) put8( b, 0 ); }

// Starts a box, returns where its size goes
static size_t box_begin( Buf *b, const char *type )
{
	size_t at = b->size;
	put32( b, 0 );
	put( b, type, 4 );
	return at;
}

static void box_end( Buf *b, size_t at )
{
	uint32_t n = (uint32_t)(b->size - at);
	if( b->error )
		return;
	b->data[at] = n >> 24;
	b->data[at + 1] = n >> 16;
	b->data[at + 2] = n >> 8;
	b->data[at + 3] = n;
}

static void full_box( Buf *b, size_t *at, const char *type, unsigned version, unsigned flags )
{
	*at = box_begin( b, type );
	put8( b, version );
	put8( b, flags >> 16 );
	put8( b, flags >> 8 );
	put8( b, flags );
}

static int hex_value( int c )
{
	if( c >= '0' && c <= '9' )
		return c - '0';
	if( c >= 'a' && c <= 'f' )
		return c - 'a' + 10;
	if( c >= 'A' && c <= 'F' )
		return c - 'A' + 10;
	return -1;
}

static uint8_t *unhex( const char *s, size_t *size )
{
	size_t n = s ? strlen( s ) : 0, i;
	uint8_t *d;

	if( n < 2 || (n & 1) )
		return NULL;
	d = malloc( n / 2 );
	if( !d )
		return NULL;
	for( i = 0; i < n / 2; i++ ) {
		int a = hex_value( s[2 * i] ), b = hex_value( s[2 * i + 1] );
		if( a < 0 || b < 0 ) {
			free( d );
			return NULL;
		}
		d[i] = (a << 4) | b;
	}
	*size = n / 2;
	return d;
}

// ---------------------------------------------------------------- initialization segment

static int is_hevc( const char *fourcc )
{
	return fourcc && (!strcasecmp( fourcc, "HVC1" ) || !strcasecmp( fourcc, "HEV1" ));
}

// The parameter sets of Annex B data (00 00 01 or 00 00 00 01 start codes): the first of each kind
typedef struct {
	const uint8_t *vps, *sps, *pps;     // vps: HEVC only
	size_t         vps_n, sps_n, pps_n;
} NAL_SETS;

static int find_nals( const uint8_t *d, size_t n, int hevc, NAL_SETS *sets )
{
	size_t i = 0;
	memset( sets, 0, sizeof(*sets) );
	while( i + 4 <= n ) {
		size_t start, end;
		if( !(d[i] == 0 && d[i + 1] == 0 && ((d[i + 2] == 1) || (d[i + 2] == 0 && d[i + 3] == 1))) ) {
			i++;
			continue;
		}
		start = i + (d[i + 2] == 1 ? 3 : 4);
		end = start;
		while( end + 3 <= n && !(d[end] == 0 && d[end + 1] == 0 && (d[end + 2] == 1 || (end + 3 < n && d[end + 2] == 0 && d[end + 3] == 1))) )
			end++;
		if( end + 3 > n )
			end = n;
		if( start < end ) {
			int type = hevc ? (d[start] >> 1) & 0x3f : d[start] & 0x1f;
			if( type == (hevc ? 33 : 7) && !sets->sps ) {
				sets->sps = d + start;
				sets->sps_n = end - start;
			} else if( type == (hevc ? 34 : 8) && !sets->pps ) {
				sets->pps = d + start;
				sets->pps_n = end - start;
			} else if( hevc && type == 32 && !sets->vps ) {
				sets->vps = d + start;
				sets->vps_n = end - start;
			}
		}
		i = end;
	}
	return sets->sps && sets->pps && sets->sps_n >= (hevc ? 16 : 4) ? 0 : -1;
}

// What the hvcC box says, from the start of an HEVC sequence parameter set
typedef struct {
	int      profile_space, tier, profile_idc, level_idc;
	uint32_t compat;
	uint8_t  constraint[6];
	int      max_sub_layers, nested, chroma_format, bit_depth_luma, bit_depth_chroma;
} HEVC_INFO;

typedef struct {
	const uint8_t *d;
	size_t         n, pos;              // pos in bits
	int            error;
} Bits;

static uint32_t bits_get( Bits *r, int count )
{
	uint32_t v = 0;
	while( count-- > 0 ) {
		if( r->pos >= r->n * 8 ) {
			r->error = 1;
			return 0;
		}
		v = (v << 1) | ((r->d[r->pos >> 3] >> (7 - (r->pos & 7))) & 1);
		r->pos++;
	}
	return v;
}

static uint32_t bits_ue( Bits *r )
{
	int zeros = 0;
	while( !r->error && !bits_get( r, 1 ) ) {
		if( ++zeros > 31 ) {
			r->error = 1;
			return 0;
		}
	}
	return r->error ? 0 : (1u << zeros) - 1 + bits_get( r, zeros );
}

// The codecs string of RFC 6381 / ISO 14496-15 annex E: hvc1.1.6.L93.90
static void hevc_codecs( const HEVC_INFO *h, char *out, size_t size )
{
	static const char space[] = { 0, 'A', 'B', 'C' };
	uint32_t rev = 0, c = h->compat;
	int i, last = 5, n;

	for( i = 0; i < 32; i++, c >>= 1 )
		rev = (rev << 1) | (c & 1);
	n = snprintf( out, size, "hvc1.%.1s%d.%X.%c%d", h->profile_space ? &space[h->profile_space] : "", h->profile_idc, rev,
		h->tier ? 'H' : 'L', h->level_idc );
	while( last > 0 && !h->constraint[last] )
		last--;
	for( i = 0; i <= last && n > 0 && (size_t)n < size; i++ )
		n += snprintf( out + n, size - n, ".%X", h->constraint[i] );
}

static int hevc_sps_info( const uint8_t *sps, size_t n, HEVC_INFO *h )
{
	uint8_t rbsp[128];
	size_t i, m = 0, zeros = 0;
	Bits r = { rbsp, 0, 0, 0 };
	int i2, profile_present[8] = { 0 }, level_present[8] = { 0 };

	memset( h, 0, sizeof(*h) );
	// the part that counts is near the start; the emulation prevention bytes are taken out of it
	for( i = 2; i < n && m < sizeof(rbsp); i++ ) {
		if( zeros >= 2 && sps[i] == 3 ) {
			zeros = 0;
			continue;
		}
		zeros = sps[i] == 0 ? zeros + 1 : 0;
		rbsp[m++] = sps[i];
	}
	r.n = m;
	bits_get( &r, 4 );                          // vps id
	h->max_sub_layers = (int)bits_get( &r, 3 ) + 1;
	h->nested = (int)bits_get( &r, 1 );
	h->profile_space = (int)bits_get( &r, 2 );
	h->tier = (int)bits_get( &r, 1 );
	h->profile_idc = (int)bits_get( &r, 5 );
	h->compat = bits_get( &r, 32 );
	for( i2 = 0; i2 < 6; i2++ )
		h->constraint[i2] = (uint8_t)bits_get( &r, 8 );
	h->level_idc = (int)bits_get( &r, 8 );
	for( i2 = 0; i2 < h->max_sub_layers - 1; i2++ ) {
		profile_present[i2] = (int)bits_get( &r, 1 );
		level_present[i2] = (int)bits_get( &r, 1 );
	}
	if( h->max_sub_layers > 1 )
		for( i2 = h->max_sub_layers - 1; i2 < 8; i2++ )
			bits_get( &r, 2 );
	for( i2 = 0; i2 < h->max_sub_layers - 1; i2++ ) {
		if( profile_present[i2] ) {
			bits_get( &r, 32 );
			bits_get( &r, 32 );
			bits_get( &r, 24 );
		}
		if( level_present[i2] )
			bits_get( &r, 8 );
	}
	bits_ue( &r );                              // sps id
	h->chroma_format = (int)bits_ue( &r );
	if( h->chroma_format == 3 )
		bits_get( &r, 1 );
	bits_ue( &r );                              // width
	bits_ue( &r );                              // height
	if( bits_get( &r, 1 ) )                     // conformance window
		for( i2 = 0; i2 < 4; i2++ )
			bits_ue( &r );
	h->bit_depth_luma = (int)bits_ue( &r ) + 8;
	h->bit_depth_chroma = (int)bits_ue( &r ) + 8;
	if( r.error || h->chroma_format > 3 || h->bit_depth_luma > 16 || h->bit_depth_chroma > 16 )
		return -1;
	return 0;
}

static void put_descriptor( Buf *b, int tag, size_t len )
{
	put8( b, tag );
	// lengths take four bytes in the form that mp4 parsers all accept
	put8( b, 0x80 | ((len >> 21) & 0x7f) );
	put8( b, 0x80 | ((len >> 14) & 0x7f) );
	put8( b, 0x80 | ((len >> 7) & 0x7f) );
	put8( b, len & 0x7f );
}

// ftyp and moov for a quality; the media is fragmented, so no sample tables
static int build_init( int audio, int hevc, int64_t timescale, int width, int height, int channels, int rate,
		const uint8_t *cpd, size_t cpd_n, uint8_t **out, size_t *out_n )
{
	Buf b = { 0 };
	size_t ftyp, moov, mvhd, trak, tkhd, mdia, mdhd, hdlr, minf, mhd, dinf, dref, url, stbl, stsd, entry, c, esds, tab, mvex, trex;
	NAL_SETS sets = { 0 };
	HEVC_INFO hi;

	if( !audio && (find_nals( cpd, cpd_n, hevc, &sets ) < 0 || (hevc && hevc_sps_info( sets.sps, sets.sps_n, &hi ) < 0)) )
		return -1;
	if( audio && cpd_n < 2 )
		return -1;
	ftyp = box_begin( &b, "ftyp" );
	put( &b, "isom", 4 );
	put32( &b, 512 );
	put( &b, "isomiso2avc1mp41", 16 );
	box_end( &b, ftyp );

	moov = box_begin( &b, "moov" );
	full_box( &b, &mvhd, "mvhd", 0, 0 );
	put32( &b, 0 ); put32( &b, 0 );
	put32( &b, (uint32_t)timescale );
	put32( &b, 0 );
	put32( &b, 0x00010000 );
	put16( &b, 0x0100 );
	zeros( &b, 10 );
	{
		static const uint32_t matrix[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
		int i;
		for( i = 0; i < 9; i++ )
			put32( &b, matrix[i] );
	}
	zeros( &b, 24 );
	put32( &b, 2 );
	box_end( &b, mvhd );

	trak = box_begin( &b, "trak" );
	full_box( &b, &tkhd, "tkhd", 0, 3 );
	put32( &b, 0 ); put32( &b, 0 );
	put32( &b, 1 );                 // track_ID, the fragments are changed to it
	put32( &b, 0 ); put32( &b, 0 );
	zeros( &b, 8 );
	put16( &b, 0 ); put16( &b, 0 );
	put16( &b, audio ? 0x0100 : 0 );
	put16( &b, 0 );
	{
		static const uint32_t matrix[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
		int i;
		for( i = 0; i < 9; i++ )
			put32( &b, matrix[i] );
	}
	put32( &b, audio ? 0 : (uint32_t)width << 16 );
	put32( &b, audio ? 0 : (uint32_t)height << 16 );
	box_end( &b, tkhd );

	mdia = box_begin( &b, "mdia" );
	full_box( &b, &mdhd, "mdhd", 0, 0 );
	put32( &b, 0 ); put32( &b, 0 );
	put32( &b, (uint32_t)timescale );
	put32( &b, 0 );
	put16( &b, 0x55c4 );            // language: und
	put16( &b, 0 );
	box_end( &b, mdhd );
	full_box( &b, &hdlr, "hdlr", 0, 0 );
	put32( &b, 0 );
	put( &b, audio ? "soun" : "vide", 4 );
	zeros( &b, 12 );
	put( &b, audio ? "SoundHandler" : "VideoHandler", audio ? 13 : 13 );
	box_end( &b, hdlr );

	minf = box_begin( &b, "minf" );
	if( audio ) {
		full_box( &b, &mhd, "smhd", 0, 0 );
		put32( &b, 0 );
	} else {
		full_box( &b, &mhd, "vmhd", 0, 1 );
		put32( &b, 0 ); put32( &b, 0 );
	}
	box_end( &b, mhd );
	dinf = box_begin( &b, "dinf" );
	full_box( &b, &dref, "dref", 0, 0 );
	put32( &b, 1 );
	full_box( &b, &url, "url ", 0, 1 );
	box_end( &b, url );
	box_end( &b, dref );
	box_end( &b, dinf );

	stbl = box_begin( &b, "stbl" );
	full_box( &b, &stsd, "stsd", 0, 0 );
	put32( &b, 1 );
	if( audio ) {
		entry = box_begin( &b, "mp4a" );
		zeros( &b, 6 );
		put16( &b, 1 );
		zeros( &b, 8 );
		put16( &b, channels > 0 ? channels : 2 );
		put16( &b, 16 );
		put16( &b, 0 ); put16( &b, 0 );
		put32( &b, rate > 0 && rate < 65536 ? (uint32_t)rate << 16 : 0 );
		full_box( &b, &esds, "esds", 0, 0 );
		put_descriptor( &b, 3, 3 + (5 + 13 + 5 + cpd_n) + 6 );
		put16( &b, 0 );
		put8( &b, 0 );
		put_descriptor( &b, 4, 13 + 5 + cpd_n );
		put8( &b, 0x40 );
		put8( &b, 0x15 );
		zeros( &b, 3 );
		put32( &b, 0 ); put32( &b, 0 );
		put_descriptor( &b, 5, cpd_n );
		put( &b, cpd, cpd_n );
		put_descriptor( &b, 6, 1 );
		put8( &b, 2 );
		box_end( &b, esds );
		box_end( &b, entry );
	} else {
		entry = box_begin( &b, hevc ? "hvc1" : "avc1" );
		zeros( &b, 6 );
		put16( &b, 1 );
		zeros( &b, 16 );
		put16( &b, width ); put16( &b, height );
		put32( &b, 0x00480000 ); put32( &b, 0x00480000 );
		put32( &b, 0 );
		put16( &b, 1 );
		zeros( &b, 32 );
		put16( &b, 0x18 );
		put16( &b, 0xffff );
		if( hevc ) {
			int arrays = 1 + 1 + (sets.vps ? 1 : 0), k;
			const uint8_t *set[3] = { sets.vps, sets.sps, sets.pps };
			size_t set_n[3] = { sets.vps_n, sets.sps_n, sets.pps_n };
			static const int set_type[3] = { 32, 33, 34 };

			c = box_begin( &b, "hvcC" );
			put8( &b, 1 );
			put8( &b, (hi.profile_space << 6) | (hi.tier << 5) | hi.profile_idc );
			put32( &b, hi.compat );
			put( &b, hi.constraint, 6 );
			put8( &b, hi.level_idc );
			put16( &b, 0xf000 );        // no minimum spatial segmentation
			put8( &b, 0xfc );           // parallelism not known
			put8( &b, 0xfc | hi.chroma_format );
			put8( &b, 0xf8 | (hi.bit_depth_luma - 8) );
			put8( &b, 0xf8 | (hi.bit_depth_chroma - 8) );
			put16( &b, 0 );             // frame rate not known
			put8( &b, (hi.max_sub_layers << 3) | (hi.nested << 2) | 3 );    // NAL units have 4 bytes of length
			put8( &b, arrays );
			for( k = 0; k < 3; k++ ) {
				if( !set[k] )
					continue;
				put8( &b, 0x80 | set_type[k] );
				put16( &b, 1 );
				put16( &b, set_n[k] );
				put( &b, set[k], set_n[k] );
			}
			box_end( &b, c );
		} else {
			c = box_begin( &b, "avcC" );
			put8( &b, 1 );
			put8( &b, sets.sps[1] ); put8( &b, sets.sps[2] ); put8( &b, sets.sps[3] );
			put8( &b, 0xff );           // NAL units have 4 bytes of length
			put8( &b, 0xe1 );
			put16( &b, sets.sps_n );
			put( &b, sets.sps, sets.sps_n );
			put8( &b, 1 );
			put16( &b, sets.pps_n );
			put( &b, sets.pps, sets.pps_n );
			box_end( &b, c );
		}
		box_end( &b, entry );
	}
	box_end( &b, stsd );
	{
		const char *empty[] = { "stts", "stsc", "stco" };
		int i;
		for( i = 0; i < 3; i++ ) {
			full_box( &b, &tab, empty[i], 0, 0 );
			put32( &b, 0 );
			box_end( &b, tab );
		}
		full_box( &b, &tab, "stsz", 0, 0 );
		put32( &b, 0 ); put32( &b, 0 );
		box_end( &b, tab );
	}
	box_end( &b, stbl );
	box_end( &b, minf );
	box_end( &b, mdia );
	box_end( &b, trak );

	mvex = box_begin( &b, "mvex" );
	full_box( &b, &trex, "trex", 0, 0 );
	put32( &b, 1 ); put32( &b, 1 ); put32( &b, 0 ); put32( &b, 0 ); put32( &b, 0 );
	box_end( &b, trex );
	box_end( &b, mvex );
	box_end( &b, moov );
	if( b.error ) {
		free( b.data );
		return -1;
	}
	*out = b.data;
	*out_n = b.size;
	return 0;
}

// ---------------------------------------------------------------- fragments

static uint32_t rd32( const uint8_t *p ) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static uint64_t rd64( const uint8_t *p ) { return ((uint64_t)rd32( p ) << 32) | rd32( p + 4 ); }
static void wr32( uint8_t *p, uint32_t v ) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static const uint8_t TFXD_UUID[16] = { 0x6d, 0x1d, 0x9b, 0x05, 0x42, 0xd5, 0x44, 0xe6, 0x80, 0xe2, 0x14, 0x1d, 0xaf, 0xf7, 0x57, 0xb2 };

// Gives the fragment what the MP4 demuxer wants: the first track, and a tfdt box with the time
// the fragment starts at. fallback_time is used when the fragment does not tell.
static int fix_fragment( uint8_t **data, size_t *size, uint64_t fallback_time )
{
	uint8_t *d = *data, *out;
	size_t n = *size, moof = (size_t)-1, moof_n = 0, off = 0;
	size_t traf = 0, traf_n = 0, tfhd = 0, tfhd_n = 0, p;
	uint64_t t = fallback_time;
	int have_tfdt = 0, have_trun = 0;

	while( off + 8 <= n ) {
		uint32_t sz = rd32( d + off );
		if( sz < 8 || off + sz > n )
			return -1;
		if( !memcmp( d + off + 4, "moof", 4 ) ) {
			moof = off;
			moof_n = sz;
			break;
		}
		off += sz;
	}
	if( moof == (size_t)-1 )
		return -1;
	// children of the moof: the traf
	for( p = moof + 8; p + 8 <= moof + moof_n; ) {
		uint32_t sz = rd32( d + p );
		if( sz < 8 || p + sz > moof + moof_n )
			return -1;
		if( !memcmp( d + p + 4, "traf", 4 ) && !traf ) {
			traf = p;
			traf_n = sz;
		}
		p += sz;
	}
	if( !traf )
		return -1;
	for( p = traf + 8; p + 8 <= traf + traf_n; ) {
		uint32_t sz = rd32( d + p );
		const uint8_t *type = d + p + 4;
		if( sz < 8 || p + sz > traf + traf_n )
			return -1;
		if( !memcmp( type, "tfhd", 4 ) ) {
			tfhd = p;
			tfhd_n = sz;
		} else if( !memcmp( type, "tfdt", 4 ) )
			have_tfdt = 1;
		else if( !memcmp( type, "trun", 4 ) )
			have_trun = 1;
		else if( !memcmp( type, "uuid", 4 ) && sz >= 44 && !memcmp( d + p + 8, TFXD_UUID, 16 ) ) {
			// version 0: 32 bit time and duration, version 1: 64 bit
			t = d[p + 24] == 1 ? rd64( d + p + 28 ) : rd32( d + p + 28 );
		}
		p += sz;
	}
	if( !tfhd || tfhd_n < 16 || !have_trun )
		return -1;
	if( d[tfhd + 11] & 0x01 )
		return -1;                  // an absolute base offset would need to be moved
	wr32( d + tfhd + 12, 1 );       // track_ID
	if( have_tfdt )
		return 0;

	// insert a tfdt (version 1, 20 bytes) after the tfhd
	out = av_malloc( n + 20 );
	if( !out )
		return -1;
	{
		size_t at = tfhd + tfhd_n;
		const uint8_t *trun;
		size_t q;
		memcpy( out, d, at );
		wr32( out + at, 20 );
		memcpy( out + at + 4, "tfdt", 4 );
		wr32( out + at + 8, 0x01000000 );
		wr32( out + at + 12, (uint32_t)(t >> 32) );
		wr32( out + at + 16, (uint32_t)t );
		memcpy( out + at + 20, d + at, n - at );
		wr32( out + moof, (uint32_t)(moof_n + 20) );
		wr32( out + traf, (uint32_t)(traf_n + 20) );
		// the sample data starts later, by the bytes added in front of it
		for( q = traf + 8; q + 8 <= traf + traf_n + 20; ) {
			uint32_t sz = rd32( out + q );
			if( !memcmp( out + q + 4, "trun", 4 ) ) {
				trun = out + q;
				if( trun[11] & 0x01 )
					wr32( out + q + 16, rd32( trun + 16 ) + 20 );
			}
			if( sz < 8 )
				break;
			q += sz;
		}
	}
	*data = out;                    // the caller frees the old buffer
	*size = n + 20;
	return 0;
}

// ---------------------------------------------------------------- manifest

static int64_t attr_int( const XmlNode *n, const char *name, int64_t def )
{
	const char *v = xml_attr( n, name );
	return v ? strtoll( v, NULL, 10 ) : def;
}

static const XmlNode *level_node( Smooth *s, int track, int variant )
{
	const XmlNode *si = xml_child_at( s->root, "StreamIndex", s->refs[track][variant].stream );
	return xml_child_at( si, "QualityLevel", s->refs[track][variant].level );
}

static char *url_for( Smooth *s, const XmlNode *si, int64_t bitrate, int64_t t )
{
	const char *tpl = xml_attr( si, "Url" );
	size_t cap, len = 0;
	char *out, *abs;
	const char *p;

	if( !tpl )
		return NULL;
	cap = strlen( tpl ) + 64;
	out = malloc( cap );
	if( !out )
		return NULL;
	for( p = tpl; *p; ) {
		char piece[32];
		const char *add = piece;
		if( !strncasecmp( p, "{bitrate}", 9 ) ) {
			snprintf( piece, sizeof(piece), "%lld", (long long)bitrate );
			p += 9;
		} else if( !strncasecmp( p, "{start time}", 12 ) ) {
			snprintf( piece, sizeof(piece), "%lld", (long long)t );
			p += 12;
		} else if( !strncasecmp( p, "{start_time}", 12 ) ) {
			snprintf( piece, sizeof(piece), "%lld", (long long)t );
			p += 12;
		} else if( !strncasecmp( p, "{CustomAttributes}", 18 ) ) {
			piece[0] = 0;
			p += 18;
		} else {
			piece[0] = *p++;
			piece[1] = 0;
		}
		if( len + strlen( add ) + 1 > cap ) {
			char *b;
			cap = (len + strlen( add ) + 1) * 2;
			b = realloc( out, cap );
			if( !b ) {
				free( out );
				return NULL;
			}
			out = b;
		}
		memcpy( out + len, add, strlen( add ) );
		len += strlen( add );
	}
	out[len] = 0;
	abs = hls_resolve_url( s->base, out );
	free( out );
	return abs;
}

static HLS_MEDIA *generate( Smooth *s, int track, int variant )
{
	const XmlNode *si = xml_child_at( s->root, "StreamIndex", s->refs[track][variant].stream );
	const XmlNode *ql = level_node( s, track, variant );
	int64_t timescale = s->timescale[track], t = 0, bitrate, total_end = 0, number = 0;
	HLS_MEDIA *m = calloc( 1, sizeof(*m) );
	int cap = 0, i, live = 0;
	uint8_t *cpd, *init = NULL;
	size_t cpd_n = 0, init_n = 0;
	const char *is_live = xml_attr( s->root, "IsLive" );

	if( !m )
		return NULL;
	live = is_live && !strcasecmp( is_live, "true" );
	bitrate = attr_int( ql, "Bitrate", 0 );
	cpd = unhex( xml_attr( ql, "CodecPrivateData" ), &cpd_n );
	if( !cpd )
		goto fail;
	if( build_init( track == MANIFEST_AUDIO, is_hevc( xml_attr( ql, "FourCC" ) ), timescale, (int)attr_int( ql, "MaxWidth", 0 ), (int)attr_int( ql, "MaxHeight", 0 ),
			(int)attr_int( ql, "Channels", 2 ), (int)attr_int( ql, "SamplingRate", 0 ), cpd, cpd_n, &init, &init_n ) < 0 )
		goto fail;
	free( cpd );
	cpd = NULL;
	m->maps = calloc( 1, sizeof(*m->maps) );
	if( !m->maps ) {
		free( init );
		goto fail;
	}
	m->nb_maps = 1;
	m->maps[0].url = strdup( "smooth:init" );
	m->maps[0].offset = -1;
	m->maps[0].length = -1;
	m->maps[0].data = av_malloc( init_n );
	if( !m->maps[0].data ) {
		free( init );
		goto fail;
	}
	memcpy( m->maps[0].data, init, init_n );
	m->maps[0].size = init_n;
	free( init );
	for( i = 0; i < si->nb_children; i++ ) {
		const XmlNode *c = si->children[i];
		int64_t d, r, k;
		HLS_SEGMENT *seg;
		if( strcmp( c->name, "c" ) )
			continue;
		if( xml_attr( c, "t" ) )
			t = attr_int( c, "t", 0 );
		d = attr_int( c, "d", 0 );
		r = attr_int( c, "r", 1 );
		if( xml_attr( c, "n" ) )
			number = attr_int( c, "n", number );
		if( d <= 0 && i + 1 < si->nb_children && xml_attr( si->children[i + 1], "t" ) )
			d = attr_int( si->children[i + 1], "t", 0 ) - t;
		if( d <= 0 || r < 1 )
			goto fail;
		for( k = 0; k < r; k++ ) {
			if( m->nb_segments >= MAX_SEGMENTS )
				goto fail;
			if( m->nb_segments == cap ) {
				HLS_SEGMENT *n = realloc( m->segments, (cap = cap ? cap * 2 : 128) * sizeof(*n) );
				if( !n )
					goto fail;
				m->segments = n;
			}
			seg = &m->segments[m->nb_segments++];
			memset( seg, 0, sizeof(*seg) );
			seg->file.url = url_for( s, si, bitrate, t );
			if( !seg->file.url )
				goto fail;
			seg->file.offset = -1;
			seg->file.length = -1;
			seg->seq = live ? t : number;
			seg->time_ms = (int64_t)((double)t * 1000.0 / timescale + 0.5);
			seg->duration_ms = (int)((double)d * 1000.0 / timescale + 0.5);
			seg->map = 0;
			if( seg->duration_ms > m->target_ms )
				m->target_ms = seg->duration_ms;
			if( seg->time_ms + seg->duration_ms > total_end )
				total_end = seg->time_ms + seg->duration_ms;
			t += d;
			number++;
		}
	}
	if( !m->nb_segments )
		goto fail;
	m->first_seq = m->segments[0].seq;
	m->ended = !live;
	m->total_ms = total_end - m->segments[0].time_ms;
	return m;
fail:
	free( cpd );
	hls_media_free( m );
	return NULL;
}

static HLS_MEDIA *smooth_load( STREAM_MANIFEST *sm, int track, int variant, int force )
{
	Smooth *s = sm->priv;
	HLS_MEDIA *media;

	pthread_mutex_lock( &s->mutex );
	if( sm->live && mono_ms() - s->loaded >= (force ? 1000 : s->update_ms) ) {
		size_t size;
		uint8_t *text = hls_http_get( s->io.http, s->io.interrupt, s->io.opaque, s->url, -1, -1, MAX_MANIFEST_BYTES, &size, NULL );
		if( text ) {
			XmlNode *root = xml_parse( (char *)text );
			if( root && !strcmp( root->name, "SmoothStreamingMedia" ) ) {
				xml_free( s->root );
				s->root = root;
				s->loaded = mono_ms();
			} else
				xml_free( root );
			av_free( text );
		}
	}
	media = variant >= 0 && variant < s->nb_refs[track] ? generate( s, track, variant ) : NULL;
	pthread_mutex_unlock( &s->mutex );
	return media;
}

static int smooth_filter( STREAM_MANIFEST *sm, int track, int variant, const HLS_SEGMENT *segment, uint8_t **data, size_t *size )
{
	Smooth *s = sm->priv;
	uint64_t t = (uint64_t)((double)segment->time_ms * (double)s->timescale[track] / 1000.0 + 0.5);
	(void)variant;
	return fix_fragment( data, size, t );
}

static void smooth_destroy( STREAM_MANIFEST *sm )
{
	Smooth *s = sm->priv;
	int i;

	if( !s )
		return;
	for( i = 0; i < MANIFEST_TRACKS; i++ )
		free( s->refs[i] );
	xml_free( s->root );
	free( s->url );
	free( s->base );
	pthread_mutex_destroy( &s->mutex );
	free( s );
}

static int codec_ok( const char *fourcc, int audio )
{
	if( !fourcc )
		return 0;
	if( audio )
		return !strcasecmp( fourcc, "AACL" ) || !strcasecmp( fourcc, "AACH" ) || !strcasecmp( fourcc, "mp4a" );
	return is_hevc( fourcc ) || !strcasecmp( fourcc, "H264" ) || !strcasecmp( fourcc, "AVC1" ) || !strcasecmp( fourcc, "X264" ) || !strcasecmp( fourcc, "DAVC" );
}

// The text streams of a static presentation that are TTML (the player shows them as subtitles): the
// fragments are read by the subtitle writer, which makes the cues from the TTML documents in them
static void smooth_text_sources( Smooth *s, STREAM_MANIFEST *sm, int64_t root_scale )
{
	int nb = xml_count( s->root, "StreamIndex" ), i;

	if( sm->live )
		return;
	for( i = 0; i < nb && sm->nb_subs < 16; i++ ) {
		const XmlNode *si = xml_child_at( s->root, "StreamIndex", i ), *ql;
		const char *type = xml_attr( si, "Type" ), *fourcc, *lang;
		int64_t timescale = attr_int( si, "TimeScale", root_scale ), t = 0, bitrate;
		SUB_SOURCE sub;
		char **segments = NULL;
		int n = 0, cap = 0, k, ok = 1;

		if( !type || strcasecmp( type, "text" ) || timescale <= 0 || timescale > UINT32_MAX )
			continue;
		ql = xml_child( si, "QualityLevel" );
		fourcc = ql ? xml_attr( ql, "FourCC" ) : NULL;
		if( !fourcc || (strcasecmp( fourcc, "TTML" ) && strcasecmp( fourcc, "DFXP" )) )
			continue;
		bitrate = attr_int( ql, "Bitrate", 0 );
		for( k = 0; ok && k < si->nb_children; k++ ) {
			const XmlNode *c = si->children[k];
			int64_t d, r, j;

			if( strcmp( c->name, "c" ) )
				continue;
			if( xml_attr( c, "t" ) )
				t = attr_int( c, "t", 0 );
			d = attr_int( c, "d", 0 );
			r = attr_int( c, "r", 1 );
			if( d <= 0 && k + 1 < si->nb_children && xml_attr( si->children[k + 1], "t" ) )
				d = attr_int( si->children[k + 1], "t", 0 ) - t;
			if( d <= 0 || r < 1 ) {
				ok = 0;
				break;
			}
			for( j = 0; j < r; j++ ) {
				if( n >= MAX_TEXT_FRAGMENTS ) {
					ok = 0;
					break;
				}
				if( n == cap ) {
					char **b = realloc( segments, (cap = cap ? cap * 2 : 64) * sizeof(*b) );
					if( !b ) {
						ok = 0;
						break;
					}
					segments = b;
				}
				segments[n] = url_for( s, si, bitrate, t );
				if( !segments[n] ) {
					ok = 0;
					break;
				}
				n++;
				t += d;
			}
		}
		if( !ok || !n ) {
			for( k = 0; k < n; k++ )
				free( segments[k] );
			free( segments );
			continue;
		}
		memset( &sub, 0, sizeof(sub) );
		sub.segments = segments;
		sub.nb_segments = n;
		sub.url = strdup( segments[0] );
		lang = xml_attr( si, "Language" );
		if( lang && strcasecmp( lang, "und" ) )
			sub.language = strdup( lang );
		if( xml_attr( si, "Name" ) )
			sub.title = strdup( xml_attr( si, "Name" ) );
		sub.timescale = (uint32_t)timescale;
		if( !sub.url ) {
			for( k = 0; k < n; k++ )
				free( segments[k] );
			free( segments );
			free( sub.language );
			free( sub.title );
			continue;
		}
		{
			SUB_SOURCE *list = realloc( sm->subs, (sm->nb_subs + 1) * sizeof(*list) );

			if( !list ) {
				for( k = 0; k < n; k++ )
					free( segments[k] );
				free( segments );
				free( sub.url );
				free( sub.language );
				free( sub.title );
				continue;
			}
			sm->subs = list;
			sm->subs[sm->nb_subs++] = sub;
		}
	}
}

STREAM_MANIFEST *smooth_open( const char *url, const STREAM_MANIFEST_IO *io, const char **why_not )
{
	STREAM_MANIFEST *sm = calloc( 1, sizeof(*sm) );
	Smooth *s = calloc( 1, sizeof(*s) );
	uint8_t *text;
	size_t size, n;
	const char *why = "error", *live;
	int i, t, nb;
	int64_t root_scale;
	char *slash;

	if( !sm || !s ) {
		free( sm );
		free( s );
		return NULL;
	}
	sm->priv = s;
	sm->load = smooth_load;
	sm->filter = smooth_filter;
	sm->destroy = smooth_destroy;
	s->io = *io;
	pthread_mutex_init( &s->mutex, NULL );
	s->update_ms = DEFAULT_UPDATE_MS;
	text = hls_http_get( io->http, io->interrupt, io->opaque, url, -1, -1, MAX_MANIFEST_BYTES, &size, &s->url );
	if( !text )
		goto fail;
	if( !s->url )
		s->url = strdup( url );
	s->root = xml_parse( (char *)text );
	av_free( text );
	if( !s->root || strcmp( s->root->name, "SmoothStreamingMedia" ) )
		goto fail;
	if( xml_child( s->root, "Protection" ) ) {
		why = "encrypted";
		goto fail;
	}
	// the fragments are found next to the manifest: its last path element is dropped
	s->base = strdup( s->url );
	n = strcspn( s->base, "?#" );
	s->base[n] = 0;
	slash = strrchr( s->base, '/' );
	if( !slash ) {
		why = "address";
		goto fail;
	}
	slash[1] = 0;
	live = xml_attr( s->root, "IsLive" );
	sm->live = live && !strcasecmp( live, "true" );
	root_scale = attr_int( s->root, "TimeScale", DEFAULT_TIMESCALE );
	nb = xml_count( s->root, "StreamIndex" );
	for( t = 0; t < MANIFEST_TRACKS; t++ ) {
		const char *type = t == MANIFEST_AUDIO ? "audio" : "video";
		int best = -1;
		HLS_MASTER *m;
		for( i = 0; i < nb; i++ ) {
			const XmlNode *si = xml_child_at( s->root, "StreamIndex", i );
			const XmlNode *q = xml_child( si, "QualityLevel" );
			if( !xml_attr( si, "Type" ) || strcasecmp( xml_attr( si, "Type" ), type ) )
				continue;
			if( q && codec_ok( xml_attr( q, "FourCC" ), t == MANIFEST_AUDIO ) ) {
				best = i;
				break;
			}
		}
		if( best < 0 )
			continue;
		{
			const XmlNode *si = xml_child_at( s->root, "StreamIndex", best );
			int levels = xml_count( si, "QualityLevel"), k;
			s->timescale[t] = attr_int( si, "TimeScale", root_scale );
			if( s->timescale[t] <= 0 )
				goto fail;
			m = calloc( 1, sizeof(*m) );
			s->refs[t] = calloc( levels ? levels : 1, sizeof(LevelRef) );
			if( !m || !s->refs[t] ) {
				free( m );
				goto fail;
			}
			m->variants = calloc( levels, sizeof(*m->variants) );
			if( !m->variants ) {
				free( m );
				goto fail;
			}
			for( k = 0; k < levels; k++ ) {
				const XmlNode *q = xml_child_at( si, "QualityLevel", k );
				HLS_VARIANT *v = &m->variants[m->nb_variants];
				char name[64], codecs[64];
				size_t cn = 0;
				uint8_t *cpd;
				if( !codec_ok( xml_attr( q, "FourCC" ), t == MANIFEST_AUDIO ) || !attr_int( q, "Bitrate", 0 ) )
					continue;
				snprintf( name, sizeof(name), "ism:%d:%d", t, k );
				v->url = strdup( name );
				v->bandwidth = attr_int( q, "Bitrate", 0 );
				v->width = (int)attr_int( q, "MaxWidth", 0 );
				v->height = (int)attr_int( q, "MaxHeight", 0 );
				cpd = unhex( xml_attr( q, "CodecPrivateData" ), &cn );
				if( t == MANIFEST_AUDIO )
					snprintf( codecs, sizeof(codecs), "mp4a.40.2" );
				else {
					NAL_SETS sets;
					HEVC_INFO hi;
					int hevc = is_hevc( xml_attr( q, "FourCC" ) );
					const char *nal_length = xml_attr( q, "NALUnitLengthField" );
					if( !cpd || find_nals( cpd, cn, hevc, &sets ) < 0 || (hevc && hevc_sps_info( sets.sps, sets.sps_n, &hi ) < 0)
							|| (nal_length && atoi( nal_length ) != 4) ) {
						free( cpd );
						free( v->url );
						memset( v, 0, sizeof(*v) );
						continue;
					}
					if( hevc )
						hevc_codecs( &hi, codecs, sizeof(codecs) );
					else
						snprintf( codecs, sizeof(codecs), "avc1.%02x%02x%02x", sets.sps[1], sets.sps[2], sets.sps[3] );
				}
				free( cpd );
				v->codecs = strdup( codecs );
				s->refs[t][m->nb_variants].stream = best;
				s->refs[t][m->nb_variants].level = k;
				m->nb_variants++;
			}
			s->nb_refs[t] = m->nb_variants;
			if( !m->nb_variants ) {
				hls_master_free( m );
				why = "no usable quality";
				goto fail;
			}
			sm->tracks[t] = m;
		}
	}
	if( !sm->tracks[MANIFEST_VIDEO] && !sm->tracks[MANIFEST_AUDIO] ) {
		why = "no H.264, HEVC or AAC stream";
		goto fail;
	}
	s->loaded = mono_ms();
	for( t = 0; t < MANIFEST_TRACKS; t++ ) {
		if( sm->tracks[t] ) {
			HLS_MEDIA *probe = smooth_load( sm, t, 0, 0 );
			if( !probe ) {
				why = "unsupported stream";
				goto fail;
			}
			hls_media_free( probe );
		}
	}
	smooth_text_sources( s, sm, root_scale );
	return sm;
fail:
	if( why_not )
		*why_not = why;
	stream_manifest_free( sm );
	return NULL;
}

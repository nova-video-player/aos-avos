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

// See adaptive_fetch.h. Three parts: the downloader thread (playlists, segments, quality choice),
// the byte source that feeds a demuxer with the segments of one quality, and the reader that
// moves from one demuxer to the next at a segment boundary.

#include "athread.h"
#include "adaptive_fetch.h"
#include "hls_params.h"
#include "http_credentials.h"
#include "hls_playlist.h"

#include <libavcodec/avcodec.h>
#include <libavutil/avstring.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

// flags read by the network code without the mutex
#define FLAG_GET(x)     __atomic_load_n( &(x), __ATOMIC_RELAXED )
#define FLAG_SET(x, v)  __atomic_store_n( &(x), (v), __ATOMIC_RELAXED )

#define DEFAULT_AHEAD_MS    20000
#define MAX_QUEUE_BYTES     (48 << 20)
#define MAX_PLAYLIST_BYTES  (8 << 20)
#define MAX_SEGMENT_BYTES   (256 << 20)
#define CHUNK               16384
#define LIVE_EDGE_SEGMENTS  3
#define FETCH_RETRIES       3

// quality decisions
#define BANDWIDTH_FRACTION  0.75    // of the measured speed a quality may need
#define UP_BUFFER_MS        8000    // media held before going up
#define DOWN_BUFFER_MS      25000   // above this a lower speed is put up with
#define MIN_UP_GAP_MS       5000
#define UP_WAIT_MS          10000   // after going down, doubled while it keeps failing
#define UP_WAIT_MAX_MS      300000
#define FAIL_SOON_MS        40000
#define STARTUP_SEGMENT_FRACTION 0.75   // of a segment may be waited for with nothing buffered
#define ABANDON_MIN_MS      400     // measure at least this long before giving up a download
#define ABANDON_MIN_BYTES   (32 * 1024)
#define ABANDON_MIN_BYTES_LL (8 * 1024)
#define MAX_ABANDONS        2
#define LL_MAX_LAG_SEGMENTS 2       // low latency: further behind the live edge than this many segments and more is skipped
#define LL_MIN_UP_BUFFER_MS 1500
#define LL_BEHIND_FRACTION  0.3     // progressive: this much of a segment less than the producer made means the link is the limit
#define PROBE_AFTER_SEGMENTS 4
#define EARLY_RETRIES       25
#define EARLY_RETRY_MS      200
#define PROBE_BACKOFF_MS    15000

typedef struct Entry {
	struct Entry *next;
	int       rung;
	int64_t   seq;
	int       part;             // low latency: index of the part in its segment, -1 for a whole segment
	int64_t   start_ms;
	int       duration_ms;
	uint8_t  *data;
	size_t    size;
	uint8_t  *init;             // initialization section, a copy
	size_t    init_size;
} Entry;

typedef struct {
	HLS_VARIANT  *variant;
	int64_t       bandwidth;    // what the quality needs
	int           height;
	int           unusable;
	HLS_MEDIA    *media;        // latest playlist, NULL until loaded
	int64_t       media_time;   // when it was loaded
	char         *init_url;     // initialization section cached below
	int64_t       init_offset, init_length;
	uint8_t      *init;
	size_t        init_size;
} Rung;

typedef struct {
	double value, weight, half_life;
} Ewma;

typedef struct Feed Feed;

struct ADAPTIVE_FETCH {
	ADAPTIVE_FETCH_PARAMS params;
	AVDictionary    *http;
	HLS_MASTER      *master;
	int              own_master;
	ADAPTIVE_FETCH_SOURCE source;        // when the qualities come from a manifest and not a playlist
	int              has_source;
	int              min_rungs;
	int              audio;
	int64_t          first_ms;      // timeline position of the first segment played
	Rung            *rungs;
	int              nb_rungs;
	int              live;
	int64_t          total_ms;

	pthread_t        thread;
	int              thread_started;
	pthread_mutex_t  mutex;
	pthread_cond_t   cond;
	int              stop;
	int              cancel;        // abort the download in progress
	int              generation;    // changes with every seek
	int              error;         // AVERROR code once downloading failed for good
	int              eos;           // nothing more to download

	// queue of complete segments
	Entry           *head, *tail;
	int64_t          queued_ms;
	size_t           queued_bytes;

	// where the downloader is
	int64_t          next_ms;       // VOD: start of the next segment
	int64_t          next_seq;      // live: sequence number of the next segment
	int              next_part;     // low latency: the part of it, 0 for its start
	int              ll;            // the live stream has parts: they are downloaded one by one
	int              ll_refresh;
	int              ll_hint;       // the parts the playlist hints at are asked for before they are listed
	int              ll_skip;       // delta playlists (EXT-X-SKIP) are asked for
	int              ll_lag_check;  // low latency: the position may be moved to the live edge
	int              ll_block;      // the server holds playlist requests until what they ask for exists
	int              up_buffer_ms;
	int              clean_segments;    // progressive: segments in a row that the link kept up with
	int64_t          probe_block_until;
	int              probe_backoff_ms;
	int              positioned;    // live: next_seq is set
	int64_t          first_seq_live;// live: media sequence number of the first segment, -1 when not live
	int              first_duration_ms;
	int              rung;          // quality of the segments being downloaded
	int              ref_rung;      // quality whose playlist is always loaded, for positions

	// quality decisions, downloader thread only
	Ewma             fast, slow;
	int64_t          last_switch;
	int64_t          up_wait;
	int              switches;

	// reader thread
	AVFormatContext *main;
	Feed            *main_feed;
	AVFormatContext *ctx;
	Feed            *feed;
	int             *map;           // stream index of ctx -> stream index of main, -1 dropped
	int              nb_map;
	int              opened_first;
	int              params_sent;

	// after a seek the stream starts at the key frame before the target
	int64_t          seek_us;       // AV_NOPTS_VALUE when not seeking
	AVPacket       **held;
	int              nb_held, cap_held, start_idx;
	int64_t          start_us;
	AVPacket       **out;
	int              nb_out, out_pos;
};

struct Feed {
	ADAPTIVE_FETCH *f;
	int        rung;
	Entry     *cur;
	size_t     pos;               // in cur->init when in_init, else in cur->data
	int        in_init;
	int        started;           // first entry taken
	int        boundary;          // ended because the next entry is another quality
	int64_t    first_start_ms;
	int64_t    first_seq;
	int        first_part;
	AVIOContext *io;
};

static void logf_( int level, const char *fmt, ... ) av_printf_format(2, 3);
static void logf_( int level, const char *fmt, ... )
{
	va_list ap;
	va_start( ap, fmt );
	av_vlog( NULL, level, fmt, ap );
	va_end( ap );
}

static int64_t now_ms( void )
{
	return av_gettime_relative() / 1000;
}

// ---------------------------------------------------------------- download

static int interrupt_download( void *opaque )
{
	ADAPTIVE_FETCH *f = opaque;
	return FLAG_GET( f->stop ) || FLAG_GET( f->cancel );
}

// Opens one file. The range is applied with the options of the http protocol.
// Authorization and cookies go only to the origin of the stream, and then without redirects. When that
// fails the file is asked for once more without them, a redirect to a CDN is no reason to send them there.
static int open_url( const AVDictionary *http, AVIOInterruptCB *cb, const char *url, int64_t offset, int64_t length,
		AVIOContext **pb )
{
	AVDictionary *plain = NULL, *with = NULL;
	int ret = AVERROR(EINVAL), credentials;

	credentials = http_request_options( http, url, &plain, &with );
	if( credentials ) {
		if( offset >= 0 ) {
			av_dict_set_int( &with, "offset", offset, 0 );
			if( length > 0 )
				av_dict_set_int( &with, "end_offset", offset + length, 0 );
		}
		ret = avio_open2( pb, url, AVIO_FLAG_READ, cb, &with );
	}
	av_dict_free( &with );
	if( credentials && ( ret >= 0 || ( cb && cb->callback && cb->callback( cb->opaque ) ) ) ) {
		av_dict_free( &plain );
		return ret;
	}
	if( offset >= 0 ) {
		av_dict_set_int( &plain, "offset", offset, 0 );
		if( length > 0 )
			av_dict_set_int( &plain, "end_offset", offset + length, 0 );
	}
	ret = avio_open2( pb, url, AVIO_FLAG_READ, cb, &plain );
	av_dict_free( &plain );
	return ret;
}

static int open_file( ADAPTIVE_FETCH *f, const char *url, int64_t offset, int64_t length, AVIOContext **pb )
{
	AVIOInterruptCB cb = { interrupt_download, f };
	return open_url( f->http, &cb, url, offset, length, pb );
}

uint8_t *hls_http_get( const AVDictionary *http, int (*interrupt)( void * ), void *opaque, const char *url,
		int64_t offset, int64_t length, size_t max, size_t *size, char **final_url )
{
	AVIOContext *pb;
	AVIOInterruptCB cb = { interrupt, opaque };
	uint8_t *buffer = NULL;
	size_t used = 0, cap = 0;
	int attempt;

	for( attempt = 0; attempt < FETCH_RETRIES; attempt++ ) {
		int ret = open_url( http, &cb, url, offset, length, &pb );
		if( ret >= 0 ) {
			for( ;; ) {
				if( used + CHUNK + 1 > cap ) {
					size_t n = cap ? cap * 2 : 65536;
					uint8_t *b = av_realloc( buffer, n );
					if( !b ) {
						ret = AVERROR(ENOMEM);
						break;
					}
					buffer = b;
					cap = n;
				}
				ret = avio_read_partial( pb, buffer + used, CHUNK );
				if( ret <= 0 )
					break;
				used += ret;
				if( used > max ) {
					ret = AVERROR(EFBIG);
					break;
				}
			}
			if( ret == AVERROR_EOF || ret == 0 ) {
				if( final_url ) {
					uint8_t *loc = NULL;
					*final_url = NULL;
					if( av_opt_get( pb, "location", AV_OPT_SEARCH_CHILDREN, &loc ) >= 0 && loc )
						*final_url = strdup( (char *)loc );
					av_free( loc );
				}
				avio_closep( &pb );
				buffer[used] = 0;
				*size = used;
				return buffer;
			}
			avio_closep( &pb );
		}
		if( interrupt && interrupt( opaque ) )
			break;
		used = 0;
		if( attempt + 1 < FETCH_RETRIES )
			av_usleep( 300000 * (attempt + 1) );
	}
	av_free( buffer );
	return NULL;
}

static int interrupt_download( void *opaque );

// Reads a whole small file. Returns a NUL terminated buffer, *final_url (malloc()ed) tells where
// it came from after redirects.
static uint8_t *fetch_small( ADAPTIVE_FETCH *f, const char *url, size_t max, size_t *size, char **final_url )
{
	return hls_http_get( f->http, interrupt_download, f, url, -1, -1, max, size, final_url );
}

// ---------------------------------------------------------------- estimate

static void ewma_add( Ewma *e, double bps, double seconds )
{
	double alpha = pow( 0.5, seconds / e->half_life );
	e->value = alpha * e->value + (1 - alpha) * bps;
	e->weight += seconds;
}

static double ewma_get( const Ewma *e )
{
	double zero = 1 - pow( 0.5, e->weight / e->half_life );
	return zero > 0 ? e->value / zero : 0;
}

static double estimate( const ADAPTIVE_FETCH *f )
{
	double a = ewma_get( &f->fast ), b = ewma_get( &f->slow );
	return a < b ? a : b;
}

// ---------------------------------------------------------------- playlists

static int rung_by_height( const ADAPTIVE_FETCH *f, int *bw_order, int n, int height )
{
	int i, best = -1;
	for( i = 0; i < n; i++ ) {
		const Rung *r = &f->rungs[bw_order[i]];
		if( !height || !r->height || r->height <= height )
			best = bw_order[i];
	}
	return best;
}

static int by_bandwidth( const void *a, const void *b )
{
	const Rung *x = a, *y = b;
	return x->bandwidth < y->bandwidth ? -1 : x->bandwidth > y->bandwidth;
}

// Makes a parsed playlist the one of the quality
static int install_media( ADAPTIVE_FETCH *f, int r, HLS_MEDIA *media )
{
	Rung *rung = &f->rungs[r];

	if( !media )
		return AVERROR_INVALIDDATA;
	if( media->encrypted || media->discontinuities || media->nb_maps > 1 ) {
		hls_media_free( media );
		return AVERROR_PATCHWELCOME;
	}
	hls_media_free( rung->media );
	rung->media = media;
	rung->media_time = now_ms();
	return 0;
}

static int load_url( ADAPTIVE_FETCH *f, int r, const char *url )
{
	char *final_url = NULL;
	size_t size;
	uint8_t *text = fetch_small( f, url, MAX_PLAYLIST_BYTES, &size, &final_url );
	HLS_MEDIA *media;

	if( !text )
		return AVERROR(EIO);
	media = hls_parse_media( (char *)text, final_url ? final_url : f->rungs[r].variant->url );
	av_free( text );
	free( final_url );
	return install_media( f, r, media );
}

// Loads the playlist of a quality, returns 0 on success. For live streams it is reloaded when
// older than half a target duration.
static int load_media( ADAPTIVE_FETCH *f, int r, int force )
{
	Rung *rung = &f->rungs[r];

	if( rung->media && !force && (!f->live || (!rung->media->progressive && now_ms() - rung->media_time < rung->media->target_ms / 2)) )
		return 0;
	if( f->has_source ) {
		HLS_MEDIA *media = f->source.load( f->source.opaque, (int)(rung->variant - f->master->variants), force || !rung->media );
		if( !media )
			return AVERROR(EIO);
		return install_media( f, r, media );
	}
	if( f->ll && f->ll_skip && rung->media && rung->media->open_seq - f->next_seq <= 2 ) {
		// close to the live edge the older segments are not needed
		const char *base = rung->variant->url;
		size_t n = strlen( base ) + 16;
		char *url = malloc( n );
		int ret;

		if( url ) {
			snprintf( url, n, "%s%c_HLS_skip=YES", base, strchr( base, '?' ) ? '&' : '?' );
			ret = load_url( f, r, url );
			free( url );
			return ret;
		}
	}
	return load_url( f, r, rung->variant->url );
}

// Low latency: loads the playlist once it lists the part (msn, part). A server that supports it
// holds the request until then, others are asked again shortly.
static int load_media_block( ADAPTIVE_FETCH *f, int r, int64_t msn, int part )
{
	const char *base = f->rungs[r].variant->url;
	const HLS_MEDIA *media = f->rungs[r].media;
	int ret;

	if( f->ll_block && !f->has_source ) {
		size_t n = strlen( base ) + 64;
		char *url = malloc( n );

		if( !url )
			return AVERROR(ENOMEM);
		snprintf( url, n, "%s%c_HLS_msn=%lld&_HLS_part=%d%s", base, strchr( base, '?' ) ? '&' : '?', (long long)msn, part,
			f->ll_skip && media && media->open_seq - msn <= 2 ? "&_HLS_skip=YES" : "" );
		ret = load_url( f, r, url );
		free( url );
		if( ret >= 0 || ret == AVERROR_PATCHWELCOME || interrupt_download( f ) )
			return ret;
		// a server that refuses the request is asked the usual way from now on
		logf_( AV_LOG_WARNING, "Adaptive fetch: blocking playlist reload failed (%s), polling\n", av_err2str( ret ) );
		f->ll_block = 0;
	}
	av_usleep( (media && media->part_target_ms ? media->part_target_ms / 2 : 200) * 1000 );
	return load_media( f, r, 1 );
}

// Quality to start with and the ones allowed after it. Sorts f->rungs by bandwidth.
static int build_ladder( ADAPTIVE_FETCH *f, int max_height )
{
	HLS_MASTER *m = f->master;
	int i, n = 0, start = -1, family = 0, start_height;
	int order[256];
	Rung *rungs;

	rungs = av_calloc( m->nb_variants, sizeof(*rungs) );
	if( !rungs )
		return AVERROR(ENOMEM );
	for( i = 0; i < m->nb_variants; i++ ) {
		HLS_VARIANT *v = &m->variants[i];
		int fam = f->audio ? 0 : hls_codec_family( v->codecs );
		int dup = 0, k;
		if( fam < 0 || !v->bandwidth )
			continue;
		for( k = 0; k < n; k++ )
			dup |= rungs[k].bandwidth == (v->average ? v->average : v->bandwidth);
		if( dup || n >= 256 )
			continue;
		rungs[n].variant = v;
		rungs[n].bandwidth = v->average ? v->average : v->bandwidth;
		rungs[n].height = v->height;
		n++;
	}
	if( n < f->min_rungs ) {
		av_free( rungs );
		return AVERROR_PATCHWELCOME;
	}
	qsort( rungs, n, sizeof(*rungs), by_bandwidth );
	f->rungs = rungs;
	f->nb_rungs = n;
	for( i = 0; i < n; i++ )
		order[i] = i;
	if( f->audio ) {
		start = n - 1;
	} else if( f->params.fixed_bandwidth > 0 ) {
		// the user chose a quality: exactly that one or the best one below it
		start = 0;
		for( i = 0; i < n; i++ ) {
			if( rungs[i].variant->bandwidth <= f->params.fixed_bandwidth )
				start = i;
		}
	} else
		start = rung_by_height( f, order, n, max_height );
	if( start < 0 )
		start = 0;
	start_height = rungs[start].height;
	family = f->audio ? 0 : hls_codec_family( rungs[start].variant->codecs );
	// the ladder is what the decoder opened for the start quality can follow
	for( i = 0; i < n; i++ ) {
		if( f->audio || f->params.fixed_bandwidth > 0 ? i != start : (family && hls_codec_family( rungs[i].variant->codecs ) != family) ||
				(start_height && rungs[i].height > start_height) || i > start )
			rungs[i].unusable = 1;
	}
	f->rung = start;
	return 0;
}

// ---------------------------------------------------------------- choosing

static int usable_below( const ADAPTIVE_FETCH *f, int r )
{
	int i;
	for( i = r - 1; i >= 0; i-- ) {
		if( !f->rungs[i].unusable )
			return i;
	}
	return -1;
}

// The quality of the next segment. Called with the mutex held, held is what the consumer buffers.
static int may_switch( ADAPTIVE_FETCH *f )
{
	return !f->params.can_switch || f->params.can_switch( f->params.opaque );
}

static int choose_rung( ADAPTIVE_FETCH *f, int held )
{
	int64_t now = now_ms();
	double est = estimate( f );
	int cur = f->rung, target = -1, i, buffer = held + (int)f->queued_ms;

	if( f->fast.weight <= 0 || !may_switch( f ) )
		return cur;
	for( i = 0; i < f->nb_rungs; i++ ) {
		if( !f->rungs[i].unusable && f->rungs[i].bandwidth <= est * BANDWIDTH_FRACTION )
			target = i;
	}
	if( target < 0 ) {
		for( i = 0; i < f->nb_rungs && f->rungs[i].unusable; i++ ) ;
		target = i < f->nb_rungs ? i : cur;
	}
	if( target > cur ) {
		if( buffer < f->up_buffer_ms || now - f->last_switch < MIN_UP_GAP_MS || now - f->last_switch < f->up_wait )
			return cur;
		return target;
	}
	if( target < cur && buffer >= DOWN_BUFFER_MS && est >= f->rungs[cur].bandwidth * 0.5 )
		return cur;
	return target;
}

static void note_switch( ADAPTIVE_FETCH *f, int to, const char *why, int held )
{
	int64_t now = now_ms();
	if( to == f->rung )
		return;
	if( to < f->rung ) {
		// going down soon after going up: wait longer before trying again
		f->up_wait = now - f->last_switch < FAIL_SOON_MS && f->up_wait ? f->up_wait * 2 : UP_WAIT_MS;
		if( f->up_wait > UP_WAIT_MAX_MS )
			f->up_wait = UP_WAIT_MAX_MS;
	}
	logf_( AV_LOG_INFO, "Adaptive fetch: %s to %dp %lld bit/s (%s, estimate %.0f bit/s, buffered %d ms)\n",
		to > f->rung ? "up" : "down", f->rungs[to].height, (long long)f->rungs[to].bandwidth, why,
		estimate( f ), held + (int)f->queued_ms );
	f->rung = to;
	f->last_switch = now;
	f->switches++;
}

// ---------------------------------------------------------------- segments

// The segment a live stream starts with: the one holding start_ms when given, else the one
// LIVE_EDGE_SEGMENTS from the end.
static int live_start_index( const HLS_MEDIA *media, const ADAPTIVE_FETCH_SOURCE *source )
{
	int64_t start_ms = source ? source->start_ms : -1;
	int i;

	if( source && source->start_seq >= 0 ) {
		// another track of the stream started with this segment: the same one, when it is there and as long
		for( i = 0; i < media->nb_segments; i++ ) {
			if( media->segments[i].seq == source->start_seq ) {
				int diff = abs( media->segments[i].duration_ms - source->start_duration_ms );
				if( source->start_duration_ms <= 0 || diff * 5 <= source->start_duration_ms )
					return i;
				break;
			}
		}
	}
	if( start_ms >= 0 && !(source && source->start_seq >= 0) ) {
		for( i = 0; i < media->nb_segments; i++ ) {
			if( media->segments[i].time_ms + media->segments[i].duration_ms > start_ms )
				return i;
		}
	}
	if( media->progressive ) {
		// the segment that starts nearest to the latency the manifest asks for (playing cannot start in
		// the middle of a segment)
		int best = 0;
		int64_t best_gap = INT64_MAX;
		for( i = 0; i < media->nb_segments; i++ ) {
			int64_t lag = media->live_edge_ms - media->segments[i].time_ms;
			int64_t gap = llabs( lag - media->latency_ms );
			if( lag >= 0 && gap < best_gap ) {
				best_gap = gap;
				best = i;
			}
		}
		return best;
	}
	return media->nb_segments > LIVE_EDGE_SEGMENTS ? media->nb_segments - LIVE_EDGE_SEGMENTS : 0;
}

// Index of the segment to download next in the playlist of rung r: -1 when it is not there
// yet (live), -2 when there are no more. Sets *start_ms to where it starts on the timeline.
static int find_segment( ADAPTIVE_FETCH *f, int r, int64_t *start_ms )
{
	const HLS_MEDIA *media = f->rungs[r].media;
	int i;

	if( !media->nb_segments )
		return f->live && !media->ended ? -1 : -2;
	if( f->live ) {
		if( !f->positioned ) {
			int k = live_start_index( media, &f->source );
			f->next_seq = media->segments[k].seq;
			f->positioned = 1;
		}
		for( i = 0; i < media->nb_segments && media->segments[i].seq < f->next_seq; i++ ) ;
		if( media->progressive && f->ll_lag_check && i < media->nb_segments &&
				media->live_edge_ms - media->segments[i].time_ms > media->latency_ms + LL_MAX_LAG_SEGMENTS * (int64_t)media->target_ms ) {
			logf_( AV_LOG_WARNING, "Adaptive fetch: %lld ms behind the live edge, skipping ahead\n",
				(long long)(media->live_edge_ms - media->segments[i].time_ms) );
			f->next_seq = media->segments[live_start_index( media, NULL )].seq;
			for( i = 0; i < media->nb_segments && media->segments[i].seq < f->next_seq; i++ ) ;
		}
		if( i < media->nb_segments && i == 0 && media->segments[0].seq > f->next_seq )
			logf_( AV_LOG_WARNING, "Adaptive fetch: fell behind the live playlist, skipping %lld segments\n",
				(long long)(media->segments[0].seq - f->next_seq) );
		if( i >= media->nb_segments )
			return media->ended ? -2 : -1;
		*start_ms = media->segments[i].time_ms;
		return i;
	} else {
		int64_t best_gap = INT64_MAX;
		int best = -1;
		for( i = 0; i < media->nb_segments; i++ ) {
			int64_t gap = llabs( media->segments[i].time_ms - f->next_ms );
			if( gap < best_gap ) {
				best_gap = gap;
				best = i;
				*start_ms = media->segments[i].time_ms;
			}
		}
		if( best < 0 || best_gap > media->segments[best].duration_ms / 2 )
			return -2;
		return best;
	}
}

// ---------------------------------------------------------------- low latency

// How far the playlist reaches, the parts of the segment still being made included
static int64_t ll_end_ms( const HLS_MEDIA *m )
{
	int64_t end = m->total_ms;
	int i;

	for( i = 0; i < m->open_nb_parts; i++ )
		end += m->parts[m->open_first_part + i].duration_ms;
	return end;
}

static int ll_hold_ms( const HLS_MEDIA *m )
{
	return m->part_hold_back_ms ? m->part_hold_back_ms : 3 * m->part_target_ms;
}

// Where a low latency stream starts: the last place a decoder can start at, at least the hold back
// behind the end of the playlist (or at start_ms when that is given).
static void ll_start( const HLS_MEDIA *m, int64_t start_ms, int64_t *seq, int *part )
{
	int64_t limit = start_ms >= 0 ? start_ms : ll_end_ms( m ) - ll_hold_ms( m );
	int i, j;

	*seq = m->segments[0].seq;
	*part = 0;
	for( i = 0; i < m->nb_segments; i++ ) {
		const HLS_SEGMENT *seg = &m->segments[i];
		int64_t t = seg->time_ms;

		if( !seg->nb_parts ) {
			if( t > limit )
				return;
			*seq = seg->seq;
			*part = 0;
			continue;
		}
		for( j = 0; j < seg->nb_parts; j++ ) {
			const HLS_PART *p = &m->parts[seg->first_part + j];
			if( p->independent ) {
				if( t > limit )
					return;
				*seq = seg->seq;
				*part = j;
			}
			t += p->duration_ms;
		}
	}
	{
		int64_t t = m->total_ms;
		for( j = 0; j < m->open_nb_parts; j++ ) {
			const HLS_PART *p = &m->parts[m->open_first_part + j];
			if( p->independent ) {
				if( t > limit )
					return;
				*seq = m->open_seq;
				*part = j;
			}
			t += p->duration_ms;
		}
	}
}

// The unit at (*seq, *part): a segment, or a part of one. Moves the position on when the segment
// has no such part. Returns 0 and a segment in *out that has the file and length of the unit, -1
// when the playlist does not list it yet, -2 when it is gone from it, -3 when the stream ended.
static int ll_find( const HLS_MEDIA *m, int64_t *seq, int *part, HLS_SEGMENT *out, int *is_part )
{
	for( ;; ) {
		const HLS_SEGMENT *seg;
		int64_t t;
		int j;

		if( *seq < m->segments[0].seq )
			return -2;
		if( *seq >= m->open_seq ) {
			if( *seq > m->open_seq || *part >= m->open_nb_parts )
				return m->ended ? -3 : -1;
			seg = &m->segments[m->nb_segments - 1];
			t = m->total_ms;
			*out = *seg;
			for( j = 0; j < *part; j++ )
				t += m->parts[m->open_first_part + j].duration_ms;
			out->file = m->parts[m->open_first_part + *part].file;
			out->duration_ms = m->parts[m->open_first_part + *part].duration_ms;
			out->seq = *seq;
			out->time_ms = t;
			out->discontinuity = 0;
			*is_part = 1;
			return 0;
		}
		seg = &m->segments[*seq - m->segments[0].seq];
		if( !seg->nb_parts ) {
			if( *part > 0 ) {
				(*seq)++;
				*part = 0;
				continue;
			}
			*out = *seg;
			*is_part = 0;
			return 0;
		}
		if( *part >= seg->nb_parts ) {
			(*seq)++;
			*part = 0;
			continue;
		}
		t = seg->time_ms;
		for( j = 0; j < *part; j++ )
			t += m->parts[seg->first_part + j].duration_ms;
		*out = *seg;
		out->file = m->parts[seg->first_part + *part].file;
		out->duration_ms = m->parts[seg->first_part + *part].duration_ms;
		out->time_ms = t;
		*is_part = 1;
		return 0;
	}
}

// The initialization section of a segment, a copy that the caller frees.
static int load_init( ADAPTIVE_FETCH *f, int r, const HLS_SEGMENT *seg, uint8_t **init, size_t *size )
{
	Rung *rung = &f->rungs[r];
	const HLS_FILE *map;

	*init = NULL;
	*size = 0;
	if( seg->map < 0 )
		return 0;
	map = &rung->media->maps[seg->map];
	if( map->data ) {
		*init = av_memdup( map->data, map->size );
		if( !*init && map->size )
			return AVERROR(ENOMEM);
		*size = map->size;
		return 0;
	}
	if( !rung->init || !rung->init_url || strcmp( rung->init_url, map->url ) || rung->init_offset != map->offset ) {
		AVIOContext *pb;
		uint8_t *buffer = NULL;
		size_t used = 0, cap = 0;
		int ret = open_file( f, map->url, map->offset, map->length, &pb );
		if( ret < 0 )
			return ret;
		for( ;; ) {
			if( used + CHUNK > cap ) {
				uint8_t *b = av_realloc( buffer, cap = cap ? cap * 2 : 16384 );
				if( !b ) {
					ret = AVERROR(ENOMEM);
					break;
				}
				buffer = b;
			}
			ret = avio_read_partial( pb, buffer + used, CHUNK );
			if( ret <= 0 )
				break;
			used += ret;
			if( used > MAX_PLAYLIST_BYTES ) {
				ret = AVERROR(EFBIG);
				break;
			}
		}
		avio_closep( &pb );
		if( ret != AVERROR_EOF && ret != 0 ) {
			av_free( buffer );
			return ret < 0 ? ret : AVERROR(EIO);
		}
		av_free( rung->init );
		free( rung->init_url );
		rung->init = buffer;
		rung->init_size = used;
		rung->init_url = strdup( map->url );
		rung->init_offset = map->offset;
	}
	*init = av_memdup( rung->init, rung->init_size );
	if( !*init && rung->init_size )
		return AVERROR(ENOMEM);
	*size = rung->init_size;
	return 0;
}

static void entry_free( Entry *e )
{
	if( e ) {
		av_free( e->data );
		av_free( e->init );
		av_free( e );
	}
}

enum { DOWNLOADED = 0, ABANDONED = 1 };

// Downloads the segment into a new entry. Returns DOWNLOADED, ABANDONED (*lower is then the
// quality to try) or an error. rate gets the speed measured, in bit/s, 0 when not measured.
static int download_segment( ADAPTIVE_FETCH *f, int r, const HLS_SEGMENT *seg, int abandons,
		Entry **out, int *lower, double *rate )
{
	AVIOContext *pb;
	Entry *e;
	int64_t size_hint, t_open, t_first = 0;
	size_t first_bytes = 0, cap;
	int ret, held;

	*out = NULL;
	*rate = 0;
	e = av_mallocz( sizeof(*e) );
	if( !e )
		return AVERROR(ENOMEM);
	e->rung = r;
	e->seq = seg->seq;
	e->duration_ms = seg->duration_ms;
	ret = load_init( f, r, seg, &e->init, &e->init_size );
	if( ret >= 0 )
		ret = open_file( f, seg->file.url, seg->file.offset, seg->file.length, &pb );
	if( ret < 0 ) {
		entry_free( e );
		return ret;
	}
	t_open = now_ms();
	size_hint = seg->file.length > 0 ? seg->file.length : avio_size( pb );
	if( size_hint <= 0 )
		size_hint = f->rungs[r].bandwidth / 8 * seg->duration_ms / 1000;
	if( size_hint > MAX_SEGMENT_BYTES ) {
		avio_closep( &pb );
		entry_free( e );
		return AVERROR(EFBIG);
	}
	cap = size_hint + CHUNK;
	e->data = av_malloc( cap );
	if( !e->data ) {
		avio_closep( &pb );
		entry_free( e );
		return AVERROR(ENOMEM);
	}
	for( ;; ) {
		int n;
		if( e->size + CHUNK > cap ) {
			uint8_t *b;
			cap *= 2;
			b = av_realloc( e->data, cap );
			if( !b ) {
				ret = AVERROR(ENOMEM);
				break;
			}
			e->data = b;
		}
		n = avio_read_partial( pb, e->data + e->size, CHUNK );
		if( n <= 0 ) {
			ret = n == 0 ? AVERROR_EOF : n;
			break;
		}
		e->size += n;
		if( !t_first ) {
			t_first = now_ms();
			first_bytes = e->size;
			continue;
		}
		if( FLAG_GET( f->stop ) || FLAG_GET( f->cancel ) ) {
			ret = AVERROR_EXIT;
			break;
		}
		// is it going to arrive in time?
		{
			int64_t elapsed = now_ms() - t_first;
			size_t got = e->size - first_bytes;
			if( abandons < MAX_ABANDONS && may_switch( f ) && got >= (f->ll ? ABANDON_MIN_BYTES_LL : ABANDON_MIN_BYTES) && elapsed >= ABANDON_MIN_MS ) {
				double bps = got * 8000.0 / elapsed;
				int64_t total = size_hint > (int64_t)e->size ? size_hint : (int64_t)e->size;
				double remaining_ms = (total - (int64_t)e->size) * 8000.0 / bps;
				int low = -1, i;
				double budget;
				held = f->params.buffered_ms ? f->params.buffered_ms( f->params.opaque ) : 0;
				pthread_mutex_lock( &f->mutex );
				held += (int)f->queued_ms;
				for( i = 0; i < r; i++ ) {
					if( !f->rungs[i].unusable && f->rungs[i].bandwidth <= bps * BANDWIDTH_FRACTION )
						low = i;
				}
				if( low < 0 )
					low = usable_below( f, r );
				pthread_mutex_unlock( &f->mutex );
				if( low < 0 )
					continue;
				budget = held * 0.8;
				// with nothing buffered some waiting is unavoidable, up to most of a segment
				if( budget < seg->duration_ms * STARTUP_SEGMENT_FRACTION )
					budget = seg->duration_ms * STARTUP_SEGMENT_FRACTION;
				if( low >= 0 && remaining_ms > budget ) {
					// not worth it when finishing is faster than fetching again
					double again_ms = f->rungs[low].bandwidth / 8.0 * seg->duration_ms / 1000 * 8000.0 / bps;
					if( remaining_ms > again_ms * 1.2 ) {
						logf_( AV_LOG_INFO, "Adaptive fetch: giving up segment %lld at %.0f%% (%.0f bit/s, %.0f ms left, "
							"%d ms buffered)\n", (long long)seg->seq, 100.0 * e->size / total, bps, remaining_ms, held );
						ewma_add( &f->fast, bps, elapsed / 1000.0 );
						ewma_add( &f->slow, bps, elapsed / 1000.0 );
						*lower = low;
						avio_closep( &pb );
						entry_free( e );
						return ABANDONED;
					}
				}
			}
		}
	}
	avio_closep( &pb );
	if( ret != AVERROR_EOF || !e->size ) {
		entry_free( e );
		return ret == AVERROR_EOF ? AVERROR(EIO) : ret;
	}
	if( t_first && now_ms() - t_first >= 50 && e->size - first_bytes >= 16384 )
		*rate = (e->size - first_bytes) * 8000.0 / (now_ms() - t_first);
	else if( f->ll && e->size >= 4096 ) {
		// parts are small: the time of the whole body is all there is to measure
		int64_t elapsed = now_ms() - t_open;
		*rate = e->size * 8000.0 / (elapsed < 2 ? 2 : elapsed);
	}
	*out = e;
	return DOWNLOADED;
}

// Downloads a segment that is still being made. What arrives is queued at once, piece by piece, so
// that the demuxer gets the frames as they are produced. Like download_segment() it returns
// DOWNLOADED, ABANDONED (the rest of the segment is not worth waiting for) or an error. rate gets
// the speed of the link: only reads that filled the buffer tell it, the others waited for the producer.
static int download_progressive( ADAPTIVE_FETCH *f, int r, const HLS_SEGMENT *seg, int64_t start_ms, int generation,
		int abandons, int *lower, double *rate, int *behind )
{
	AVIOContext *pb;
	uint8_t *init = NULL;
	size_t init_size = 0, total = 0;
	int64_t size_hint, t_first = 0, behind_since = 0;
	int i;
	size_t behind_bytes = 0;
	double bps = 0;
	const HLS_MEDIA *media = f->rungs[r].media;
	int ret;

	*rate = 0;
	*behind = 0;
	ret = load_init( f, r, seg, &init, &init_size );
	if( ret >= 0 ) {
		for( i = 0;; i++ ) {
			ret = open_file( f, seg->file.url, seg->file.offset, seg->file.length, &pb );
			// not there yet: the clock of the device and the one of the server differ a little
			if( ret != AVERROR_HTTP_NOT_FOUND || i >= EARLY_RETRIES || interrupt_download( f ) )
				break;
			av_usleep( EARLY_RETRY_MS * 1000 );
		}
	}
	if( ret < 0 ) {
		av_free( init );
		return ret;
	}
	size_hint = f->rungs[r].bandwidth / 8 * seg->duration_ms / 1000;
	for( ;; ) {
		Entry *e = av_mallocz( sizeof(*e) );
		int n;
		int64_t t0 = now_ms(), dt;

		if( e )
			e->data = av_malloc( CHUNK );
		if( !e || !e->data ) {
			entry_free( e );
			ret = AVERROR(ENOMEM);
			break;
		}
		n = avio_read_partial( pb, e->data, CHUNK );
		dt = now_ms() - t0;
		if( n <= 0 ) {
			entry_free( e );
			ret = n == 0 ? AVERROR_EOF : n;
			break;
		}
		e->size = n;
		e->rung = r;
		e->seq = seg->seq;
		e->part = -1;
		e->start_ms = start_ms;
		if( !total ) {
			e->init = init;
			e->init_size = init_size;
			init = NULL;
			e->duration_ms = seg->duration_ms;
		}
		total += n;
		(void)dt;
		// The producer makes the segment in real time. When less has arrived than it made by now the
		// link is the limit, and what came since then tells how fast it is.
		if( !t_first )
			t_first = now_ms();
		{
			int64_t now = now_ms();
			double made = (double)size_hint * ((now - t_first + media->first_chunk_ms) / (double)seg->duration_ms);
			if( made > size_hint )
				made = (double)size_hint;
			if( made - (double)total > LL_BEHIND_FRACTION * (double)size_hint ) {
				if( !behind_since ) {
					behind_since = now;
					behind_bytes = total;
				} else if( now - behind_since >= ABANDON_MIN_MS && total - behind_bytes >= ABANDON_MIN_BYTES_LL ) {
					bps = (total - behind_bytes) * 8000.0 / (now - behind_since);
					*behind = 1;
				}
			} else
				behind_since = 0;
		}
		pthread_mutex_lock( &f->mutex );
		if( f->generation != generation || f->stop ) {
			pthread_mutex_unlock( &f->mutex );
			entry_free( e );
			ret = AVERROR_EXIT;
			break;
		}
		if( f->tail )
			f->tail->next = e;
		else
			f->head = e;
		f->tail = e;
		f->queued_ms += e->duration_ms;
		f->queued_bytes += e->size;
		pthread_cond_broadcast( &f->cond );
		pthread_mutex_unlock( &f->mutex );
		// is the rest going to arrive in time?
		if( abandons < MAX_ABANDONS && may_switch( f ) && bps > 0 ) {
			double remaining_ms = size_hint > (int64_t)total ? (size_hint - (int64_t)total) * 8000.0 / bps : 0;
			int low = -1, i, held = f->params.buffered_ms ? f->params.buffered_ms( f->params.opaque ) : 0;
			double budget;

			pthread_mutex_lock( &f->mutex );
			held += (int)f->queued_ms;
			for( i = 0; i < r; i++ ) {
				if( !f->rungs[i].unusable && f->rungs[i].bandwidth <= bps * BANDWIDTH_FRACTION )
					low = i;
			}
			if( low < 0 )
				low = usable_below( f, r );
			pthread_mutex_unlock( &f->mutex );
			budget = held * 0.8;
			if( budget < seg->duration_ms * STARTUP_SEGMENT_FRACTION )
				budget = seg->duration_ms * STARTUP_SEGMENT_FRACTION;
			if( low >= 0 && bps < f->rungs[r].bandwidth && remaining_ms > budget ) {
				logf_( AV_LOG_INFO, "Adaptive fetch: giving up segment %lld after %zu bytes (%.0f bit/s, %.0f ms left, %d ms buffered)\n",
					(long long)seg->seq, total, bps, remaining_ms, held );
				ewma_add( &f->fast, bps, seg->duration_ms / 1000.0 );
				ewma_add( &f->slow, bps, seg->duration_ms / 1000.0 );
				*lower = low;
				ret = ABANDONED;
				break;
			}
		}
	}
	avio_closep( &pb );
	av_free( init );
	if( ret == ABANDONED )
		return ABANDONED;
	*rate = bps;
	if( ret == AVERROR_EOF || (ret < 0 && ret != AVERROR_EXIT && total > 0) )
		return total ? DOWNLOADED : AVERROR(EIO);     // what was lost of a segment that broke off is lost
	return ret < 0 ? ret : AVERROR(EIO);
}

static int queue_full( const ADAPTIVE_FETCH *f )
{
	int ahead = f->params.ahead_ms ? f->params.ahead_ms : DEFAULT_AHEAD_MS;
	return f->queued_ms >= ahead || f->queued_bytes >= MAX_QUEUE_BYTES;
}

static void wait_ms( ADAPTIVE_FETCH *f, int ms )
{
	struct timespec ts;
	clock_gettime( CLOCK_REALTIME, &ts );
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (ms % 1000) * 1000000L;
	if( ts.tv_nsec >= 1000000000L ) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	pthread_cond_timedwait( &f->cond, &f->mutex, &ts );
}

static void *download_thread( void *arg )
{
	ADAPTIVE_FETCH *f = arg;
	int abandons = 0, forced = -1;

	pthread_mutex_lock( &f->mutex );
	while( !f->stop ) {
		Entry *e = NULL;
		int generation, r, idx, held, ret, lower = -1;
		int64_t start_ms = 0;
		double rate = 0;
		const HLS_SEGMENT *seg;
		HLS_SEGMENT copy;
		int is_part = 0, unit_part = 0, prog = 0, behind = 0, hinted = 0;
		int64_t unit_seq = 0;

		if( f->eos || f->error || queue_full( f ) ) {
			wait_ms( f, 100 );
			continue;
		}
		generation = f->generation;
		FLAG_SET( f->cancel, 0 );
		pthread_mutex_unlock( &f->mutex );
		held = f->params.buffered_ms ? f->params.buffered_ms( f->params.opaque ) : 0;
		pthread_mutex_lock( &f->mutex );
		if( f->generation != generation )
			continue;
		if( forced >= 0 ) {
			r = forced;
		} else if( f->ll && f->next_part > 0 ) {
			// a quality changes at the start of a segment
			r = f->rung;
		} else {
			r = choose_rung( f, held );
			note_switch( f, r, "speed", held );
		}
		forced = -1;
		pthread_mutex_unlock( &f->mutex );

		ret = load_media( f, r, f->ll_refresh );
		f->ll_refresh = 0;
		if( ret >= 0 ) {
			pthread_mutex_lock( &f->mutex );
			if( f->ll ) {
				const HLS_MEDIA *media = f->rungs[r].media;
				int found;

				found = ll_find( media, &f->next_seq, &f->next_part, &copy, &is_part );
				if( found == 0 && f->next_part == 0 && f->ll_lag_check ) {
					// well behind the live edge: skip ahead
					int64_t lag = ll_end_ms( media ) - copy.time_ms;
					if( lag > ll_hold_ms( media ) + LL_MAX_LAG_SEGMENTS * (int64_t)media->target_ms ) {
						logf_( AV_LOG_WARNING, "Adaptive fetch: %lld ms behind the live edge, skipping ahead\n", (long long)lag );
						ll_start( media, -1, &f->next_seq, &f->next_part );
						found = ll_find( media, &f->next_seq, &f->next_part, &copy, &is_part );
					}
				}
				if( found == -1 && f->ll_hint && media->preload.url && f->next_seq == media->open_seq && f->next_part == media->open_nb_parts ) {
					// the part the playlist hints at is asked for now, the server answers when it exists
					copy = media->segments[media->nb_segments - 1];
					copy.file = media->preload;
					copy.duration_ms = media->part_target_ms;
					copy.seq = f->next_seq;
					copy.time_ms = ll_end_ms( media );
					copy.discontinuity = 0;
					is_part = 1;
					hinted = 1;
					found = 0;
				}
				if( found == -2 && media->skipped ) {
					// a delta playlist that does not reach back to where we are: the whole one is needed
					f->ll_skip = 0;
					idx = -1;
					pthread_mutex_unlock( &f->mutex );
					ret = load_media( f, r, 1 );
					pthread_mutex_lock( &f->mutex );
					if( ret < 0 && !f->stop )
						goto failed;
					continue;
				}
				if( found == -2 ) {
					logf_( AV_LOG_WARNING, "Adaptive fetch: fell behind the live playlist\n" );
					ll_start( media, -1, &f->next_seq, &f->next_part );
					found = ll_find( media, &f->next_seq, &f->next_part, &copy, &is_part );
				}
				idx = found == 0 ? 0 : found == -3 ? -2 : -1;
				start_ms = copy.time_ms;
				unit_seq = f->next_seq;
				unit_part = is_part ? f->next_part : -1;
			} else
				idx = find_segment( f, r, &start_ms );
			pthread_mutex_unlock( &f->mutex );
			if( idx == -1 ) {
				// live: wait for the next segment (or part) to be listed
				if( f->ll )
					ret = load_media_block( f, r, f->next_seq, f->next_part );
				else {
					// a stream whose segments are available while they are made is asked often
					av_usleep( f->rungs[r].media->progressive ? 20000 : 200000 );
					ret = load_media( f, r, 1 );
				}
				pthread_mutex_lock( &f->mutex );
				if( ret < 0 && !f->stop )
					goto failed;
				continue;
			}
			if( idx == -2 ) {
				pthread_mutex_lock( &f->mutex );
				if( f->generation == generation )
					f->eos = 1;
				pthread_cond_broadcast( &f->cond );
				continue;
			}
			if( !f->ll )
				copy = f->rungs[r].media->segments[idx];
			seg = &copy;
			prog = f->live && f->rungs[r].media->progressive;
			if( prog )
				ret = download_progressive( f, r, seg, start_ms, generation, abandons, &lower, &rate, &behind );
			else
				ret = download_segment( f, r, seg, abandons, &e, &lower, &rate );
		}
		pthread_mutex_lock( &f->mutex );
		if( f->generation != generation || f->stop ) {
			entry_free( e );
			abandons = 0;
			continue;
		}
		if( ret == ABANDONED ) {
			if( prog )
				f->next_seq = copy.seq + 1;      // what is left of the segment is lost
			if( f->ll && unit_part > 0 ) {
				// the rest of the segment is not worth waiting for, the lower quality starts with the next one
				f->next_seq = unit_seq + 1;
				f->next_part = 0;
			}
			abandons++;
			note_switch( f, lower, "slow download", held );
			forced = lower;
			continue;
		}
		if( ret < 0 && hinted && !f->stop && f->generation == generation ) {
			// a server that does not hold a request for the part its playlist hints at is asked the usual way
			logf_( AV_LOG_WARNING, "Adaptive fetch: preload hint failed (%s), not used again\n", av_err2str( ret ) );
			f->ll_hint = 0;
			entry_free( e );
			e = NULL;
			continue;
		}
		if( ret < 0 )
			goto failed;
		abandons = 0;
		if( rate > 0 ) {
			// a part is over so quickly that its own time would hardly count: it weighs as much as it plays
			double secs = f->ll || prog ? copy.duration_ms / 1000.0 : e->size * 8.0 / rate;
			ewma_add( &f->fast, rate, secs );
			ewma_add( &f->slow, rate, secs );
		}
		if( prog ) {
			// its pieces are queued already. A link that kept up says little about how much more it could
			// carry: after a while the next quality is tried, and not again soon when that fails.
			if( behind ) {
				f->clean_segments = 0;
				f->probe_block_until = now_ms() + f->probe_backoff_ms;
				if( f->probe_backoff_ms < 8 * PROBE_BACKOFF_MS )
					f->probe_backoff_ms *= 2;
			} else {
				f->clean_segments++;
				if( f->clean_segments >= 4 * PROBE_AFTER_SEGMENTS )
					f->probe_backoff_ms = PROBE_BACKOFF_MS;
				if( f->clean_segments >= PROBE_AFTER_SEGMENTS && r + 1 < f->nb_rungs && now_ms() >= f->probe_block_until &&
						!f->rungs[r + 1].unusable ) {
					double claim = f->rungs[r + 1].bandwidth / BANDWIDTH_FRACTION * 1.05;
					ewma_add( &f->fast, claim, copy.duration_ms / 1000.0 );
					ewma_add( &f->slow, claim, copy.duration_ms / 1000.0 );
				}
			}
			f->next_seq = copy.seq + 1;
			f->ll_lag_check = 1;
			continue;
		}
		if( f->has_source && f->source.filter ) {
			// a manifest format whose segments need work before a demuxer takes them
			uint8_t *data = e->data;
			size_t size = e->size;
			if( f->source.filter( f->source.opaque, (int)(f->rungs[r].variant - f->master->variants), &copy, &data, &size ) < 0 ) {
				entry_free( e );
				ret = AVERROR_INVALIDDATA;
				goto failed;
			}
			if( data != e->data ) {
				av_free( e->data );
				e->data = data;
			}
			e->size = size;
		}
		e->start_ms = start_ms;
		e->part = f->ll ? unit_part : -1;
		if( f->ll ) {
			if( unit_part >= 0 )
				f->next_part = unit_part + 1;
			else {
				f->next_seq = unit_seq + 1;
				f->next_part = 0;
			}
			f->ll_lag_check = 1;
		} else if( f->live )
			f->next_seq = e->seq + 1;
		else
			f->next_ms = start_ms + e->duration_ms;
		if( f->tail )
			f->tail->next = e;
		else
			f->head = e;
		f->tail = e;
		f->queued_ms += e->duration_ms;
		f->queued_bytes += e->size;
		pthread_cond_broadcast( &f->cond );
		if( f->ll && hinted )
			f->ll_refresh = 1;      // the hint of the next part is in the playlist as it is now
		continue;

failed:
		// a quality that cannot be had is not used again, the last one ends the stream
		entry_free( e );
		if( f->stop || f->generation != generation )
			continue;
		logf_( AV_LOG_WARNING, "Adaptive fetch: quality %d failed (%s)\n", r, av_err2str( ret ) );
		if( f->ll && f->next_part > 0 ) {
			// the rest of the segment is lost, the next quality starts with the next one
			f->next_seq++;
			f->next_part = 0;
		}
		f->rungs[r].unusable = f->nb_rungs > 1 && usable_below( f, r ) >= 0 ? 1 : f->rungs[r].unusable;
		if( f->rungs[r].unusable ) {
			int k = usable_below( f, r );
			f->rung = k >= 0 ? k : f->rung;
			forced = k;
		} else {
			f->error = ret < 0 ? ret : AVERROR(EIO);
			pthread_cond_broadcast( &f->cond );
		}
	}
	pthread_mutex_unlock( &f->mutex );
	return NULL;
}

// ---------------------------------------------------------------- byte source

static int reader_interrupted( ADAPTIVE_FETCH *f )
{
	return f->params.interrupt && f->params.interrupt( f->params.opaque );
}

// Waits for the first complete segment in the queue. Returns 0 with the mutex held, or an AVERROR
// code (AVERROR_EOF at the end of the stream) with it released.
static int wait_head( ADAPTIVE_FETCH *f )
{
	pthread_mutex_lock( &f->mutex );
	for( ;; ) {
		if( f->stop ) {
			pthread_mutex_unlock( &f->mutex );
			return AVERROR_EXIT;
		}
		if( f->head )
			return 0;
		if( f->error || f->eos ) {
			int ret = f->error ? f->error : AVERROR_EOF;
			pthread_mutex_unlock( &f->mutex );
			return ret;
		}
		if( reader_interrupted( f ) ) {
			pthread_mutex_unlock( &f->mutex );
			return AVERROR_EXIT;
		}
		wait_ms( f, 50 );
	}
}

static int feed_read( void *opaque, uint8_t *buf, int size )
{
	Feed *fd = opaque;
	ADAPTIVE_FETCH *f = fd->f;

	for( ;;) {
		if( fd->cur ) {
			Entry *e = fd->cur;
			const uint8_t *src = fd->in_init ? e->init : e->data;
			size_t total = fd->in_init ? e->init_size : e->size;
			size_t n = total - fd->pos;
			if( n > (size_t)size )
				n = size;
			memcpy( buf, src + fd->pos, n );
			fd->pos += n;
			if( fd->pos == total ) {
				fd->pos = 0;
				if( fd->in_init )
					fd->in_init = 0;
				else {
					entry_free( e );
					fd->cur = NULL;
				}
			}
			if( n )
				return (int)n;
			continue;
		}
		{
			int ret = wait_head( f );
			Entry *e;
			if( ret < 0 )
				return ret;
			if( f->head->rung != fd->rung ) {
				fd->boundary = 1;
				pthread_mutex_unlock( &f->mutex );
				return AVERROR_EOF;
			}
			e = f->head;
			f->head = e->next;
			if( !f->head )
				f->tail = NULL;
			f->queued_ms -= e->duration_ms;
			f->queued_bytes -= e->size;
			pthread_cond_broadcast( &f->cond );
			pthread_mutex_unlock( &f->mutex );
			e->next = NULL;
			fd->cur = e;
			fd->pos = 0;
			if( !fd->started ) {
				fd->started = 1;
				fd->first_start_ms = e->start_ms;
				fd->first_seq = e->seq;
				fd->first_part = e->part;
				fd->in_init = e->init_size > 0;
			}
		}
	}
}

static void feed_free( Feed *fd )
{
	if( !fd )
		return;
	entry_free( fd->cur );
	if( fd->io ) {
		av_freep( &fd->io->buffer );
		avio_context_free( &fd->io );
	}
	av_free( fd );
}

// ---------------------------------------------------------------- demuxers

// What the consumer is told of the video it gets: with the key frames, the size and the codec extradata (the avcC or
// hvcC) of the quality they belong to. The consumer compares it with what it has, so a packet that is dropped on the
// way does not lose a change. The extradata goes the way FFmpeg gives a new one (AV_PKT_DATA_NEW_EXTRADATA); the size
// is a string "video_size" ("1280x720") in the metadata of the packet, as AV_PKT_DATA_PARAM_CHANGE would make the
// decoders of FFmpeg complain.
static void add_video_params( const AVCodecParameters *par, AVPacket *packet )
{
	uint8_t *sd;

	if( par->width <= 0 || par->height <= 0 )
		return;
	if( par->extradata_size > 0 && !av_packet_get_side_data( packet, AV_PKT_DATA_NEW_EXTRADATA, NULL ) ) {
		sd = av_packet_new_side_data( packet, AV_PKT_DATA_NEW_EXTRADATA, par->extradata_size );
		if( sd )
			memcpy( sd, par->extradata, par->extradata_size );
	}
	if( !av_packet_get_side_data( packet, AV_PKT_DATA_STRINGS_METADATA, NULL ) ) {
		AVDictionary *dict = NULL;
		char size[32];
		size_t n = 0;

		snprintf( size, sizeof(size), "%dx%d", par->width, par->height );
		if( !av_dict_set( &dict, ADAPTIVE_VIDEO_SIZE, size, 0 ) ) {
			uint8_t *packed = av_packet_pack_dictionary( dict, &n );
			if( packed ) {
				if( av_packet_add_side_data( packet, AV_PKT_DATA_STRINGS_METADATA, packed, n ) < 0 )
					av_free( packed );
			}
		}
		av_dict_free( &dict );
	}
}

static int is_media( enum AVMediaType type )
{
	return type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO;
}

// Which stream of the first demuxer each stream of ctx is, by kind and order.
static int build_map( ADAPTIVE_FETCH *f, AVFormatContext *ctx )
{
	int *map = av_malloc_array( ctx->nb_streams ? ctx->nb_streams : 1, sizeof(*map) );
	unsigned i, j;
	int video_seen = 0;

	if( !map )
		return AVERROR(ENOMEM);
	for( i = 0; i < ctx->nb_streams; i++ ) {
		const AVCodecParameters *par = ctx->streams[i]->codecpar;
		int ordinal = 0, target = -1;
		map[i] = -1;
		if( !is_media( par->codec_type ) )
			continue;
		if( par->codec_type == AVMEDIA_TYPE_VIDEO ) {
			if( video_seen++ )
				continue;
		} else {
			for( j = 0; j < i; j++ )
				ordinal += ctx->streams[j]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
		}
		for( j = 0; j < f->main->nb_streams; j++ ) {
			const AVCodecParameters *m = f->main->streams[j]->codecpar;
			if( m->codec_type != par->codec_type )
				continue;
			if( par->codec_type == AVMEDIA_TYPE_VIDEO || !ordinal-- ) {
				target = j;
				break;
			}
		}
		if( target >= 0 && f->main->streams[target]->codecpar->codec_id != par->codec_id && ctx != f->main ) {
			av_free( map );
			return AVERROR_INVALIDDATA;
		}
		map[i] = target;
	}
	av_freep( &f->map );
	f->map = map;
	f->nb_map = ctx->nb_streams;
	return 0;
}

static void close_ctx( ADAPTIVE_FETCH *f )
{
	if( f->ctx && f->ctx != f->main ) {
		AVFormatContext *ctx = f->ctx;
		avformat_close_input( &ctx );
		feed_free( f->feed );
	}
	f->ctx = NULL;
	f->feed = NULL;
}

// A demuxer that cannot be used: the quality is dropped, and the stream restarts at the
// segment it began with.
static void drop_rung( ADAPTIVE_FETCH *f, int rung, int64_t start_ms, int64_t seq, int part )
{
	pthread_mutex_lock( &f->mutex );
	f->rungs[rung].unusable = 1;
	if( f->rung == rung ) {
		int k = usable_below( f, rung );
		f->rung = k >= 0 ? k : f->rung;
	}
	while( f->head ) {
		Entry *e = f->head;
		f->head = e->next;
		entry_free( e );
	}
	f->tail = NULL;
	f->queued_ms = 0;
	f->queued_bytes = 0;
	f->next_ms = start_ms;
	f->next_seq = seq;
	f->next_part = part > 0 ? part : 0;
	f->eos = 0;
	f->generation++;
	FLAG_SET( f->cancel, 1 );
	pthread_cond_broadcast( &f->cond );
	pthread_mutex_unlock( &f->mutex );
}

// Opens the demuxer of the segments at the head of the queue. *fmt is the context to use for
// the first one.
static int open_demuxer( ADAPTIVE_FETCH *f, AVFormatContext **fmt, AVDictionary **options )
{
	AVDictionary *local = NULL;
	AVDictionary **opts = options ? options : &local;
	AVFormatContext *ctx = fmt && *fmt ? *fmt : NULL;
	Feed *fd;
	uint8_t *buffer;
	int ret, rung;
	const AVInputFormat *iformat = f->main ? f->main->iformat : NULL;

	ret = wait_head( f );
	if( ret < 0 )
		return ret;
	rung = f->head->rung;
	pthread_mutex_unlock( &f->mutex );

	fd = av_mallocz( sizeof(*fd) );
	buffer = av_malloc( 32768 );
	if( !fd || !buffer ) {
		av_free( fd );
		av_free( buffer );
		return AVERROR(ENOMEM);
	}
	fd->f = f;
	fd->rung = rung;
	fd->io = avio_alloc_context( buffer, 32768, 0, fd, feed_read, NULL, NULL );
	if( !fd->io ) {
		av_free( buffer );
		av_free( fd );
		return AVERROR(ENOMEM);
	}
	if( !ctx )
		ctx = avformat_alloc_context();
	if( !ctx ) {
		feed_free( fd );
		return AVERROR(ENOMEM);
	}
	if( f->main )
		ctx->interrupt_callback = f->main->interrupt_callback;
	ctx->pb = fd->io;
	ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
	// all demuxers must give timestamps of the same timeline
	av_dict_set( opts, "avoid_negative_ts", "disabled", 0 );
	if( f->main ) {
		// the first demuxer is probed by the caller, the others only as much as they need
		av_dict_set( opts, "probesize", "400000", 0 );
		av_dict_set( opts, "analyzeduration", "400000", 0 );
	}
	ret = avformat_open_input( &ctx, "", iformat, opts );
	av_dict_free( &local );
	if( ret >= 0 && f->main ) {
		ret = avformat_find_stream_info( ctx, NULL );
		if( ret < 0 )
			avformat_close_input( &ctx );
	}
	if( ret < 0 ) {
		// avformat_open_input() freed ctx
		if( fmt )
			*fmt = NULL;
		if( f->main && ret != AVERROR_EXIT && ret != AVERROR_EOF ) {
			drop_rung( f, rung, fd->first_start_ms, fd->first_seq, fd->first_part );
			ret = AVERROR(EAGAIN);
		}
		feed_free( fd );
		return ret;
	}
	if( !f->main ) {
		f->main = ctx;
		f->main_feed = fd;
		f->opened_first = 1;
		f->params_sent = 1;
	} else {
		ret = build_map( f, ctx );
		if( ret < 0 ) {
			avformat_close_input( &ctx );
			drop_rung( f, rung, fd->first_start_ms, fd->first_seq, fd->first_part );
			feed_free( fd );
			return AVERROR(EAGAIN);
		}
		f->params_sent = 0;
	}
	if( fmt )
		*fmt = ctx;
	f->ctx = ctx;
	f->feed = fd;
	if( ctx == f->main ) {
		// identity map
		int i;
		av_freep( &f->map );
		f->map = av_malloc_array( ctx->nb_streams ? ctx->nb_streams : 1, sizeof(int) );
		if( !f->map )
			return AVERROR(ENOMEM);
		for( i = 0; i < (int)ctx->nb_streams; i++ )
			f->map[i] = i;
		f->nb_map = ctx->nb_streams;
	}
	return 0;
}

int adaptive_fetch_open_input( ADAPTIVE_FETCH *f, AVFormatContext **fmt, AVDictionary **options )
{
	return open_demuxer( f, fmt, options );
}

static int read_one( ADAPTIVE_FETCH *f, AVPacket *packet )
{
	for( ;; ) {
		int ret;

		if( !f->ctx ) {
			ret = open_demuxer( f, NULL, NULL );
			if( ret == AVERROR(EAGAIN) )
				continue;
			if( ret < 0 )
				return ret;
		}
		if( f->ctx->pb && f->ctx->pb->error == AVERROR_EXIT ) {
			f->ctx->pb->error = 0;
			f->ctx->pb->eof_reached = 0;
		}
		ret = av_read_frame( f->ctx, packet );
		if( ret >= 0 ) {
			AVFormatContext *ctx = f->ctx;
			int index = packet->stream_index, target = index < f->nb_map ? f->map[index] : -1;
			if( target < 0 || ((packet->flags & AV_PKT_FLAG_CORRUPT) && ctx->pb && ctx->pb->eof_reached) ) {
				// (a frame that the end of a segment given up on cut short is no use)
				av_packet_unref( packet );
				continue;
			}
			if( ctx != f->main )
				av_packet_rescale_ts( packet, ctx->streams[index]->time_base, f->main->streams[target]->time_base );
			if( !f->params_sent && ctx->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
					(packet->flags & AV_PKT_FLAG_KEY) ) {
				hls_add_parameter_sets( ctx->streams[index]->codecpar, packet );
				f->params_sent = 1;
			}
			if( ctx->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && (packet->flags & AV_PKT_FLAG_KEY) )
				add_video_params( ctx->streams[index]->codecpar, packet );
			packet->stream_index = target;
			return 0;
		}
		if( ret == AVERROR_EOF && f->feed && f->feed->boundary ) {
			close_ctx( f );
			continue;
		}
		return ret;
	}
}

static int64_t packet_us( ADAPTIVE_FETCH *f, const AVPacket *p )
{
	int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
	if( ts == AV_NOPTS_VALUE )
		return AV_NOPTS_VALUE;
	return av_rescale_q( ts, f->main->streams[p->stream_index]->time_base, AV_TIME_BASE_Q );
}

static void free_packets( AVPacket ***list, int *count )
{
	int i;
	for( i = 0; i < *count; i++ )
		av_packet_free( &(*list)[i] );
	av_freep( list );
	*count = 0;
}

static void clear_seek( ADAPTIVE_FETCH *f )
{
	free_packets( &f->held, &f->nb_held );
	f->cap_held = 0;
	free_packets( &f->out, &f->nb_out );
	f->out_pos = 0;
	f->seek_us = AV_NOPTS_VALUE;
}

// The seek is over: what was collected from the key frame on is handed out, then last, if any.
static int finish_seek( ADAPTIVE_FETCH *f, AVPacket *last )
{
	int i, first = f->start_idx >= 0 ? f->start_idx : 0;
	AVPacket **out = av_calloc( f->nb_held - first + 1, sizeof(*out) );
	int n = 0;

	if( !out )
		return AVERROR(ENOMEM);
	for( i = 0; i < f->nb_held; i++ ) {
		AVPacket *p = f->held[i];
		if( i >= first ) {
			int64_t us = packet_us( f, p );
			int audio = f->main->streams[p->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
			if( !(audio && f->start_idx >= 0 && us != AV_NOPTS_VALUE && us < f->start_us) )
				out[n++] = p, p = NULL;
		}
		av_packet_free( &p );
	}
	av_freep( &f->held );
	f->nb_held = f->cap_held = 0;
	if( last ) {
		AVPacket *copy = av_packet_alloc();
		if( !copy ) {
			free_packets( &out, &n );
			return AVERROR(ENOMEM);
		}
		av_packet_move_ref( copy, last );
		out[n++] = copy;
	}
	f->out = out;
	f->nb_out = n;
	f->out_pos = 0;
	f->seek_us = AV_NOPTS_VALUE;
	return 0;
}

int adaptive_fetch_read( ADAPTIVE_FETCH *f, AVPacket *packet )
{
	int video = -1;
	unsigned i;

	for( ;; ) {
		int ret;
		int64_t us;

		if( f->out_pos < f->nb_out ) {
			AVPacket *p = f->out[f->out_pos];
			av_packet_move_ref( packet, p );
			av_packet_free( &f->out[f->out_pos++] );
			if( f->out_pos == f->nb_out ) {
				av_freep( &f->out );
				f->nb_out = f->out_pos = 0;
			}
			return 0;
		}
		ret = read_one( f, packet );
		if( f->seek_us == AV_NOPTS_VALUE )
			return ret;
		if( ret < 0 ) {
			if( ret == AVERROR_EXIT )
				return ret;
			if( finish_seek( f, NULL ) < 0 || !f->nb_out )
				return ret;
			continue;
		}
		for( i = 0; i < f->main->nb_streams && video < 0; i++ ) {
			if( f->main->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO )
				video = i;
		}
		us = packet_us( f, packet );
		if( packet->stream_index == video && us != AV_NOPTS_VALUE ) {
			if( us > f->seek_us ) {
				ret = finish_seek( f, packet );
				if( ret < 0 )
					return ret;
				continue;
			}
			if( packet->flags & AV_PKT_FLAG_KEY ) {
				f->start_idx = f->nb_held;
				f->start_us = us;
			}
		}
		if( f->nb_held == f->cap_held ) {
			int cap = f->cap_held ? f->cap_held * 2 : 1024;
			AVPacket **list;
			if( cap > 60000 ) {
				ret = finish_seek( f, packet );
				if( ret < 0 )
					return ret;
				continue;
			}
			list = av_realloc_array( f->held, cap, sizeof(*list) );
			if( !list )
				return AVERROR(ENOMEM);
			f->held = list;
			f->cap_held = cap;
		}
		f->held[f->nb_held] = av_packet_alloc();
		if( !f->held[f->nb_held] )
			return AVERROR(ENOMEM);
		av_packet_move_ref( f->held[f->nb_held++], packet );
	}
}

int adaptive_fetch_seek( ADAPTIVE_FETCH *f, int64_t ts_us )
{
	int64_t position_ms = (ts_us - (f->main && f->main->start_time != AV_NOPTS_VALUE ? f->main->start_time : 0)) / 1000
		+ f->first_ms;
	unsigned k;
	int has_video = 0;

	const HLS_MEDIA *media;
	int64_t start = f->first_ms;
	int i;

	if( f->live )
		return AVERROR(ENOSYS);
	if( position_ms < 0 )
		position_ms = 0;
	close_ctx( f );
	clear_seek( f );
	for( k = 0; f->main && k < f->main->nb_streams; k++ )
		has_video |= f->main->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
	if( has_video ) {
		f->seek_us = ts_us;
		f->start_idx = -1;
	}
	if( f->main_feed ) {
		entry_free( f->main_feed->cur );
		f->main_feed->cur = NULL;
		f->main_feed->boundary = 0;
	}
	pthread_mutex_lock( &f->mutex );
	media = f->rungs[f->ref_rung].media;
	for( i = 0; i < media->nb_segments; i++ ) {
		if( media->segments[i].time_ms > position_ms )
			break;
		start = media->segments[i].time_ms;
	}
	while( f->head ) {
		Entry *e = f->head;
		f->head = e->next;
		entry_free( e );
	}
	f->tail = NULL;
	f->queued_ms = 0;
	f->queued_bytes = 0;
	f->next_ms = start;
	f->eos = 0;
	f->error = 0;
	f->generation++;
	FLAG_SET( f->cancel, 1 );
	pthread_cond_broadcast( &f->cond );
	pthread_mutex_unlock( &f->mutex );
	return 0;
}

// ---------------------------------------------------------------- open, close, info

int64_t adaptive_fetch_duration_ms( const ADAPTIVE_FETCH *f )
{
	return f->live ? 0 : f->total_ms;
}

int adaptive_fetch_is_live( const ADAPTIVE_FETCH *f )
{
	return f->live;
}

int adaptive_fetch_switches( const ADAPTIVE_FETCH *f )
{
	return f->switches;
}

int adaptive_fetch_qualities( const ADAPTIVE_FETCH *f, HLS_QUALITY *out, int max )
{
	return f->audio ? 0 : hls_master_qualities( f->master, out, max );
}

void adaptive_fetch_quality( const ADAPTIVE_FETCH *f, int *height, int64_t *bandwidth )
{
	int r = f->feed ? f->feed->rung : f->ref_rung;
	*height = f->rungs[r].height;
	*bandwidth = f->rungs[r].bandwidth;
}


void adaptive_fetch_close( ADAPTIVE_FETCH **pf );

static ADAPTIVE_FETCH *fail( ADAPTIVE_FETCH *f, const char **why_not, const char *why )
{
	if( why_not )
		*why_not = why;
	adaptive_fetch_close( &f );
	return NULL;
}

static ADAPTIVE_FETCH *fetch_alloc( const ADAPTIVE_FETCH_PARAMS *params )
{
	ADAPTIVE_FETCH *f = av_mallocz( sizeof(*f) );

	if( !f )
		return NULL;
	f->params = *params;
	f->seek_us = AV_NOPTS_VALUE;
	f->source.start_ms = -1;
	f->source.start_seq = -1;
	f->first_seq_live = -1;
	f->min_rungs = 2;
	av_dict_copy( &f->http, params->http, 0 );
	pthread_mutex_init( &f->mutex, NULL );
	pthread_cond_init( &f->cond, NULL );
	f->fast.half_life = 3;
	f->slow.half_life = 8;
	return f;
}

// The qualities are known: loads the first playlist and starts downloading.
static ADAPTIVE_FETCH *fetch_start( ADAPTIVE_FETCH *f, int max_height, const char **why_not )
{
	const HLS_MEDIA *media;
	int ret;

	if( build_ladder( f, max_height ) < 0 )
		return fail( f, why_not, f->min_rungs > 1 ? "fewer than two usable qualities" : "no usable track" );
	ret = load_media( f, f->rung, 0 );
	if( ret == AVERROR_PATCHWELCOME )
		return fail( f, why_not, "encrypted, discontinuities or several initialization sections" );
	if( ret < 0 )
		return fail( f, why_not, "error" );
	f->ref_rung = f->rung;
	media = f->rungs[f->rung].media;
	if( !media->nb_segments )
		return fail( f, why_not, "no segments" );
	f->live = !media->ended;
	f->total_ms = media->total_ms;
	f->first_ms = media->segments[0].time_ms;
	f->next_ms = f->first_ms;
	f->up_buffer_ms = UP_BUFFER_MS;
	f->probe_backoff_ms = PROBE_BACKOFF_MS;
	if( f->live && media->part_target_ms > 0 && !f->has_source ) {
		// low latency HLS: parts are downloaded as they appear
		int64_t seq;
		int part, is_part;
		HLS_SEGMENT unit;

		f->ll = 1;
		f->ll_block = media->can_block_reload;
		f->ll_hint = media->can_block_reload;
		f->ll_skip = media->can_block_reload && media->can_skip_until_ms >= 6 * media->target_ms;
		ll_start( media, f->source.start_ms, &seq, &part );
		f->next_seq = seq;
		f->next_part = part;
		f->positioned = 1;
		if( ll_find( media, &seq, &part, &unit, &is_part ) == 0 )
			f->first_ms = unit.time_ms;
		f->up_buffer_ms = ll_hold_ms( media ) > LL_MIN_UP_BUFFER_MS ? ll_hold_ms( media ) : LL_MIN_UP_BUFFER_MS;
		if( f->up_buffer_ms > UP_BUFFER_MS )
			f->up_buffer_ms = UP_BUFFER_MS;
	} else if( f->live && media->progressive ) {
		int k = live_start_index( media, &f->source );
		f->next_seq = media->segments[k].seq;
		f->positioned = 1;
		f->first_ms = media->segments[k].time_ms;
		f->up_buffer_ms = media->latency_ms < LL_MIN_UP_BUFFER_MS ? media->latency_ms : LL_MIN_UP_BUFFER_MS;
	} else if( f->live ) {
		// the position is fixed now so that another track can start at the same place
		int k = live_start_index( media, &f->source );
		f->next_seq = media->segments[k].seq;
		f->positioned = 1;
		f->first_ms = media->segments[k].time_ms;
		f->first_seq_live = media->segments[k].seq;
		f->first_duration_ms = media->segments[k].duration_ms;
	}
	f->last_switch = now_ms();
	f->up_wait = UP_WAIT_MS;
	logf_( AV_LOG_INFO, "Adaptive fetch: %d %s, starting at %dp %lld bit/s, %s\n", f->nb_rungs,
		f->audio ? "audio qualities" : "qualities", f->rungs[f->rung].height,
		(long long)f->rungs[f->rung].bandwidth, f->ll ? "low latency live" : f->live ? "live" : "on demand" );
	if( apthread_create( &f->thread, NULL, download_thread, f, "adaptive fetch" ) )
		return fail( f, why_not, "error" );
	f->thread_started = 1;
	return f;
}

ADAPTIVE_FETCH *adaptive_fetch_open( const char *url, const ADAPTIVE_FETCH_PARAMS *params, const char **why_not )
{
	ADAPTIVE_FETCH *f = fetch_alloc( params );
	uint8_t *text;
	size_t size;
	char *final_url = NULL;
	int kind;

	if( !f )
		return NULL;
	f->own_master = 1;
	if( av_strncasecmp( url, "http://", 7 ) && av_strncasecmp( url, "https://", 8 ) )
		return fail( f, why_not, "not an http URL" );
	text = fetch_small( f, url, MAX_PLAYLIST_BYTES, &size, &final_url );
	if( !text )
		return fail( f, why_not, "error" );
	kind = hls_playlist_kind( (char *)text );
	if( kind != 0 ) {
		av_free( text );
		free( final_url );
		return fail( f, why_not, kind == 1 ? "media playlist" : "not a master playlist" );
	}
	f->master = hls_parse_master( (char *)text, final_url ? final_url : url );
	av_free( text );
	free( final_url );
	if( !f->master )
		return fail( f, why_not, "error" );
	if( f->master->separate_audio )
		return fail( f, why_not, "separate audio playlists" );
	return fetch_start( f, params->max_height, why_not );
}

ADAPTIVE_FETCH *adaptive_fetch_open_source( const ADAPTIVE_FETCH_SOURCE *source, const ADAPTIVE_FETCH_PARAMS *params, const char **why_not )
{
	ADAPTIVE_FETCH *f = fetch_alloc( params );

	if( !f )
		return NULL;
	f->source = *source;
	f->has_source = 1;
	f->master = source->master;
	f->audio = source->audio;
	if( f->audio )
		f->min_rungs = 1;
	return fetch_start( f, params->max_height, why_not );
}

int64_t adaptive_fetch_start_ms( const ADAPTIVE_FETCH *f )
{
	return f->first_ms;
}

int64_t adaptive_fetch_start_seq( const ADAPTIVE_FETCH *f, int *duration_ms )
{
	if( duration_ms )
		*duration_ms = f->first_duration_ms;
	return f->first_seq_live;
}

void adaptive_fetch_close( ADAPTIVE_FETCH **pf )
{
	ADAPTIVE_FETCH *f = *pf;
	int i;

	if( !f )
		return;
	*pf = NULL;
	pthread_mutex_lock( &f->mutex );
	FLAG_SET( f->stop, 1 );
	FLAG_SET( f->cancel, 1 );
	pthread_cond_broadcast( &f->cond );
	pthread_mutex_unlock( &f->mutex );
	if( f->thread_started )
		apthread_join( f->thread, NULL );
	close_ctx( f );
	clear_seek( f );
	// the first demuxer is closed by whoever opened it, before this
	feed_free( f->main_feed );
	while( f->head ) {
		Entry *e = f->head;
		f->head = e->next;
		entry_free( e );
	}
	for( i = 0; i < f->nb_rungs; i++ ) {
		hls_media_free( f->rungs[i].media );
		av_free( f->rungs[i].init );
		free( f->rungs[i].init_url );
	}
	av_free( f->rungs );
	av_free( f->map );
	if( f->own_master )
		hls_master_free( f->master );
	av_dict_free( &f->http );
	pthread_mutex_destroy( &f->mutex );
	pthread_cond_destroy( &f->cond );
	av_free( f );
}

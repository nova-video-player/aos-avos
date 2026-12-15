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

#ifndef HLS_ABR_H
#define HLS_ABR_H

#include <libavformat/avformat.h>

// Adaptive quality for HLS on top of the FFmpeg demuxer, which starts and stops fetching a
// variant when its streams' discard flags change. The player keeps seeing the stream indices
// of the variant it opened: hls_abr_filter() translates those of the other variants.
typedef struct HLS_ABR HLS_ABR;

enum {
	HLS_ABR_DROP,    // not to be played
	HLS_ABR_KEEP,    // queue it
	HLS_ABR_HOLD,    // taken, to be queued later
	HLS_ABR_SPLICE,  // taken, and the new quality takes over: remove the queued video
	                 // frames hls_abr_replaced() reports, then queue what hls_abr_pop() gives
};

// program is the variant being played. It is also the best one that will ever be used.
// Returns NULL when there is no other variant that could replace it seamlessly.
HLS_ABR *hls_abr_open( AVFormatContext *fmt, int program );
void hls_abr_close( HLS_ABR **abr );

// To call on each packet read. May add the decoder's parameter sets to a video key frame.
// *stream receives the index the packet has to be handled as.
int hls_abr_filter( HLS_ABR *abr, AVPacket *packet, int *stream );

// The next held packet, to be queued. Returns 0 when there is none left.
int hls_abr_pop( HLS_ABR *abr, AVPacket *packet, int *stream );

// To call at the end of the input. Returns non zero as for HLS_ABR_SPLICE.
int hls_abr_flush( HLS_ABR *abr );

// Whether a queued video frame is superseded by the new quality: 1 to remove it, 0 to leave it,
// -1 when it is so old that none before it can be. Check the queued frames from the last one
// back, until -1; the first one in the queue may be in use, leave it.
int hls_abr_replaced( const HLS_ABR *abr, const AVPacket *packet );

// To call after reading a packet: read_ms is the time the read took and buffered_ms the
// duration of the video waiting to be decoded.
void hls_abr_update( HLS_ABR *abr, int64_t now_ms, int read_ms, int buffered_ms );

// To call instead when nothing is read because the queues are full.
void hls_abr_wait( HLS_ABR *abr, int64_t now_ms, int buffered_ms );

// To call after a seek, once the queues have been emptied.
void hls_abr_seek( HLS_ABR *abr );

// The variant being played and the one being switched to, or -1.
int hls_abr_program( const HLS_ABR *abr );
int hls_abr_next_program( const HLS_ABR *abr );
int hls_abr_nb_rungs( const HLS_ABR *abr );

#endif

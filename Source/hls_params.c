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

#include "hls_params.h"

#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#include <string.h>

int hls_nal_length_size( const AVCodecParameters *par )
{
	if( par->codec_id == AV_CODEC_ID_H264 && par->extradata_size >= 7 && par->extradata[0] == 1 )
		return (par->extradata[4] & 3) + 1;
	if( par->codec_id == AV_CODEC_ID_HEVC && par->extradata_size >= 23 && par->extradata[0] == 1 )
		return (par->extradata[21] & 3) + 1;
	return 0;
}

static void append_nal( uint8_t **out, const uint8_t *nal, int size, int length_size )
{
	int i;
	for( i = length_size - 1; i >= 0; i-- )
		*(*out)++ = (uint8_t)((uint32_t)size >> (8 * i));
	memcpy( *out, nal, size );
	*out += size;
}

// The parameter sets of avcC or hvcC, as length prefixed NAL units like the packets use.
// Returns their size, or -1 when the record is truncated. out may be NULL to get the size.
static int parameter_sets( const AVCodecParameters *par, int length_size, uint8_t *out )
{
	const uint8_t *p = par->extradata, *end = p + par->extradata_size;
	int hevc = par->codec_id == AV_CODEC_ID_HEVC;
	int arrays, a, total = 0;

	if( hevc ) {
		p += 22;
		arrays = *p++;
	} else {
		p += 5;
		arrays = 2;  // SPS then PPS
	}
	for( a = 0; a < arrays; a++ ) {
		int count, i;
		if( hevc ) {
			if( end - p < 3 )
				return -1;
			count = p[1] << 8 | p[2];
			p += 3;
		} else {
			if( end - p < 1 )
				return -1;
			count = a ? *p++ : *p++ & 0x1f;
		}
		for( i = 0; i < count; i++ ) {
			int size;
			if( end - p < 2 )
				return -1;
			size = p[0] << 8 | p[1];
			p += 2;
			if( end - p < size || (length_size < 4 && size >= 1 << (8 * length_size)) )
				return -1;
			if( out )
				append_nal( &out, p, size, length_size );
			total += length_size + size;
			p += size;
		}
	}
	return total;
}

// Unlike Annex B streams, avcC and hvcC ones carry the parameter sets out of band, where an
// open decoder does not see them.
void hls_add_parameter_sets( const AVCodecParameters *par, AVPacket *packet )
{
	int length_size = hls_nal_length_size( par );
	AVPacket *out;
	int size;

	if( !length_size )
		return;
	size = parameter_sets( par, length_size, NULL );
	if( size <= 0 || packet->size > INT32_MAX - size - AV_INPUT_BUFFER_PADDING_SIZE )
		return;
	out = av_packet_alloc();
	if( out && !av_new_packet( out, size + packet->size ) && !av_packet_copy_props( out, packet ) ) {
		parameter_sets( par, length_size, out->data );
		memcpy( out->data + size, packet->data, packet->size );
		av_packet_unref( packet );
		av_packet_move_ref( packet, out );
	}
	av_packet_free( &out );
}


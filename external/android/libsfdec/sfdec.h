/*
 * Copyright 2017 Archos SA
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

#ifndef _SFDEC_H
#define _SFDEC_H

#include <unistd.h>
#include <stdint.h>

#if __cplusplus
extern "C" {
#endif

typedef struct sfdec sfdec_t;
typedef struct sfbuf sfbuf_t;

typedef enum sfdec_type {
	SFDEC_TYPE_UNKNOWN = 0,
	/* Value 1 is reserved for the removed OMXCODEC implementation. */
	SFDEC_TYPE_MEDIACODEC = 2,
} sfdec_type_t;

typedef enum sfdec_codec_type {
	SFDEC_VIDEO_UNKNOWN,
	SFDEC_VIDEO_VP8,
	SFDEC_VIDEO_VP9,
	SFDEC_VIDEO_AVC,
	SFDEC_VIDEO_AV1,
	SFDEC_VIDEO_HEVC,
	SFDEC_VIDEO_DOLBY_VISION,
	SFDEC_VIDEO_MPEG4,
	SFDEC_VIDEO_H263,
	SFDEC_VIDEO_MPEG2,
	SFDEC_VIDEO_WMV,
	SFDEC_VIDEO_VC1,
	SFDEC_VIDEO_RAW,
	SFDEC_AUDIO_MP3,
	SFDEC_AUDIO_AAC,
	SFDEC_AUDIO_AC3,
	SFDEC_AUDIO_EAC3,
	SFDEC_AUDIO_DTS,
	SFDEC_AUDIO_DTS_HD,
	SFDEC_AUDIO_TRUEHD,
	SFDEC_AUDIO_OPUS
} sfdec_codec_t;

typedef enum sfdec_flags {
	SFDEC_FLAG_SWDEC = 0x01,
	/* Dolby Vision single-layer stream on its base codec: reshape on the GPU
	 * (sfdec_dovi_frame) when the device supports it. */
	SFDEC_FLAG_DOVI_RESHAPE = 0x02,
	/* With SFDEC_FLAG_DOVI_RESHAPE: the display has no HDR, tone map to SDR. */
	SFDEC_FLAG_DOVI_SDR = 0x04,
	/* Neither flag set: use the device-specific adaptive playback policy. */
	SFDEC_FLAG_ADAPTIVE_ON = 0x08,
	SFDEC_FLAG_ADAPTIVE_OFF = 0x10,
} sfdec_flags_t;

enum {
	SFDEC_READ_INVALID = 0,
	SFDEC_READ_BUF  = 0x01,
	SFDEC_READ_SIZE = 0x02,
	SFDEC_READ_EOS  = 0x04
};

typedef struct sfdec_read_out {
	int flag;
	struct {
		int64_t time_us;
		sfbuf_t *sfbuf;
	  uint8_t * out;
		int32_t out_size;
	} buf;
	int32_t channels;
	int32_t samplesPerSec;
	int32_t bitRate;
	int32_t channelMask;
	int32_t pcmEncoding;
	struct {
		int32_t width;
		int32_t height;
		int32_t interlaced;
	} size;
} sfdec_read_out_t;

sfdec_t*	sfdec_new(sfdec_type_t type,
		    sfdec_codec_t codec,
		    sfdec_flags_t flags,
		    int *width, int *height, int rotation,
		    int64_t duration_us, int input_size,
		    void *surface_handle,
		    void *extradata, size_t extradata_size,
		    int *pts_reorder, const char* codec_name, int video_frame_rate_den, int video_frame_rate_num,
		    int color_primaries, int color_trc, int color_space, int color_range,
    const void *hdr_static_info, size_t hdr_static_info_size, int dovi_profile);

void		sfdec_delete(sfdec_t *sfdec);
int		sfdec_start(sfdec_t *);
int		sfdec_stop(sfdec_t *);
ssize_t		sfdec_send_input(sfdec_t *sfdec, void *data, size_t size, int64_t time_us, int is_sync_frame, int wait);
/* Nonblocking EOS submission: 1 accepted, 0 retry, -1 failure. */
int		sfdec_send_eos(sfdec_t *sfdec);
int		sfdec_flush(sfdec_t *sfdec);
int		sfdec_stop_input(sfdec_t *sfdec);
int		sfdec_read(sfdec_t *sfdec, int64_t seek, sfdec_read_out_t *read_out);
int		sfdec_buf_render(sfdec_t *sfdec, sfbuf_t *sfbuf, int render, int asap, int64_t render_ts_ns);
int		sfdec_buf_release(sfdec_t *sfdec, sfbuf_t *sfbuf);
int		sfdec_buf_discard(sfdec_t *sfdec, sfbuf_t *sfbuf);
int		sfdec_reset_ts(sfdec_t *sfdec);
int sfdec_set_playback_speed(sfdec_t *sfdec, int den, int num);
int sfdec_pause(sfdec_t *sfdec);
int sfdec_resume(sfdec_t *sfdec);
int sfdec_seek_reset(sfdec_t *sfdec);
/* 0 without GPU reshaping, else its output: SFDEC_DOVI_PQ or SFDEC_DOVI_SDR
 * (requested, or the fallback of a display path without BT.2020 PQ). */
enum { SFDEC_DOVI_PQ = 1, SFDEC_DOVI_SDR = 2 };
int sfdec_dovi_active(sfdec_t *sfdec);
/* Reshaping parameters (VIDEO_DOVI_RESHAPE) of the access unit sent with this
 * timestamp; -1 when GPU reshaping is not active. */
int sfdec_dovi_frame(sfdec_t *sfdec, int64_t time_us, const void *params, size_t size);

#if __cplusplus
}
#endif

#endif

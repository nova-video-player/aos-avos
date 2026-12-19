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

#ifndef HLS_PARAMS_H
#define HLS_PARAMS_H

#include <libavcodec/avcodec.h>

// Size in bytes of the NAL unit length prefix of an avcC or hvcC stream, 0 for Annex B.
int  hls_nal_length_size( const AVCodecParameters *par );

// Puts the parameter sets of avcC or hvcC extradata in front of a key frame packet, so that an
// open decoder learns of a change of variant. Does nothing for Annex B streams.
void hls_add_parameter_sets( const AVCodecParameters *par, AVPacket *packet );

#endif

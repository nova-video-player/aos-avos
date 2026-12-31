# Adaptive network streams (HLS, DASH, Smooth Streaming)

This document describes how the engine plays adaptive streams from the network: where it plugs into
the stream parser, what it reports to the app, which options the app can give, and how the manifest
subtitles reach the subtitle pipeline.

## Where it plugs in

`stream_parser_ffmpeg.c` `_open()` first tries `_open_adaptive_fetch()`. The segment fetcher plays:

- HLS master playlists in automatic quality (also a chosen audio language),
- DASH manifests (`.mpd`), and
- Smooth Streaming manifests (`.ism/Manifest`).
  H.264 or HEVC video (`H264`, `AVC1`, `HVC1`, `HEV1`) and AAC, in fragmented MP4 with 4 byte NAL lengths, not
  encrypted. The initialization segment is built in `smooth.c` from `CodecPrivateData` (`avcC`, or `hvcC` from the
  VPS, SPS and PPS). E-AC-3, VC-1 and WMA are refused.

Everything else (a media playlist without a master, encrypted segments, discontinuities, a quality
chosen by the user on plain HLS, other DASH manifests) stays with
FFmpeg's demuxers, with no adaptive switching. The reason is logged: `FFMPEG: segment fetcher not
used: <why>`. The fetcher can be turned off with the debug parameter `ffhf`.

| File | Role |
|---|---|
| `adaptive_fetch.c`, `hls_playlist.c`, `hls_params.c` | The fetcher: playlists, a download thread that queues complete segments, measuring, quality switching, live and low latency reloading, seeking. Also gives FFmpeg a custom input (`adaptive_fetch_open_input`) that reads the queued segments. |
| `stream_manifest.c` | The common description of a manifest (qualities, segments, live, audio and subtitle lists), and the HLS master with separate audio. |
| `dash.c`, `smooth.c`, `xml_tree.c` | DASH and Smooth manifests, read with libxml2 into a small tree. |
| `adaptive_stream.c` | One stream made of two fetchers (video qualities and the chosen audio), read by packet time, and the entry points the parser calls. |
| `manifest_subtitles.c`, `sub_text.c` | The subtitle tracks of a manifest, and the conversion of WebVTT cue text to ASS (see below). |

## Separate audio

A master playlist with audio renditions, DASH audio sets and Smooth audio streams are played by two
fetchers (`adaptive_stream.c`): one for the video qualities, one for the audio language (one quality), read as
one stream by packet time. A live stream starts the audio where the video starts: for
DASH at the same time, for HLS with the segment of the same media sequence number
(`STREAM_MANIFEST.sequence_aligned`; the fetcher uses it when the audio playlist has that segment and it is
about as long, else the audio starts near its own live edge).

### Switching the audio while playing

The audio choices that are encoded like the one played (`STREAM_AUDIO_CHOICE.compatible`: HLS the same group,
DASH the same codecs, sampling rate and channels) are listed by the parser as audio streams, with the language
and name of the manifest, so the audio menu of the app shows them as any other tracks and `setAudioTrack` is
the way to switch. The parser tells the fetcher which stream it plays (`_sync_audio_choice()`, before a read or a
seek); `switch_audio()` opens the manifest again with that `audio_track` (the audio of a manifest is chosen when it
is opened), starts a new audio fetcher at the position of the player and drops the old one. Seekable streams are
then seeked a second back by the engine (`stream_parser_set_audio_stream`), live streams are not, which is why the
position is given. The audio that was announced has to be what comes (codec, rate, channels), else the old audio
goes on under the new name and a warning is logged. The other choices (another group or codec) are reported as
`AUDIO_ALTERNATIVE` and need the stream to be opened again with `extra_audio_track`. Smooth Streaming lists one
audio stream only.

## Qualities with another size or profile

Every quality has its own demuxer; its first key frame gets its parameter sets in front (`hls_add_parameter_sets()`).
The key frames of the video also carry the codec extradata of their quality (`AV_PKT_DATA_NEW_EXTRADATA`) and its
size (the `adaptive_video_size` entry of `AV_PKT_DATA_STRINGS_METADATA`, `add_video_params()` in `adaptive_fetch.c`).
The parser compares them with what it gave the engine (`_adaptive_video_changed()` in `stream_parser_ffmpeg.c`).
When the size or the profile and level differ (H.264 and HEVC), it sets `STREAM_CDATA.changed` and `video_reopen`
for that key frame, and `_video_props_changed()` in `stream_video.c` closes the video decoder and opens it again
with the new size and avcC or hvcC (`_video_set_framing()`, the code that does this when a stream is opened).
Qualities with the same size and profile are left to the parameter sets in the packets. The packets are converted
with the NAL length of the first quality, so a quality with another length field is not supported. The `ffrc` debug
parameter set to 0 turns this off.

## Several DASH periods

An on demand DASH presentation with several periods is played as one timeline (`generate()` in `dash.c`) when the
periods are alike: every period has each quality that is played (same representation id, same codecs and size),
the time scale of the manifest is the one in the `mdhd` of the media, and the initialization segment is the same
bytes in every period (the demuxer of a quality gets the one of the first period). This is checked when the
manifest is opened, per quality; qualities that do not fit are left out, and if none is left (or the stream is
live) the stream goes to the fallback. The segments of a later period are shifted in time by where the period
starts, are numbered on, and have `HLS_SEGMENT.ts_shift` set: `dash_filter()` adds it to the `tfdt` of their
fragments (`presentationTimeOffset` of the periods is taken into account). Periods with other encodings (ad
breaks) are not joined: a demuxer is made for each quality, not for each period. Subtitles of such a manifest are not read.

## What the engine reports to the app

The qualities and the audio languages of the manifest go to the app with the other track metadata:
`_stream_choices()` fills `AV_PROPERTIES` (`variants`/`variant[]`, `audio_alts`/`audio_alt[]`), and
`avos_mp_fillmetadata()` writes them with the keys of `public/avos_mp_metadata.h`.

| Key | Content |
|---|---|
| `NB_STREAM_VARIANT` (9003) | Number of qualities, best first. |
| `STREAM_VARIANT` (40000) + `i * 4` + field | Field 0 width, 1 height, 2 bandwidth (the `BANDWIDTH` of the manifest, bit/s), 3 codec family (0 unknown, 1 H.264, 2 HEVC). |
| `NB_AUDIO_ALTERNATIVE` (9004) | Number of audio languages that need the stream to be opened again (the others are audio tracks). |
| `AUDIO_ALTERNATIVE` (41000) + `i * 4` + field | Field 0 language (string), 1 name (string), 2 the `extra_audio_track` that plays it (from 1). |

They are only present while the fetcher reads the manifest (so not when FFmpeg's demuxer plays a
fixed quality); the app keeps what it received. The app does not read the manifest itself.

## Options from the app

The app passes them in the extra list of the video source (`extra_*` entries, which are not sent as
HTTP headers):

| Option | Meaning |
|---|---|
| `extra_hls_max_height` | Preferred maximum height in automatic quality (default: 1080, 0 for no limit). |
| `extra_hls_bandwidth`, `extra_hls_height` | Play one quality only: the `BANDWIDTH` (and height) reported above. |
| `extra_audio_track` | The audio language to play, from 1, as `AUDIO_ALTERNATIVE` field 2 says. Chosen when opening. Languages that are encoded like it are switched to while playing, as audio tracks. |

### Credentials

`Authorization`, `Proxy-Authorization` and `Cookie` headers (and `Cookie2`) belong to the server of the stream.
A manifest names segments, keys and subtitles on any host and servers redirect, so these headers are kept apart
from the other options (`Include/http_credentials.h`) and added only to a request whose origin (scheme, host
and port) is the one of the stream URL. Such a request does not follow redirects; if it fails, the file is asked
for once more without them, so a redirect to a CDN works and the CDN never sees them. This covers the
fetcher (manifests, segments, init files, keys, subtitles) and FFmpeg's own opens (one request first to see
that the URL does not redirect). A playlist or manifest that FFmpeg's demuxer has to read itself (the fallback
when the fetcher cannot open a stream) gets none. `User-Agent`, `Referer` and the other headers go everywhere.
A server that redirects to another path of itself and wants the credentials there is not supported.

## Subtitles of a manifest

The subtitle tracks of a manifest (HLS `EXT-X-MEDIA` of type `SUBTITLES` in WebVTT, as a file or as
the segments of an on demand playlist, also fragmented MP4 with `EXT-X-MAP`; DASH text sets that are
a `.vtt` or TTML file, or segments in MP4 `wvtt`/`stpp` or TTML of a static presentation) take the
path of external subtitle files, so everything the user can do with those works for them:

1. `adaptive_stream_subtitles()` lists the tracks with their language.
2. `stream_sub_ext.c` `_materialize_manifest_subtitles()` asks `adaptive_stream_write_subtitle()` to
   write each one as `<video name>.<lang>.vtt` in a directory of its own
   (`.manifest-subs-XXXXXX`, beside the subtitle directory the app gave), on the subtitle discovery worker. Times start
   at the media start (`X-TIMESTAMP-MAP` is applied), TTML and MP4 text become WebVTT.
3. The directory is one more search root of `stream_sub_ext.c`, so the files are found, named,
   selected and delayed like any `.vtt` file, and parsed by `subtitle_vtt.c`.
4. `stream_sub_ext_manifest_cleanup()` removes the directory with the stream. If the app is killed
   before that, the next stream removes the `.manifest-subs-*` directories nobody has written to for
   three days when it makes its own.

`sub_vtt_cue_to_ass()` (`sub_text.c`) is the only converter of WebVTT cue text: `subtitle_vtt.c` calls
it for every cue, from a manifest or a user file. It turns the cue settings (`line`, `position`,
`align`) into `{\an1..9}` and `<b>`, `<i>`, `<u>`, `<c.color>` into `{\b1}`, `{\i1}`, `{\u1}`,
`{\c&HBBGGRR&}` blocks, decodes entities, writes `<v Name>` as `Name: ` and replaces literal braces
by full width ones. TTML colours, which WebVTT has no tag for, are written as ASS blocks that pass
through unchanged. The blocks are override tags, so the user's own subtitle style settings still
apply.

Not read: live manifests, TTML timing with `seq` containers or `smpte` time base, byte range or
`sidx` text segments, non-fragmented MP4 text, Smooth Streaming text that is not TTML.

Smooth Streaming `text` streams with TTML or DFXP (`FourCC`) are read: their fragments are MP4 without an
initialization section, with TTML documents as samples, so `SUB_SOURCE.timescale` tells the writer the time
scale of the fragments (`smooth.c` `smooth_text_sources()`).

## Debugging

- `FFMPEG:` lines in the log tell if the fetcher is used (and why not), and how many qualities and
  audio languages are offered.
- `Adaptive fetch:` lines (FFmpeg log) tell the qualities, the switches and the errors of the fetcher.
- `SUB_EXT:` lines (subtitle debug level) tell which manifest subtitles were written.
- The threads are named `hls fetch` and `manifest sub` in the thread list (`apthread_print_list`).

## Tests

`test/replay/video/` has host tests built with an FFmpeg install (`FFMPEG_PREFIX`):

- `test_hls_playlist.py`: playlist parsing, the quality list reported to the app, ladders.
- `test_stream_manifests.py`: DASH and Smooth manifests (timelines, templates, languages, live, low
  latency) against a local HTTP server.
- `test_adaptive_video_params.py`: what the key frames of two qualities carry (needs an `ffmpeg` with libx264).
- `test_http_credentials.py`: two local servers, the credentials reach the origin only, not a CDN or a redirect target.
- `test_manifest_subtitles.py`: the subtitle readers and the converter to ASS.

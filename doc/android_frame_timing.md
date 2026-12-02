# Android Frame Timing Mode

## Purpose

The current `sfdec2` path always uses the restored platform-timed release engine
(historically named `android_sync=1`). AVOS computes a monotonic presentation
deadline for every decoded frame and passes it to Android `MediaCodec`, while all
media timestamps remain in the time-scaled (`ts`) domain used for audio speed
changes. There is no current runtime `android_sync=0` branch in `sfdec2`.

## Display cadence and audio phase

Java `Player.java` separately requests display-refresh matching when enabled in
settings, using `Surface.setFrameRate()` on supported configurations or selecting
a `Display.Mode` to reduce judder. The result depends on device capabilities,
available modes and user settings; it does not guarantee evenly spaced frames on
every route. Native renderer-offset slewing adjusts video phase against the audio
clock. It must preserve reasonable cadence even when refresh matching is disabled
or unavailable. Neither mechanism measures downstream TV/AVR latency.

The bounded offset update is isolated in `offset_slew_step()` in
`codec_sfdec2.c`. Its per-call policy supplies the fixed rate, whether to derive
the step from the current frame duration, and the existing fallback completion
rule. The renderer still owns target qualification, frame guards, deadbands,
pause/seek handling and completion cleanup. No new persistent state or clock
estimator is introduced by this extraction.

## How the Sink Delegates Pacing (`Source/codec_sfdec2.c`)

- The sink always calls `sfdec_buf_render` with a non‑zero `render_ts_ns`.
- `render_ts_ns` is derived from a single render offset plus user delay:
  `render_ts_ns = f->time * 1e6 + render_offset_ns + effective_av_delay_ns`.
- The render offset is initialized from `_get_render_heard_ts()` when audio time
  exists. That helper prefers an audio-thread `put_time` sample no older than
  100ms and otherwise recomputes `stream_get_heard_audio_ts()`.
- If audio has not started, initialization uses the static anchor delay once and
  reanchors to heard audio when it becomes available.
- The renderer may already have adopted negative PCM heard time before the first
  nonnegative `put_time` initializes scheduler bookkeeping. If it has submitted
  a frame on the current audio epoch, a first-publication correction within 100ms
  preserves that render offset and converges at 1ms per distinct frame. This
  avoids a second startup deadline jump merely because the scheduler anchor was
  still unset. Preview-only output, pending seeks/resumes, speed changes, missing
  anchors and larger discontinuities retain the reset path; passthrough is excluded.
- For reanchor windows, the sink prefers a **fresh** audio-thread
  `put_time` anchor (`venc_put_time`) and falls back to recomputed
  `stream_get_heard_audio_ts()` only when `put_time` is stale. This avoids
  cross-thread heard-time skew at seek/resume boundaries.
- For PCM and mode 1, the offset is **slewed** toward a new target only on
  explicit events (seek/resume/speed/hard discontinuity). Decoded PCM has one
  additional epoch-scoped event: after a bounded pipeline-latency startup seed,
  a direct AudioTimestamp success streak of 10 may enable a single correction.
  That correction moves at 1ms per distinct video frame and stops within an 8ms
  deadband; playback-head fallback cannot trigger it below that timestamp trust
  threshold. Plain 1x PCM requests this phase check even when the measured
  latency differs from the seed by less than 16ms: queue startup can change
  wall/heard phase without changing pipeline latency. The existing 500ms
  latency-change plausibility bound and seek/speed epoch checks still apply.
  Speed clocks retain their latency-delta trigger. This is the same one-shot
  startup correction, not an additional resume sampler or continuous controller.
  Direct mode 2 normally keeps its render offset stable after
  initialization. A newly trusted dynamic
  clock first completes any monotonic heard-time hold while the renderer remains
  on its provisional anchor. Once the dynamic phase is ready, an established
  audio-owned renderer anchor uses fast bounded recovery for corrections within
  about three seconds of 5ms-per-frame repayment for direct passthrough
  (two seconds for AC3 recoding, including the added frame time).
  The tolerance is never below the original 100ms and is capped at 350ms;
  unknown cadence retains 100ms. The first direct Mode 2 cold-start handoff
  has a separate 750ms cap and a four-second budget at the same 5ms per frame.
  This covers the observed 480ms residual at 60fps and 428ms at 30fps without
  a single long deadline jump; at lower frame rates the repayment budget still limits the
  correction. It is available only within five seconds of the first ordinary
  video frame, for the same seek epoch and audio lifecycle. The first clock
  transition consumes it. Pause, seek/flush, output replacement, manual delay,
  or leaving direct Mode 2 cancels it permanently for that decoder instance.
  Preview frames do not arm it. A missing audio-owned anchor or pending seek
  reanchor retains the explicit reanchor path. Recoding and later transitions
  retain the original cap. This does not hold video or bypass audio producer
  gating: qualifying presentation still runs while both streams progress.
  This covers the roughly 175ms eARC and 236ms ARC
  handoff residuals without a single long frame interval. Missing anchors, a pending
  seek reanchor, and corrections outside that budget retain explicit reanchoring.
  Recovery still has a temporary phase error; smoothing does not establish
  physical lipsync or remove the provisional clock's startup uncertainty.
  The smooth handoff preserves the per-frame guard across lookahead retries.
  Later transition and resume corrections remain bounded per frame.
  On a Mode 2 seek, queued preview frames below the armed target are released
  once playback resumes; they cannot consume the audio reanchor. The first
  audio clock publication after target admission establishes the renderer anchor
  under the sink lock, using that publication's wall timestamp. Refill batches
  cannot race the renderer to select a later initial phase.
  The seek's provisional heard clock advances with elapsed time during a bounded
  refill window (one selected pipeline duration plus 750ms for timestamp
  qualification). The extra allowance covers routes whose actual pipeline delay
  exceeds the static estimate; repeated writes do not renew it. Accepted compressed batches
  do not snap it forward during that window. The ordinary fallback frontier
  catch-up remains available afterward; track recreation keeps its existing
  immediate catch-up policy. This does not bypass timestamp qualification.
  A qualified timestamp arriving during an uninterrupted seek refill can measure
  the empty-track seed's error. Direct Mode 2 retains that relative correction
  for later seeks on the same audio lifecycle, codec, rate and selected/fixed
  delay, for at most five minutes. The correction is bounded to 350ms and cannot
  make the seed's effective fixed delay negative or greater than the selected
  pipeline delay. Each measurement uses the uncorrected seed, so repeated seeks
  do not add the correction again. Pauses cancel an in-progress measurement;
  non-seek flushes and recreation invalidate reuse. The seek-owned flush of an
  interrupted compressed unit preserves it, even before the final SEEK arm.
  Manual/debug offsets,
  underruns, clamped or expired refill clocks cannot establish a calibration.
  Before submitting post-seek video on an uncalibrated direct Mode 2 seek,
  sfdec2 waits at most 1500ms for qualified presentation and completion of the
  heard clock's monotonic catch-up. It then adopts that phase once and discards
  queued preroll already overtaken by audio. Until the first successful submission,
  it also checks the final wall-clock deadline immediately before submitting:
  a frame whose entire display interval has elapsed is released without rendering.
  This catches stale preroll even when the heard clock lags the wall anchor;
  ordinary playback keeps its 200ms late-drop threshold. Each wait releases the renderer
  mutex and audio lifecycle lease, and rechecks the queue/epoch on wakeup.
  The seek preview is never held; a reused calibration bypasses qualification.
  Pause, audio replacement or invalid calibration cancels the wait. Timeout
  retains the existing fallback and cannot rearm within the same seek.
  PCM, Mode 1, AC3 recoding and ordinary pause/resume keep their existing paths.
  This trades first-seek latency for avoiding a visible provisional-clock slew;
  it does not promise completion within the harness's default 1000ms startup
  budget. New timestamp evidence remains authoritative if startup differs.
  `mode2_seek_calibration` records distinguish a reused seed from a new measurement;
  this estimates Android-visible startup phase, not external AVR latency.
  The AudioTrack presentation observer retains separate counter origins for
  timestamps and playhead readings within each output generation. A counter
  reset retires the old flush offset for that generation; reaching that old
  numeric value later must not subtract it again. Cached timestamps older than
  the generation's timing reset cannot establish a new counter origin.
  Mode 2 applies at most 5ms per distinct frame during fast recovery and 0.2ms
  during steady tracking. Any remainder carries into a subsequent frame; the
  final step cannot snap through a second step's worth of correction.
- A PCM resume on a backend that preserves queued output keeps the pause-shifted
  renderer anchor until the first accepted write publishes its clock. With an established audio anchor,
  corrections up to 350ms use a slew with an 8ms initial deadband instead of an
  abrupt scheduling jump. Each distinct video frame adjusts the offset by at
  most 10% of its speed-adjusted duration, capped at 4ms (1ms fallback if the
  duration is unavailable). A 201ms correction at 24fps therefore takes about
  51 frames, rather than 201 frames at the cold-start correction rate. The
  correction is still applied, preventing cumulative pause/resume phase error.
  Missing anchors, seek/speed transitions,
  and larger discontinuities retain the hard reset. Ordinary pauses freeze an
  unfinished resume correction. The next resume applies at most two
  speed-adjusted frame intervals (capped at 100ms) of that measured residual;
  backward correction is also capped by the paused duration so the combined
  pause shift cannot move deadlines backward. The target and renderer offset
  then receive the same pause shift, and the remaining correction keeps its
  per-frame limit until the fresh post-resume clock updates the target. This
  prevents rapid taps from repeatedly cancelling convergence and accumulating
  enough error to trigger the 350ms hard reset. The retained correction is
  invalidated by an output-generation, seek-epoch, speed-mapping or manual-delay
  change. Cold-start corrections still reset on pause. Passthrough resume
  policy is unchanged.
- Plain 1x PCM without a speed/presentation clock qualifies its resume target
  before starting that slew. A first accepted write can precede a queue restart
  stall, so it is not a settled heard-clock reference. Both wall and accepted
  media time must span a 250ms refill window, then another 250ms measurement
  window. The latter's minimum wall-minus-heard value selects the full-queue
  reference without following individual write bursts. Until then, the shifted
  renderer anchor and any previously measured residual correction remain in use.
  Insufficient progress for two seconds abandons the observation without moving
  the anchor. Pause, seek, reanchor, output/manual-delay changes and speed-clock
  transitions discard the observation. This replaces the legacy single-sample
  resume target; it does not continuously steer playback or change passthrough,
  PlaybackParams, atempo/Sonic clocks, or the per-frame correction limit.
- At 1x, retained-output PCM resume also follows subsequent changes in the
  calibrated mixer-playhead latency used by the atempo/Sonic ledger. Calibration
  and heard time are published as a pair. After the initial resume slew finishes,
  a latency change exceeding 8ms shifts its target by that change alone, with the
  same per-frame limit; ordinary timestamp/write jitter cannot retarget it.
  Seek, pause, output replacement, manual-delay changes, speed transitions,
  uncalibrated samples and explicit reanchors end this tracking. This does not
  change passthrough, PlaybackParams, or the calibration algorithm itself.
- Manual A/V delay (`s->av_delay`) is also slewed in the render path through
  `effective_av_delay` (bounded per-frame step) so large UI jumps do not create
  a burst of ASAP renders ("fast video" transient).

The video thread limits submission to a 200ms lookahead window and releases a
frame without rendering when it is already more than 200ms late. Frames inside
that window are submitted to MediaCodec with the computed deadline.

`video_render_diag` includes `render_seq`, a render-thread-owned counter advanced
after every successful timed submission, even with diagnostic logging disabled.
It persists across pause, seek and flush and resets with a new decoder instance.
This distinguishes omitted timing records from deadline errors between adjacent
submissions. A successful submission does not prove physical display timing.
On Android these complete records go directly to logcat under the same tag and
debug level, avoiding the shared verbose stdout pipe and its line splitting.
Their embedded submission timestamps remain authoritative; logcat can still lose
records, and sequence gaps remain evidence gaps in the analyzer.

## Frame Snapping and Wall-Clock Mapping (`Source/codec_sfdec2.c`)

`_snap_timestamp_ns()` rounds the frame TS to the nearest frame interval using
the current frame rate and playback speed. Snapping is relative to the first
epoch-valid video frame rather than absolute timestamp zero, so a legitimate
stream phase offset cannot alias millisecond-quantized timestamps into duplicate
or skipped presentation deadlines. The phase origin is reset for codec open,
flush, seek, and seek-epoch changes. The sink then adds `render_offset_ns` and
the effective user video delay. `sfdec_buf_render()` forwards the resulting
non-zero `render_ts_ns` to MediaCodec for timed release.

## Audio Speed Interaction

- The parser feeds MediaCodec timestamps that are already scaled by the active audio speed (`ts` domain). Because `Δts = Δwc`, the wall-clock projection remains valid at any speed.
- When the app changes audio speed (or resumes playback with a remembered
  non-1.0x speed), `stream_set_av_speed` caches the requested ratio and sends the
  effective ratio to `sfdec_set_playback_speed`. The MediaCodec helper updates
  the snapping rate and invalidates its phase origin under the codec lock. The
  first subsequent frame establishes the phase for the new time mapping; no
  MediaCodec reset is required.
- A continuous PCM speed commit also preserves spacing from the last submitted
  frame. Video can already be scheduled up to 200ms ahead of heard audio, so
  retaining the wall offset alone does not prevent a gap when queued frames are
  remapped. The renderer carries a temporary deadline correction at that boundary,
  then converges to the audio-derived schedule by at most 4ms and 10% of a frame
  per successful submission, including the final step. The earlier 1ms limit
  allowed rapid ramp-down commits to accumulate a correction that took seconds
  to repay at 24fps. Lookahead retries do not spend this correction;
  original media timestamp gaps remain intact. This applies to atempo, Sonic and
  PlaybackParams PCM commits, not passthrough. Open, seek, flush, reanchor and pause
  clear it, including when they overlap an unlocked buffer release.
  `video_render_diag` reports the residual as `speed_correction_us`.
- After an actual PCM speed-ratio change, compositor submission lead is limited
  to 50ms instead of 200ms. This keeps future frames in the engine queue, where
  subsequent commits can still remap them, and reduces the phase correction
  accumulated by rapid ramp-down steps. The short lead remains at the final
  ratio (including 1.2x or 1x) until pause/seek/flush resets speed state; non-1x
  playback also uses the short lead after a reset. Ordinary 1x startup and
  passthrough retain their existing 200ms lead.
- Software PCM publications carry their applied mixer-latency calibration at
  every speed. After a speed change, a change in this calibration moves the raw
  renderer offset, while the opposite change is added to the existing bounded
  speed correction. It therefore converges without a deadline jump or a second
  independent correction. Calibration updates during an unlocked buffer release
  remain pending for the next submission. Missing/DAC evidence, output replacement,
  manual delay changes and lifecycle resets invalidate the calibration baseline.

## Operational Notes and Caveats

- The render offset is initialized from a stable fallback when timing is
  unreliable; this provides a consistent A/V alignment at startup.
- Subsequent corrections are event-driven (seek/resume/speed, plus the one-shot
  decoded-PCM startup correction) and applied via bounded slew to avoid visible
  acceleration or stutter.
- For `passthrough=2`, the renderer uses the centralized Mode 2 interpolator,
  preferably through a fresh `put_time`. Initial and seek reanchors clamp an
  implausible forward lead and prevent a backward seek from anchoring behind the
  current video frame.
- Trusted asynchronous presentation evidence dynamically bounds that
  interpolator. Direct raw routes are broadly eligible by default
  (`stream_mode2_dynamic_all=1`), extending the validated AC3/44.1 kHz profile;
  AC3 recode uses its 48 kHz profile. Freshness and trust checks still gate
  adoption. The renderer observes clock entry/exit and slews its existing
  offset; it does not create a second audio clock.
- Pause preserves the Mode 2 audio phase and shifts an established render offset
  by the paused wall duration. It retains the compressed ledger while resetting
  the presentation-observation epoch. Seek and mid-playback track recreation
  explicitly seed an empty compressed track at the submitted frontier minus
  fixed downstream latency.
- Audio seek preroll waits for the video decoder to reach the epoch-tagged seek
  target. Renderer reanchoring and this video-target handshake are separate from
  audio latency estimation.
- A queued frame is only peeked until presentation is committed. Every
  passthrough startup wait returns to the queue/epoch checks, and unlocked
  latency queries revalidate the frame handle, queue head and renderer
  generation before changing anchors. Seek, decoder flush and clock reanchor
  invalidate outstanding queries even if the entire transition completes while
  the renderer is unlocked. Only output release/render calls hold the rendering
  state that flush waits for; waiting for audio must not block flush.
- Renderer audio-clock references, pause/grace intervals and passthrough hold
  deadlines use 64-bit monotonic milliseconds. Hold activity is explicit, so a
  cancelled deadline cannot become an active wait when device uptime exceeds
  the signed 32-bit millisecond range. Seek preview remains exempt from the
  audio-start hold.
- The same 64-bit monotonic domain is used by AudioTrack observation/cache
  timestamps, Mode 2 interpolation and resume grace, AC3 write pacing, atempo
  commit/pause accounting, and seek-preview/idle deadlines. Producers and
  consumers must both use `atime64()`; widening storage alone still preserves
  an already-wrapped `atime()` value. These wall clocks are distinct from media
  timestamps and bounded durations, which retain their existing units/types.
  The software Android sink also uses 64-bit presentation deadlines; a cleared
  deadline means there is no outstanding presentation to drain.
- Accurate `video->frame_rate_{num,den}` metadata is important. Bad values yield
  incorrect snapping after a speed change, causing jitter in scheduled timestamps.
- MediaCodec output-buffer indices belong to one codec generation. After a
  successful `MediaCodec.flush()`, sfdec2 discards retained native wrappers
  without calling `releaseOutputBuffer()` for their invalidated indices. Buffers
  returned concurrently with the flush receive the same treatment. This applies
  to seek and close teardown and prevents stale output callbacks from crossing a
  codec generation.
- Async seek setup idles the engine before changing parser/CBE state and frame
  queues. Preview target/epoch state is published before restarting it; after
  preview it is idled again until seek drop floors and sync state are ready.
  Pausing alone is insufficient because the async player still fetches packets
  and recycles buffers while paused.
- Seek initialization recycles engine-owned display containers instead of
  dropping their queue head. MediaCodec flush invalidates frame metadata as well
  as native handles, moves unconsumed decoder output back to the decode queue,
  and returns cancelled presentation frames through the sink queue. This keeps
  the small frame pool and sink count intact. Only empty decoder-owned containers
  receive the new epoch; stale output is never admitted as a seek preview.
  Audio flush/anchoring, passthrough preview exemptions and startup/resume holds
  retain their existing policy in all passthrough modes.
- Input submission, output dequeue, and timed output release belong to the same
  flush ownership contract. NDK output dequeue uses a bounded wait, so seek and
  close can wait for all three operations to finish before calling
  `MediaCodec.flush()`. This avoids interrupting an in-flight vendor codec call.

## Decoder output, recovery, and completion

- MediaCodec input is submitted as a complete access unit. An input buffer that
  cannot hold it triggers decoder recovery; the remainder is never submitted as
  an unrelated frame with duplicate timestamp bookkeeping. Input and codec-config
  dequeue waits are bounded, and codec-config submission remains pending until
  accepted. Output timestamp lookup waits for accepted-input bookkeeping.
- Submission, output release, and flush failures propagate to decoder recovery.
  A failed flush cannot establish a new seek generation on the old decoder.
- Natural EOF is separate from flush. FFmpeg returns all buffered frames before
  accepting more input and drains with a single null packet. MediaCodec submits
  input EOS once, processes any final frame carrying EOS, and waits for output
  EOS. Empty EOS buffers do not become video frames. Seek clears drain state.
- Playback completion waits for decoder output, queued presentation, and the
  final scheduled frame deadline/duration. Platform display completion is not
  measured directly; the timed sink uses its scheduled monotonic deadline.
- Software conversion uses the retained AVFrame's geometry and pixel format,
  with checks against destination plane capacities. The public-window software
  sink changes buffer geometry at frame boundaries, after older queued frames.
- MediaCodec retains the existing initial-container-geometry workaround for
  inaccurate vendor startup metadata. Subsequent changes in reported dimensions
  or crop propagate validated visible dimensions, including rotation.

## Subtitle timing and decoder state

- Subtitle packet timestamps enter decoding in the stream TS domain. FFmpeg's
  `AVSubtitle.pts` identifies the composition start; relative display offsets and
  durations are converted from milliseconds into TS units. DVD display offsets
  survive decoding, and a future display event retains its decoder-owned bitmap
  until due. Replayed cues expose only their remaining duration.
- A successful seek resets external cue lookup in both directions. PGS seeks
  recreate the decoder because the bundled decoder has no flush callback;
  palettes, objects, and partial compositions cannot cross the seek boundary.
- Seamless PGS track switching replays from a retained acquisition/epoch PCS.
  Palette/object dependencies do not expire merely because they are older than
  sixty seconds. Future demux lookahead preserves the currently visible epoch.
  The cache remains bounded at 8 MiB/2048 packets; eviction invalidates the whole
  affected track's history, so incomplete history is not replayed. Recovery then
  waits for fresh decoder state rather than seeking audio/video.
- Bitmap coordinates use the subtitle decoder's canvas, including external IDX
  dimensions and palette metadata. PGS stays visible until a subsequent
  composition or clear instead of an arbitrary hundred-second timeout.
- The Android subtitle scheduler must preserve pause state when installing a
  replayed cue and freeze its remaining duration until playback resumes. This is
  a Java-side requirement in `SubtitleManager`, separate from native duration
  clipping and decoder recovery.

### Plain PCM presentation between write batches

At 1x with audio speed disabled, accepted writes publish a coherent pair of
AudioTrack output-frame count and media time. Once dynamic timestamp evidence
is trusted, the heard clock maps the existing extrapolated DAC timestamp through
that pair instead of subtracting a cached delay from the stepped write cursor.
The producer and renderer use the same heard-clock accessor. Startup correction
also waits for a fresh paired timestamp rather than calibrating against a batch
boundary.

The mapping never reports beyond the committed media endpoint. An expired or
unavailable DAC timestamp returns to the legacy clock without moving backward;
a mixer playback-head sample is not silently treated as a DAC timestamp. The
AudioTrack accessor retains its existing timestamp age and written-frame bounds.
A cached prediction can bridge polling, but only evidence at most 100ms old may
qualify startup correction. PCM state is serialized independently of renderer
locks, with AudioTrack calls outside that mutex; a query crossing publication is
discarded. Pause, seek, output, rate and speed transitions invalidate the mapping.
Passthrough, AC3 recoding and speed-enabled playback retain their existing clocks.
`pcm_written_clock` is a DBG-gated activation diagnostic, once per mapping.

### Uncalibrated software-speed PCM at 1x

The existing provisional playback-head bridge can also preserve an established
fallback phase when a HAL returns a frozen AudioTimestamp counter. Without a
fresh timestamp publication, it requires at least three distinct advancing head
observations across 1.5 seconds, a current in-ledger position, and fresh published
clock references (at most 100ms old). A gap without observed head progress over
250ms, a counter/rate regression, or a lifecycle mismatch restarts qualification.

On activation, the fixed offset preserves the published clock projected to the
observation time; it must not put heard audio ahead of the raw mixer head. The
clock then follows measured head progress through the existing tempo ledger.
A stalled head stalls the clock. This is continuity evidence, not measured DAC
or downstream receiver latency, and cannot authorize a speed commit or a startup
latency correction. It does not repair an existing absolute lipsync offset.

While this estimated bridge owns the clock, queries retain the playback-head
source rather than alternating with briefly returning timestamps. Independent
calibration keeps its existing phase-preserving handoff and source policy.
Pending speed commits, pause, seek/output reset, manual delay or timeline changes
invalidate the bridge; speed commits still require independently qualified timing.
Plain PCM and compressed-mode clock selection are unchanged. The existing
DBG-gated `provisional head handoff` activation record adds `estimated=1` for
this path (`estimated=0` for the original fresh-timestamp bridge).

### Persistent PCM clock displacement

PCM keeps its wall anchor across sub-hard clock steps to avoid following write
bursts. A single step can nevertheless leave a lasting phase error even when
subsequent clock increments look normal. The sfdec2 sink now qualifies that
residual against the retained wall anchor: a new step of at least 160ms (or four
frame intervals) must leave a same-direction, sub-hard mismatch stable within
40ms for 500ms, with advancing audio and spaced observations. Missing samples,
a reversal, or a lifecycle transition cancel qualification.

A qualified residual uses the existing 1ms-per-distinct-frame PCM slew. It does
not snap the wall anchor or use late-frame drops as evidence of clock drift.
Passthrough, manual A/V delay, pause/seek/startup recovery, pending speed changes
and active cadence compensation are excluded. Existing hard-discontinuity and
speed-calibration policies remain authoritative.

At steady 1x PCM, accumulated positive lag has a separate qualification path.
It first requires a healthy phase (inside the ordinary drift threshold) stable
within 40ms for one second, with at least 800ms of audio progress. Only then can
lag between that threshold and 750ms qualify over two stable seconds, with
at least 1600ms of audio progress. This catches smaller delays that accumulate without a single
large clock step. An initial route bias, negative drift, stalled clock or residual
above the bound cannot use this path. Missing observations over 200ms restart
the qualification window but retain previously established healthy history on
the same anchor. No correction can qualify across that gap: fresh observations
must still provide two uninterrupted stable seconds and 1600ms of audio
progress. Clock regression, output/seek/anchor changes, pause and the existing
lifecycle exclusions invalidate all evidence.

At a settled non-1x FFmpeg atempo speed, an active output ledger without mixer
latency calibration can qualify drift in either direction under the same evidence
requirements. Audio catching up after a stall can reverse the error. The renderer
moves the deadline by at most 1ms per distinct frame. A speed or clock handoff
retires the outstanding target and preserves the offset already applied.

A rapid 1x → 1.05x → 1x request can leave intermediate-speed audio in the
output queue even when the requested and committed speeds agree. While a tempo
checkpoint is pending, the sink suspends drift detection, retires any outstanding
accumulated-drift target and disables accelerated late-frame recovery.

An accumulated-lag correction retains its healthy-clock witness through its own
per-frame offset changes. Ownership requires the same target and offset; only
ordinary PCM drift/startup slew can advance that witness. Qualification is
suspended during the correction, not restarted on every frame. On completion,
a remaining lag must satisfy a fresh two-second stable, advancing window before
a second correction. Other active corrections and all existing lifecycle,
identity, manual-delay and speed exclusions still clear the witness. A temporary
observation gap preserves ownership while discarding the sampling window.

At sink debug level 1, `PCM drift evidence` reports context, anchor, epoch,
output and clock-regression resets, observation gaps and phase rejection. These
event diagnostics do not require per-publication tracing; they are disabled
when the sink debug category is off. Startup with no healthy history remains
ineligible for accumulated-lag recovery.

Transient out-of-range phase also discards only the qualification window on an
unchanged anchor. It does not erase the healthy witness; returning within the
eligible phase range still requires a fresh two-second window. Sustained residuals
above 750ms remain ineligible. Internal pause, audio reconfiguration and explicit
decoder flush/seek resets clear the witness, as do the other lifecycle exclusions.
The diagnostic marks unavailable anchor/time with `phase_valid=0` and a zero
placeholder, and reports `phase_rejected=1` alongside a gap event when both occur.
Repeated rejected samples do not generate per-publication rejection logs.


### PCM underrun observation and buffer headroom

With `DEBUG_LOGS` enabled, sink debug level 1 or `at_underrun 1` enables a
PCM underrun-count query at most every 100ms on API 24+. A positive increment
emits `audiotrack_underrun_diag` on the existing `AudioTrack underruns:` record,
so capture filters and delta counters retain it. A counter decrease silently
rebases the diagnostic baseline; a new AudioTrack resets it to zero. API 23
and disabled debug categories perform none of these diagnostic queries.

Each event includes the monotonic time, presentation generation, play state,
raw playback head, fresh timestamp and its age, separately labelled cached
production timestamp/age, selected delay source, adjusted written frames,
counter offsets, buffer geometry, speed and diagnostic query duration. Fresh
reads use a temporary AudioTimestamp, never the production timestamp object;
exceptions are cleared and validity flags distinguish failed observations.
There is no timing-cache invalidation, flush, accounting reset or clock-source
selection in this observer. It runs after successful writes: it cannot diagnose
an ongoing blocked write until that write returns, and the fresh timestamp is
an observation after the underrun, not its exact onset. Several underruns within
one poll interval are aggregated in `delta`.

Ordinary PCM (including software tempo filters) requests
`max(minimum, clamp(2 * minimum, 150ms, 250ms))`, rounded to whole PCM frames.
The driver minimum is never reduced. Calculations use wide integers and reject
geometry that cannot fit a frame-aligned Java buffer size. Hardware
PlaybackParams speed retains its three-times-minimum policy, and passthrough
buffer sizing is unchanged. For 48kHz, six-channel PCM16 with a 46176-byte
minimum, this changes the requested buffer from about 80ms to 160ms (92352
bytes). More capacity provides scheduling headroom; it does not guarantee a
full queue or establish underruns as the cause of every clock displacement.
The existing latency calculation uses the new geometry. Seek, pause/resume,
speed changes and physical A/V sync still require device validation.

### Bounded late-frame PCM recovery

An already-qualified, owned positive PCM drift correction may advance at up to
16ms per distinct frame while that frame's cadence-adjusted deadline is more
than the existing 200ms drop limit behind monotonic time. The step cannot pass
the qualified target or cross the renderable boundary by more than 1ms. Once
renderable, the existing 1ms/frame correction resumes. This reduces time spent
discarding frames; it neither establishes why the clock drifted nor guarantees
an invisible transition or a recovery deadline under repeated disturbances.

The renderer rechecks 1x PCM, lifecycle state, current timeline, epoch, audio
generation, healthy-history ownership, offset and target. Clock handoff, resume,
seek, negative drift, manual delay, pending speed/cadence corrections and
passthrough do not qualify. Existing once-per-frame guards and history-following
apply to accelerated steps too.

A separate cold-start permission covers a fresh, qualified wall/heard pair at
settled 1x in the initial seek epoch. It requires a positive correction no larger
than 750ms and no speed change since initial positioning. The target, evolving
offset, render generation, output generation, seek and speed epochs identify its
owner. Pause, flush, seek, retargeting and timeline changes revoke that permission;
completion clears it. Unqualified/deferred startup lookups do not acquire it.
It neither sets healthy drift history nor changes timestamp qualification.

This cold-start correction uses the same 16ms cap only beyond the late-drop
threshold, returning to 1ms per frame as soon as the frame is renderable. A
452ms displacement reaches the renderable boundary within 16 distinct frames in
the fixed-displacement replay, instead of roughly 253 frames at 1ms/frame. This
is not a wall-clock recovery guarantee: new audio stalls can add displacement.
The remaining visible correction retains normal pacing. `PCM late recovery`
records actual accelerated steps directly to logcat at sink debug level 1;
`startup=1` distinguishes this qualified cold-start path.

### Slow-operation diagnostics

In Android debug builds with `DEBUG_LOGS` and sink debug enabled,
`playback_slow_call` records operations returning after at least 100ms. Probes
cover PCM AudioTrack writes and integer timing queries, production getTimestamp,
FFmpeg av_read_frame, custom file-descriptor pread, and video waits for audio
sync. Each record carries the originating TID, monotonic start/end and wall/CPU
durations, result and byte count. Demux records include packet queue depths
sampled before the call and AVIO bytes read during it. Other probes use -1 for
unavailable queue depths; bytes is the requested length for writes/pread, and
zero for timing queries/waits. FFmpeg handles HTTP internally; av_read_frame
measures the combined demux/I/O boundary, not a separate network-call duration.

These sparse records bypass serprintf's shared stdout pipe. Ordinary logcat
TIDs/times on that pipe belong to the logging thread and cannot locate a stall.
Low thread CPU with long wall time indicates waiting or descheduling, not
necessarily a HAL/network fault. Records only describe completed operations;
no completion record cannot rule out an ongoing stall. Probes preserve errno,
make no extra AudioTrack queries and are inactive with debug disabled. They
retain no cross-thread state and do not change clock caches or recovery policy.

### Seek preview submission

sfdec2 captures preview intent when a frame enters the sink, before the engine
clears its play-N state. Current-epoch previews bypass playback anchoring,
audio-start holds and lookahead; their release deadline is the current monotonic
time. Preview submissions do not advance the playback cadence or drain deadline.
Stale epochs and the existing Mode 2 obsolete-target check still reject obsolete
frames. Every sink submission overwrites the preview tag, so recycled frames
return to ordinary timed playback. `video_render_diag` carries `preview=1` for
these submissions; analyzer compatibility with older deferred-preview logs remains.

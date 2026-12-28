# EMSS Low-Latency Clock Diagnostic

The diagnostic exposes two submission algorithms and eight workload buttons: A–D under `kLow` and A–D under `kUltraLow`. Select the algorithm first, then select a workload. Each run uses one EMSS source; the source is closed, detached and recreated between runs. The diagnostic application and CSV stream remain alive, so results accumulate in one CSV. Every `scenario_start` row records algorithm, latency mode, PTS policy and epoch policy; every `sample` row records mode and scenario ID. `kUltraLow` is rejected when the device reports `has_ultra_low_latency=false`.

This is an isolated Samsung Tizen WASM Player experiment. It does not link Moonlight,
ESPlus Player, WMP, network streaming, or Moonlight's pacing/synchronization code.

## Test matrix — sensitivity threshold

- A — uniform delivery (1×): no intentional timing modulation.
- B — sinusoidal wall-clock deadline offset, ±8 ms.
- C — sinusoidal wall-clock deadline offset, ±16 ms.
- D — sinusoidal wall-clock deadline offset, ±24 ms.

All four scenarios retain a 1× average delivery rate. The sinusoidal offset
completes 40 cycles across the exact first-to-last packet PTS span (approximately
249.83 ms per cycle), returning to zero at both endpoints. The selected amplitude
changes only worker wall-clock deadlines; PTS, DTS, duration, keyframe flags,
payloads and packet order remain identical. The implementation rejects a schedule
if modulation would make deadlines non-monotonic.

Each scenario uses a fresh EMSS source and the same 600 video and 500 audio
fixture packets. The shared-scheduler arm submits them in merged source-PTS order.
The Moonlight-reference arm submits each track independently, preserving packet
order within that track. Both arms use the same deterministic availability deadline
for each corresponding fixture packet. B, C and D add the same sinusoidal phase
offset to those deadlines. The reference arm deliberately rewrites track PTS to
match Moonlight's per-track generated timestamp policy; payload bytes and video
keyframe flags remain unchanged.

The purpose is to increase the magnitude of delivery-cadence variation while
holding the average rate and media timeline constant, then look for a reproducible
change in the observable EMSS media clock. The amplitude values describe the
deadline phase offset, not the direct difference between adjacent packet intervals.
The actual interval modulation depends on the sinusoid's slope and the PTS spacing.

## Moonlight comparison — source audit and experimental contract

The comparison must model the implementation in the diagnostic branch's
`wasm/wasmplayer.cpp` and `wasm/auddec.cpp`; it must not treat the current
shared-worker schedule as a proxy for Moonlight.

### Video reference policy (EMSS path)

The current Moonlight video path initializes the following state in
`MoonlightInstance::VidDecSetup`:

- `s_frameDuration = 1 / redrawRate` (the negotiated redraw rate, not the
  source packet timestamps).
- `s_pktPts = 0`, `s_lastSec = 0`, and `s_ptsDiff = 0`.
- `s_hasFirstFrame = false`.
- `s_FramePacingEnabled = g_Instance->m_FramePacingEnabled`.

For each decode unit, `VidDecSubmitDecodeUnit` establishes
`s_firstAppend` on the first frame. When frame pacing is enabled, it computes
`fromStart = now - s_firstAppend` and waits while
`s_pktPts > fromStart - s_ptsDiff + 0.5 ms`. It sleeps for the remaining
interval minus 1 ms when that interval exceeds 1 ms, then rechecks the
monotonic clock. If `fromStart > s_lastSec + 1 s`, it advances
`s_lastSec` by exactly one second and recalibrates
`s_ptsDiff = fromStart - s_pktPts`. The video PTS advances by one
`s_frameDuration` only after synchronous `AppendPacket()` succeeds.

This policy therefore does not pace against the fixture's original PTS. It
generates a nominal-rate video timeline from zero, waits only when early, and
recalibrates its offset in one-second windows. The append operation is
synchronous. The source PTS/DTS/duration remain packet metadata in the current
WGT, so they must not be silently conflated with Moonlight's generated video
PTS.

### Audio reference policy (fixture-compatible PCM path)

Moonlight audio has a separate `s_pktPts`, `s_firstAppend`,
`s_hasFirstFrame`, and `s_estimatedAudioEnd`; its timeline starts at zero
independently of video. This WGT's audio fixture is synthetic stereo PCM in
20 ms packets, not native AC-3/E-AC-3. The reference arm therefore models the
Moonlight EMSS PCM submission branch: with audio sync enabled, a packet is
dropped when `(now - audioFirstAppend) + 100 ms < estimatedAudioEnd`.
Dropped PCM packets do not consume PTS. After a successful synchronous
`AppendPacket()`, PTS advances by the fixture's 20 ms duration and the
estimated end becomes `max(estimatedAudioEnd, now - audioFirstAppend) + 20 ms`.
This is intentionally not the native Dolby path, where the duration is 32 ms
and PTS advances before the overflow decision. The test output identifies the
fixture and audio policy so results cannot be mistaken for an AC-3 comparison.

### What the comparison can and cannot establish

A source-faithful reference arm must use independent video and audio timing
origins, the video wait/recalibration policy above, the audio overflow rule,
and synchronous appends. The shared-scheduler arm must retain the WGT's common
epoch, merged A/V ordering, and asynchronous append API. These arms compare
the complete submission policies, not just clock arithmetic: synchronous
versus asynchronous append is a deliberate factor and must be recorded in the
results.

The fixture's H.264 packet metadata and synthetic 20 ms PCM packets are held
constant across arms. The reference arm's generated per-track PTS policy is
recorded separately from source PTS; the shared arm preserves source PTS.
Consequently, a result can establish which complete policy behaves better
with these controlled fixtures on the tested TV. It cannot, by itself, prove
that a difference was caused only by the scheduler, nor that physical display
or speaker output is better. The EMSS media clock and submission statistics
are pipeline observations, not measurements of photons or acoustic output.

The WGT exposes two selectable arms. The shared-scheduler arm is the original
merged `steps` loop and uses `AppendPacketAsync()`. The Moonlight-reference
arm runs independent audio and video producer threads over the same fixtures
and source. Video reproduces the audited 0.5 ms margin, 1 ms final spin window
and one-second offset recalibration, with nominal 60 fps PTS. Audio reproduces
the PCM-path 100 ms overflow guard, independent PTS origin and 20 ms packet
duration. Both tracks use synchronous `AppendPacket()` in that arm.
Cancellation joins both producers before source teardown. The UI selects
algorithm independently from `kLow`/`kUltraLow` and scenario A–D.

The controlled input arrival deadlines are the fixture timeline plus the
scenario's existing sinusoidal modulation. This is a deterministic callback-
availability model, not a capture of actual network/decode callback arrival
times. Audio sync and video frame pacing are forced on in the reference arm;
the result therefore represents those settings, not every user configuration.
The reference arm computes interval-error distributions independently within
each track and combines those per-track errors only for aggregate percentiles;
it never measures an artificial cross-track interval.

## Video and audio fixtures

The primary video fixture is the 600-access-unit H.264 Annex B stream in
`media/test-video-1080p-5994.h264`. The accompanying
`media/video_manifest.csv` maps each access unit to its byte offset and size and
preserves the MP4 packet PTS, DTS, duration and keyframe flag in a 1/60000 time base.
The WGT preloads both files into its virtual filesystem. The worker validates packet
count, contiguous byte ranges, file size and the ten keyframe flags, then generates
the synthetic PCM fixture. Fixture loading, manifest parsing and PCM generation are
kept off the main thread.

**The TV does not demux or play the MP4 container.** The MP4 was used offline to
extract the H.264 elementary stream and derive the packet manifest. At runtime the
worker reads the raw Annex B H.264 file and submits each access unit directly to
EMSS as an `ElementaryMediaPacket`. The manifest supplies byte offset, byte size,
PTS, DTS, duration and keyframe status. The packet data pointer is
`videoSample.data() + offset`, and the packet size is the manifest size. The
H.264 access units are therefore submitted individually, not as one complete
bitstream blob and not as MP4 samples with AVCC length prefixes.

The video track is configured as `video/mp4; codecs="avc1.64002a"`,
hardware decoding, 1920×1080, 60 fps (the source cadence is 60000/1001,
approximately 59.94 fps), layer 1. The H.264 data itself is Annex B; the MIME
string identifies the codec/profile for the EMSS track configuration. Packet PTS,
DTS and duration are converted from the manifest's 1/60000 timebase to seconds
when each `ElementaryMediaPacket` is constructed. The ten IDR access units are
marked as keyframes.

Audio remains synthetic stereo S16 PCM generated in memory at 48 kHz, in 20 ms
packets. AC3 is intentionally not used in this experiment.

## Packet submission path

1. On startup, the worker loads `/test-video-1080p-5994.h264` and
   `/video_manifest.csv` from the WGT virtual filesystem.
2. It validates all 600 manifest entries and stores the access-unit metadata.
3. For each video step, it constructs an `ElementaryMediaPacket` with that
   access unit's payload pointer, size, PTS, DTS, duration, keyframe flag,
   dimensions, frame rate, layer and current video session ID.
4. It calls `videoTrack.AppendPacketAsync(packet)` on the worker pthread.
5. The same worker interleaves audio packet submissions according to PTS order,
   using `audioTrack.AppendPacketAsync(packet)`.

The 600 video access units and 500 audio packets are interleaved into one ordered
schedule. The video packets are not decoded by the application; EMSS receives the
compressed H.264 access units and performs the configured hardware decode and
media-element rendering pipeline. The application controls when each packet is
submitted. This is a raw elementary-stream feeding test, not an MP4 playback test.

## Threading architecture

The application uses one persistent pthread as the multimedia data-plane worker.
The main thread owns the HTML media-element association, source creation and
replacement, UI, and all Samsung listener callbacks. Listener callbacks only update
atomic state and notify the worker; they do not schedule packets, query the media
clock per packet, or write per-packet diagnostics.

The worker registers audio and video tracks, installs an
`ElementaryMediaTrackListener` on each track, obtains the initial session ID with
`GetSessionId()`, opens the source, and requests `HTMLMediaElement::Play()`.
Track listeners propagate subsequent session-ID changes to the worker. Every
`ElementaryMediaPacket` carries the current session ID; the ignore-session sentinel
is not used in this multithreaded test.

All packet scheduling uses absolute deadlines derived from
`std::chrono::steady_clock`. Audio and video share one ordered schedule and one
worker, so there is no cross-worker synchronization or timer chain. Packet delivery
uses `AppendPacketAsync()` from the worker. The worker does not call JavaScript,
write stdout, update the DOM, or query `GetCurrentTime()` per packet.

The main thread performs lightweight lifecycle polling every 5 ms and samples
`GetCurrentTime()` at a 10 ms target interval while playback is initialized. Each
sample row includes the active latency mode and scenario ID before its local time,
clock value and success flag.
Both are timer-driven and therefore best-effort; the CSV timestamps each sample
so the actual interval can be verified rather than assumed. The CSV stores every
sample. This clock is a pipeline-clock observation, not a measurement of physical
display or speaker output.

The worker reports mean and maximum delivery-deadline lateness, plus aggregate
absolute interval error between actual consecutive packet-submission instants and
the corresponding consecutive scheduled deadlines. Interval-error mean, RMS,
maximum, p95 and p99 are reported. These metrics quantify how faithfully the
worker realized the requested schedule; they do not measure decoder or presentation
latency. They also let the results distinguish intentional sinusoidal modulation
from additional scheduler error. No per-packet log entries are emitted. Track
`OnAppendError()` callbacks are asynchronous, so the CSV reports their cumulative
observed count and last observed error at summary time; that snapshot is not a
guaranteed final count for the scenario and must not be attributed to an individual
scenario.

Source creation, `SetListener()`, `SetSrc()`, source detachment and replacement
remain on the main thread. Track registration, `Open()`, `Play()`, packet delivery
and `Close()` run on the persistent worker. Samsung documents that WASM Player
listener events are delivered on the main JS thread and recommends workers for
packet processing and delivery.

Each scenario selection after the first run requests cancellation of the current
schedule, closes the source on the worker, waits for both the source-closed event
and the Close completion callback, then asks the main thread to detach and replace
the source. The worker resumes track registration only after the replacement source
has been attached and has reached the closed state. Further button presses during
replacement overwrite the pending scenario; the most recent request runs next.

All four scenarios submit the same ten-second media timeline over approximately
ten seconds. After the final packet submission, every scenario waits a further
five seconds without appending packets. During the run and post-submission interval,
the main thread samples `GetCurrentTime()` at a 10 ms target interval. The CSV
marks scenario start, modulation amplitude and cycle count, end of packet
submission, observation completion, deadline-lateness aggregates and append
results. Do not start another scenario until the current scenario reports
`scenario_end`; doing so cancels the current run and its observation interval.

## Build and TV procedure

The dedicated GitHub Actions workflow uses the existing
`ghcr.io/fidoboy/moonlight-tizen-build-env:6.1-v6` image to compile and sign a development
WGT. It does not invoke or modify the Moonlight build/release workflows.

Install the WGT on a Samsung TV with WASM Player support. Launch the app, wait for
the worker-based setup to complete, then run A, B, C and D under `kLow` and under
`kUltraLow` in any order. Wait for `scenario_end` before starting another test;
starting a new test cancels the current scenario. All results and repeats are
appended to the same CSV. On devices without `kUltraLow` support, those four
buttons are rejected and the capability is recorded in the log. The complete log is written automatically to
private app storage. Record the TV model, Tizen version and WASM Player API version
alongside the CSV.

## Retrieving diagnostics from the TV

The app creates a uniquely named CSV file in the Tizen private application data
directory. With the app closed, retrieve the directory using SDB (replace the package
ID if it differs on the installed build):

```powershell
.\\sdb.exe pull /home/owner/apps_rw/EmssDiag01/data/diagnostics/ .\\diagnostics\\
```

The app ID is `EmssDiag01.EmssClock`; the package ID used for the SDB directory is
`EmssDiag01`. The exact resolved path is also displayed in the app status line.
The filesystem API's `wgt-private` root maps to the app's private data area; confirm
the path on the TV before relying on the example SDB path.


## FFmpeg audio decoupling pipeline harness

`audio_ffmpeg_buffer_harness.cpp` is a host-side deterministic queueing model for the proposed FFmpeg-only audio path. Run it with GCC:

```sh
g++ -std=c++17 -O2 -Wall -Wextra -Werror -pedantic experiments/emss-clock/audio_ffmpeg_buffer_harness.cpp -o /tmp/audio_ffmpeg_buffer_harness
/tmp/audio_ffmpeg_buffer_harness
```

The model now represents the complete three-stage pipeline rather than treating audio as one calculated delay:

1. **RTP/FEC admission:** packets arrive at a fixed 20 ms cadence. Admission performs only a bounded enqueue operation or applies the selected saturation policy. It never waits for a worker. The original three-stage scenarios retain reject-newest as their baseline; a separate policy model compares recovery strategies.
2. **FFmpeg worker:** one serialized worker consumes packets in FIFO order. Per-packet service time controls throughput. A separate pipeline-latency value represents buffering/algorithmic delay and may vary independently of service time.
3. **EMSS output worker:** a second serialized consumer receives processed packets in FIFO order and models the time spent in the synchronous append operation. Its backlog cannot block either RTP admission or FFmpeg processing.

The single 100 ms pending-audio budget is charged from admission until the corresponding append operation completes. It includes packets waiting for FFmpeg, being processed, waiting for EMSS, or inside the append operation. Occupancy is measured in packet-duration microseconds, not packet count. Admission is immediate; there is no prebuffer threshold and no wait for the queue to fill. The no-FFmpeg passthrough path bypasses all three stages and must retain zero additional delay.

The distinction between latency and service is essential. For example, a fixed 50 ms pipeline latency with a 1 ms service time and 20 ms packet cadence produces a stable 50 ms offset without reducing throughput. Conversely, a 25 ms service time cannot sustain a 20 ms arrival cadence; its input queue grows until the 100 ms budget rejects new packets. Variable latency is constrained to FIFO output order, so a delayed earlier packet cannot be overtaken by later audio.

Scenarios exercise:
- direct no-FFmpeg passthrough;
- fixed 5, 12 and 35 ms processing latency;
- bounded variation in both processing latency and worker service time;
- an isolated 140 ms processing stall;
- sustained FFmpeg service overload;
- transient variation in EMSS append service time;
- sustained EMSS append backpressure;
- sustained overload followed by recovery, comparing reject-newest, drop-oldest-queued, flush-stale-and-resume, and drop-oldest with a modeled concealment request.

The three-stage report includes accepted/dropped packets, maximum total pending audio, maximum input-worker queue, maximum output-stage pending audio, maximum FFmpeg input wait, FIFO output hold and EMSS wait, first/last delivery offsets and modeled callback cost. The saturation-policy report additionally records concealed duration requested by the PLC model, maximum delivered-audio age, missing PTS duration and time to recover a stable delivery-age streak after overload. Assertions verify bounded occupancy, exact fixed-latency offsets, FIFO PTS order, immediate admission semantics, explicit overload behavior, passthrough bypass and unchanged independent video timing.

**What the three-stage queue model establishes:** whether the proposed queueing policy and its limits behave correctly under controlled timing patterns, including the case where FFmpeg or EMSS cannot sustain real time. It can expose hidden prebuffering, unbounded backlog, output reordering, or downstream backpressure reaching the receive callback.

**What that model does not establish:** it does not execute FFmpeg, decode Opus, perform the upmix, call Samsung EMSS, or create real OS threads. The callback cost is a modeled bounded enqueue cost. A passing result validates the model's invariants, not the real-time performance of the TV pipeline. Separate codec tests below execute the production FFmpeg transcoder and decoder against real Opus packets. The diagnostic WGT remains useful for measuring actual synchronous `AppendPacket()` call durations on the TV; those measurements are not simulated FFmpeg latency. The production Moonlight streaming path remains untouched.


### Saturation policy and discontinuity-recovery model

The policy comparison is a separate single-worker queue model with a 100 ms
pending-audio budget. It applies a 25 ms service time while overload is active
and a 5 ms service time after overload ends. Service time is selected when a
packet actually starts processing, so queued packets can benefit from recovered
worker capacity.

- **reject-newest** preserves old queued audio and rejects new arrivals.
- **drop-oldest-queued** removes the oldest packet that has not started processing,
  then admits the newest packet. An in-flight packet is never cancelled.
- **flush-stale-and-resume** removes all queued, not-yet-processing packets and
  resumes with recent input, while allowing the in-flight operation to complete.
- **drop-oldest-with-PLC-model** behaves like drop-oldest and records the duration
  for which concealment would be requested. It does not invoke Opus PLC or
  FFmpeg; the count is a model marker, not evidence of audible concealment.

For each policy, the report includes accepted and dropped packets, modeled
concealment duration, peak pending audio, maximum age of delivered audio,
missing duration inferred from PTS gaps, and recovery time. Recovery is defined
as the point after overload ends at which five consecutive delivered packets
have no more than 40 ms of delivery age. A value of -1 means that this recovery
criterion was not reached during the scenario.

These tests compare queue policies; they do not by themselves prove that dropping
encoded Opus packets is safe for the real decoder or that an E-AC-3 encoder can
resume seamlessly after a discontinuity. The separate codec test below now probes
the actual FFmpeg `libopusdec` decoder's behavior for omitted packets, empty
packets, malformed packets, `avcodec_flush_buffers()` and context recreation.
It does not add a PLC API to Moonlight or validate Samsung EMSS output continuity.
No RTP/FEC code or production streaming path is changed by this harness.

The diagnostic workflow compiles and executes this exact source file on the
host runner with GCC and Clang under strict warnings, then runs the same harness
under AddressSanitizer and UndefinedBehaviorSanitizer. This validates the
committed harness source, not FFmpeg/EMSS runtime behavior on a TV.

### Synchronous EMSS append-call timing

The Moonlight-reference arm also measures the wall-clock duration of every synchronous audio `AppendPacket()` call. Its `append_summary` row reports call count, mean, maximum, p95 and p99 in microseconds (`audio_append_call_*`). This is the actual duration of the Samsung API call on the TV, not the simulated FFmpeg latency. It lets the TV run establish whether the output-consumer stage needs its own worker and how much service-time variation EMSS contributes. The measurement is made only in the diagnostic WGT; it does not change the Moonlight streaming path.

### Real-codec Opus transcoder stress test

The `scripts/test-surround-upmix.sh` suite builds and runs
`tests/emss_opus_transcoder_stress_test.cpp` against the production
`wasm/opus_dolby_transcoder.cpp`, vendored FFmpeg 9.0.2 and vendored libopus.
It generates real 5.1 Opus multistream packets with libopus and feeds them to
the production `OpusDolbyTranscoder`.

The test covers:

- 20 ms packet cadence interrupted by 40, 100 and 200 ms pauses.
- Bursts of ten Opus packets followed by 100 ms pauses.
- Per-call wall-clock timing of `Transcode()`, reporting count, mean, p95,
  p99 and maximum in microseconds.
- A five-packet queue capacity as a secondary bound, plus a **strict 100 ms
  age deadline**. Queue admission remains immediate; the test does not wait
  for a target occupancy.
- Expired input is rejected before entering the stateful transcoder. After
  transcoding, each emitted E-AC-3 access unit is checked against the age of
  its oldest represented PCM sample, not merely the arrival time of the
  latest Opus packet.
- The sample-age ledger models the production encoder FIFO using the actual
  `GetOutputFrameSamples()` value. It tracks source-sample timestamps across
  packet and E-AC-3 frame boundaries, including partial frames retained in
  the FIFO.
- Comparison of reject-newest, drop-oldest, flush-pending and
  reset-on-discontinuity under transient and sustained injected worker-service
  overload. Reports include expired inputs/outputs, maximum processing and
  delivered age, missing source duration, maximum source gap, E-AC-3 frames
  containing source gaps, delivered timeline gaps, discarded FIFO duration,
  decoder/encoder resets and recovery time.
- The reset policy calls the real production `Cleanup()` and
  `Initialize()`, thereby recreating decoder, encoder, resampler and FIFO
  state after a modeled discontinuity. The test records the buffered audio
  discarded by that reset.
- Decoding every produced E-AC-3 access unit again, checking the 5.1 frame
  shape, decoded sample duration and prolonged silent-frame runs.
- A separate FFmpeg `libopusdec` state-recovery comparison uses the same real
  multistream packet sequence and a no-loss FFmpeg decode as reference. It
  compares omitted packets, `avcodec_flush_buffers()` and full context
  recreation after two loss intervals.
- An explicit empty-`AVPacket` probe verifies the send/receive API contract:
  FFmpeg treats a packet with null data and zero size as a drain request, not
  as a lost Opus packet. The decoder stops accepting input until flushed or
  reopened; the test asserts this rather than counting a fabricated PLC frame.
- A malformed Opus packet is injected between valid runs. The test records
  whether FFmpeg rejects it at send or receive time and compares continued
  decoding, decoder flush and context recreation. It reports normalized PCM
  error and recovered-frame counts after corruption.

The injected 25 ms worker-service penalty is deliberately separate from the
measured `Transcode()` wall time. It creates repeatable transient and sustained
queue overload so the policy comparison does not depend on host CPU speed.
It must not be interpreted as measured FFmpeg processing cost. The real cost
of each production `Transcode()` invocation is reported independently.

The age deadline is enforced in the model at two points: before processing an
input packet and immediately before delivering each E-AC-3 access unit. The
latter uses the oldest PCM sample represented by that access unit, including
samples retained across calls in the production encoder FIFO. The report
separately identifies input packets that expired before transcoding and
encoded access units that expired after transcoding. A passing assertion
requires that no delivered access unit exceeds 100 ms of source-sample age.

The queue and worker schedule remain deterministic test code, not real OS
threads. The 25 ms service penalty is injected; it does not simulate FFmpeg
CPU execution or Samsung `AppendPacket()`. The sample ledger assumes each
fixture Opus packet contributes 960 decoded samples at 48 kHz, as generated by
this test. The separate state-recovery probe constructs the same FFmpeg
`AVCodecContext` and `OpusHead` multistream configuration used by
`DolbySoftwareDecoder::InitializeOpus()` (including Moonlight's compensated
channel mapping and one decoder thread). It exercises FFmpeg's external
`libopusdec` wrapper. In FFmpeg 9.0.2, `avcodec_send_packet()` interprets an
`AVPacket` with null data and zero size as a drain request; it does not forward
that packet to `libopusdec` as a missing Opus frame. A packet with non-null data
and zero size is rejected. Consequently, this send/receive API does not expose
an empty-packet PLC operation. The test checks the drain state and verifies
recovery by flushing or reopening the context. It does not modify the
production decoder or establish continuity through the full transcoder/EMSS path.

The E-AC-3 check validates decodability, 5.1 layout, decoded duration and
prolonged silence. Source-gap metrics describe discontinuities in the known
fixture timeline; they are not encoder PTS or Samsung presentation-clock
measurements. The harness does not verify physical speaker continuity,
EMSS append timing, or TV performance. It does not modify the live Moonlight
RTP/FEC path, add a worker to production, or change the streaming pipeline.

Run it as part of the existing suite with:

```sh
JOBS=2 bash scripts/test-surround-upmix.sh
```


### Real-thread FFmpeg Opus -> E-AC-3 ownership harness

`audio_ffmpeg_concurrency_harness.cpp` advances the ownership model to real OS
threads and the production `OpusDolbyTranscoder`. It generates a six-channel
multistream Opus fixture with libopus, sends it through the actual FFmpeg
Opus decoder and E-AC-3 encoder, and decodes the E-AC-3 packets delivered by
the consumer to verify that the output is valid 5.1 audio.

The three threads have separate responsibilities:

1. The producer emits one valid 20 ms Opus packet every 20 ms and only accesses
   the bounded input queue.
2. The FFmpeg worker constructs, initializes, calls, and cleans up the
   `OpusDolbyTranscoder`. Both codec contexts and the transcoder's internal
   FIFO/filter state are owned exclusively by this thread.
3. The consumer removes already-produced E-AC-3 packets from an independent
   output queue. Its controlled service delay models a slow synchronous EMSS
   append; it does not call Samsung APIs.

The input queue is limited to five pending packets (100 ms). On capacity
pressure it drops the oldest packet that has not entered FFmpeg. The worker
also rejects an input packet if its monotonic arrival age has exceeded 100 ms
before processing. Neither operation cancels an in-flight transcode or resets
the decoder/encoder.

The output queue has a separate 100 ms duration budget, using 32 ms per
E-AC-3 access unit (1536 samples at 48 kHz). When full, it discards the oldest
already-produced E-AC-3 frame to preserve fresher output. The consumer checks
source-sample age immediately before its simulated append begins. An append
already in flight is not cancelled. Input loss is charged in 20 ms Opus
durations; produced-output loss is charged separately in 32 ms E-AC-3
durations.

A source-sample ledger maps each encoded access unit back to the oldest and
newest Opus source samples represented by its 1536 samples. This lets the
harness measure output age from the monotonic arrival time of the oldest
represented sample, while PTS gaps are measured separately in the media
timeline. The two clocks are never compared directly.

The four real-thread scenarios are:

- `real_threads_normal`: no intentional worker or consumer delay; neither
  queue may discard data.
- `worker_overload_drops_pending_opus`: a 35 ms post-transcode service delay
  creates input pressure; pending Opus is discarded at input capacity. The
  independent E-AC-3 queue must not overflow, although its separate source-age
  guard may still reject an already-produced frame if the input backlog made it
  stale by the time encoding completed.
- `consumer_overload_drops_produced_eac3`: a 55 ms consumer service delay
  creates output pressure; input admission must remain lossless while
  already-produced E-AC-3 is discarded by the independent output-capacity
  policy or by the source-age guard.
- `transient_worker_overload_then_recovery`: the worker is slowed for the
  initial source interval and then returns to normal service. The test
  requires input loss during overload and a streak of at least five recent,
  low-age output frames after recovery.

The injected delays are scheduling pressure applied around real codec work;
they are not claimed to be measured FFmpeg processing times or real EMSS
latencies. The harness verifies actual thread synchronization, real codec
state ownership, real Opus decoding, real E-AC-3 encoding/decoding, independent
queue bounds, and separate loss accounting. It does not link the network/RTP/FEC
path or Samsung EMSS, and cannot establish physical speaker continuity.

The diagnostic workflow reuses the pinned FFmpeg 9.0.2/libopus host build from
`scripts/test-surround-upmix.sh` in a dedicated mode:

```sh
FFMPEG_TEST_ONLY_CONCURRENCY=1 JOBS=2 bash scripts/test-surround-upmix.sh
```

That mode compiles and runs the threaded harness normally, under
AddressSanitizer/UndefinedBehaviorSanitizer, and under ThreadSanitizer. A
ThreadSanitizer runtime failure is a test failure rather than a passing
concurrency result. The ordinary deterministic harnesses remain in the
diagnostic workflow as separate architectural checks.

### Separated Opus-input and produced-output ownership harness

`audio_pipeline_ownership_harness.cpp` adds a second deterministic model focused on
the distinction between work that has **not** entered FFmpeg and audio that FFmpeg
has **already produced**. It models three owners:

1. The receive-side admission path timestamps and enqueues Opus packets. Its
   pending-input age/capacity limits can reject a queued packet before FFmpeg
   sees it. The active FFmpeg call is never cancelled.
2. One serialized FFmpeg worker owns the codec-state sequence. Only accepted
   Opus packets advance that sequence. Dropping queued input does not flush,
   recreate, or otherwise mutate codec state.
3. A separate EMSS consumer drains produced output. Its queue has an independent
   duration budget. If that budget is exhausted, a produced frame is explicitly
   counted as output loss; it is not reclassified as a dropped Opus packet and
   does not roll back or reset FFmpeg state.

Output age is checked immediately before the EMSS append begins: a stale frame that has not yet been submitted can be discarded, but an append already in flight is not treated as cancellable. The modeled delivery timestamp is the append submission time; the completion time only releases output-queue capacity.\n\nThe report keeps separate counters and duration totals for input-age rejection,
input-capacity rejection, produced-output capacity loss, and produced-output
age loss. Assertions check that an input-only overload cannot create output
queue loss, that EMSS-only overload cannot reject input, that FFmpeg processes
exactly the admitted input set, and that neither class of discard implicitly
resets codec state. Output PTS and delivery order remain monotonic.

This is an architectural scheduling model, not an implementation of OS threads
or a real-time queue. It deliberately does not claim that dropping already
encoded E-AC-3 is perceptually harmless: such a drop is an irreversible output
discontinuity and is measured separately. It also does not claim that arbitrary
Opus packet omission is harmless to the decoder; the existing real-codec state
recovery tests remain necessary to decide how the decoder behaves after input
loss. The model's purpose is to prevent those two fundamentally different
operations from being conflated while evaluating queue policies.

The diagnostic workflow compiles this harness with strict C++17 warnings and
runs it alongside the original three-stage model. No production streaming source,
`build-hybrid-wgt.yml`, or `release-stable.yml` is changed.

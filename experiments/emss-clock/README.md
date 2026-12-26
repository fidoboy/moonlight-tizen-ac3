# EMSS Low-Latency Clock Diagnostic

This is an isolated Samsung Tizen WASM Player experiment. It does not link Moonlight,
ESPlus Player, WMP, network streaming, or Moonlight's pacing/synchronization code.

## Test matrix

- A — uniform delivery (1×): the reference schedule, with no intentional timing
  modulation.
- B — mild variation: the same 1,100 packets use a sinusoidal wall-clock deadline
  offset with ±2 ms amplitude and a 250 ms period.
- C — stronger variation: identical to B except for a ±4 ms amplitude.

All three scenarios retain a 1× average delivery rate. The sinusoidal offset
completes 40 cycles across the exact first-to-last packet PTS span (approximately
249.83 ms per cycle), returning to zero at both endpoints. The selected amplitudes
change only worker wall-clock deadlines; PTS, DTS, duration, keyframe flags,
payloads and packet order remain identical. The implementation rejects a schedule
if modulation would make deadlines non-monotonic.

Each scenario uses a fresh EMSS source and submits the same 600 video and 500 audio
packets in the same interleaved PTS order. The nominal deadline for each packet is
derived from its original PTS relative to scenario start; B and C add a sinusoidal
phase offset to that deadline. PTS, DTS, duration, keyframe flags and payloads are
never scaled or rewritten.

The primary video fixture is the 600-access-unit H.264 Annex B stream in
`media/test-video-1080p-5994.h264`. The accompanying
`media/video_manifest.csv` maps each access unit to its byte offset and size and
preserves the MP4 packet PTS, DTS, duration and keyframe flag in a 1/60000 time base.
The WGT preloads both files into its virtual filesystem. The worker validates packet
count, contiguous byte ranges, file size and the ten keyframe flags, then generates
the synthetic PCM fixture. Fixture loading, manifest parsing and PCM generation are
kept off the main thread.
The video track is configured as `avc1.64002a`, 1920×1080, 60 fps (the source cadence
is 60000/1001, approximately 59.94 fps), hardware decoding, layer 1. Packet PTS,
DTS and duration are passed to EMSS as exact rational-timebase conversions; each
packet points to its own Annex B access-unit byte range. No MP4 demuxing occurs on
the TV.

Audio remains synthetic stereo S16 PCM generated in memory at 48 kHz, in 20 ms
packets. AC3 is intentionally not used in this first video-focused phase.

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
`GetCurrentTime()` at a 10 ms target interval while playback is initialized. Both
are timer-driven and therefore best-effort; the CSV timestamps each sample so the
actual interval can be verified rather than assumed. The faster sampling is intended
to test whether the media clock exposes timing variation at the 4 Hz modulation
frequency; it does not presume that the API's returned clock has millisecond
resolution. The CSV stores every sample. This clock is a pipeline-clock observation, not a measurement of physical
display or speaker output. Synchronous append acceptance/errors are scenario-specific.
The worker reports mean and maximum delivery-deadline lateness, plus aggregate
absolute interval error between actual consecutive packet-submission instants and
the corresponding consecutive scheduled deadlines. Interval-error mean, RMS,
maximum, p95 and p99 are reported. These metrics quantify how faithfully the worker
realized the requested schedule; they do not measure decoder or presentation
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

All three scenarios submit the same ten-second media timeline over approximately
ten seconds. After the final packet submission, every scenario waits a further five
seconds without appending packets. During the run and post-submission interval, the
main thread samples GetCurrentTime() every 50 ms. The CSV marks scenario start,
jitter amplitude and cycle count, end of packet submission, observation completion,
deadline-lateness aggregates and append results. This permits comparison of clock
response against the imposed timing modulation. Do not start another scenario until
the current scenario reports scenario_end; doing so cancels the current run and its
observation interval.

The experiment deliberately does not emit one log line per packet, so logging and
DOM updates are removed from the packet-delivery path. The delivery-rate variants
change only worker wall-clock deadlines; all packet timestamps and media data remain
identical.

## Build and TV procedure

The dedicated GitHub Actions workflow uses the existing
`ghcr.io/fidoboy/moonlight-tizen-build-env:6.1-v6` image to compile and sign a development
WGT. It does not invoke or modify the Moonlight build/release workflows.

Install the WGT on a Samsung TV with WASM Player support. Launch the app, wait for
the worker-based setup to complete, run A, B and C separately, then exit with the Exit
button or remote Back key. The complete log is written automatically to private app
storage. Record the TV model, Tizen version and WASM Player API version alongside
the CSV.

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

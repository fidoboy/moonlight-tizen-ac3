# EMSS Low-Latency Clock Diagnostic

This is an isolated Samsung Tizen WASM Player experiment. It does not link Moonlight,
ESPlus Player, WMP, network streaming, or Moonlight's pacing/synchronization code.

## Test matrix

- A — full real-time fixture: all 600 real H.264 access units and 500 synthetic PCM
  packets are interleaved by PTS and scheduled against a monotonic wall-clock timeline.
- B — video before audio: the first six real video packets are appended before the
  first three audio packets; each individual track remains monotonic, but the audio
  PTS values are older than the video timeline at the point they are appended.
- C — audio before video: the first three audio packets precede the first six real
  video packets, reversing the initial track-registration append order.

The primary video fixture is the 600-access-unit H.264 Annex B stream in
`media/test-video-1080p-5994.h264`. The accompanying
`media/video_manifest.csv` maps each access unit to its byte offset and size and
preserves the MP4 packet PTS, DTS, duration and keyframe flag in a 1/60000 time base.
The WGT preloads both files into its virtual filesystem. At startup the application
validates packet count, contiguous byte ranges, file size and the ten keyframe flags.
The video track is configured as `avc1.64002a`, 1920×1080, 60 fps (the source cadence
is 60000/1001, approximately 59.94 fps), hardware decoding, layer 1. Packet PTS,
DTS and duration are passed to EMSS as exact rational-timebase conversions; each
packet points to its own Annex B access-unit byte range. No MP4 demuxing occurs on
the TV.

Audio remains synthetic stereo S16 PCM generated in memory at 48 kHz, in 20 ms
packets. AC3 is intentionally not used in this first video-focused phase.

Initialization deliberately follows the current Moonlight canary threading model:
after SetSrc(), the test waits for OnSourceClosed(); it starts a pthread that registers the PCM audio track and then the video track.
When API-level-3 capability (has_decoding_mode) is present, each track uses
AddTrack(config, callback), and the worker waits for each completion callback; otherwise
it uses the synchronous overload for each track. The worker then requests source Open(),
waits for the open-pending/open event, and requests HTMLMediaElement Play().

The build enables Emscripten pthreads and packages the generated emss-clock.worker.js.
This is intentional: a WGT without the worker artifact would not reproduce Moonlight's
threaded runtime.

Every scenario selection starts with a fresh EMSS source and fresh audio/video tracks.
If a scenario is still running, its scheduled append callbacks are invalidated, the
current source is closed, the media element is detached, and the old tracks/source are
destroyed before the replacement source is attached and opened. A later selection
during teardown replaces the pending scenario, so the most recent selection runs next.
This prevents a stalled or long-running scenario from blocking subsequent tests and
prevents timestamp resets from being appended to an already-advanced media timeline.

B and C are deliberately short ordering probes (six video packets and three audio
packets), not sustained-playback tests. A is the sustained ten-second interleaved test.

The CSV records local monotonic time, packet PTS/DTS/duration, immediate append result,
and HTMLMediaElement GetCurrentTime before and after each append. For video, CSV times
are converted to microseconds for readability; the actual EMSS packet receives the
manifest timestamps in their original 1/60000 time base. These readings are
pipeline-clock observations, not measurements of physical display or speaker output.

## Build and TV procedure

The dedicated GitHub Actions workflow uses the existing
ghcr.io/fidoboy/moonlight-tizen-build-env:6.1-v6 image to compile and sign a development
WGT. It does not invoke or modify the Moonlight build/release workflows.

Install the WGT on a Samsung TV with WASM Player support. Launch the app, wait for
"EMSS source open", run A, B and C separately, then exit with the Exit button or remote Back key. The complete log is written automatically to private app storage.
Record the TV model, Tizen version and WASM Player API version alongside the CSV.


## Retrieving diagnostics from the TV

The app creates a uniquely named CSV file in the Tizen private application data directory. With the app closed, retrieve the directory using SDB (replace the package ID if it differs on the installed build):

```powershell
.\\sdb.exe pull /home/owner/apps_rw/EmssDiag01/data/diagnostics/ .\\diagnostics\\
```

The app ID is `EmssDiag01.EmssClock`; the package ID used for the SDB directory is `EmssDiag01`. The exact resolved path is also displayed in the app status line. The filesystem API's `wgt-private` root maps to the app's private data area; the path should be confirmed on the TV before relying on the example SDB path.

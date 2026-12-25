# EMSS Low-Latency Clock Diagnostic

This is an isolated Samsung Tizen WASM Player experiment. It does not link Moonlight,
ESPlus Player, WMP, network streaming, or Moonlight's pacing/synchronization code.

## Test matrix

- A — ordered PTS: audio and video packets use a common increasing timeline.
- B — cross-track older PTS: each track remains monotonic, but audio packets are
  appended after video packets with lower PTS values.
- C — reverse append order: same timestamps as A, with audio/video call order inverted.

The video fixture is a valid H.264 Baseline IDR access unit stored as base64 in `sample.h264.b64`; the workflow restores it and verifies its SHA-256. It is generated once, so subsequent builds do not install or invoke FFmpeg.
It is intentionally repeated as keyframes so no inter-frame reference or B-frame
reordering affects the timing experiment. Audio is stereo S16 PCM generated in memory
at 48 kHz.

Initialization deliberately follows the current Moonlight canary threading model:
after SetSrc(), the test waits for OnSourceClosed(); it starts a pthread that registers the PCM audio track and then the video track.
When API-level-3 capability (has_decoding_mode) is present, each track uses
AddTrack(config, callback), and the worker waits for each completion callback; otherwise
it uses the synchronous overload for each track. The worker then requests source Open(),
waits for the open-pending/open event, and requests HTMLMediaElement Play().

The build enables Emscripten pthreads and packages the generated emss-clock.worker.js.
This is intentional: a WGT without the worker artifact would not reproduce Moonlight's
threaded runtime.

The CSV records local monotonic time, packet PTS/DTS/duration, immediate append result,
and HTMLMediaElement GetCurrentTime before and after each append. These readings are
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

# EMSS clock diagnostic media

This directory contains a short H.264/AC-3 test sample and elementary-stream
extracts intended for analysis and repeatable experiments with the
[EMSS clock diagnostic](../README.md).

These files are test inputs. They are **not currently wired into the WGT**;
the diagnostic's existing packet-generation and append path must be adapted
before these assets can be used as an MP4-derived EMSS stream.

## Files

- `video_manifest.csv` — packet index, byte offset/size, original MP4 PTS/DTS/duration (time base 1/60000), and keyframe flag for each of the 600 Annex B access units. The diagnostic uses this manifest to submit each access unit separately to EMSS.

| File | Size | Contents |
|---|---:|---|
| `test-video-1080p-5994-ac3-51.mp4` | 9,174,978 bytes | MP4 container with H.264 video and AC-3 audio |
| `test-video-1080p-5994.h264` | 8,687,268 bytes | H.264 elementary stream in Annex B format |
| `test-audio-ac3-48khz-51.ac3` | 480,768 bytes | AC-3 elementary stream |

## Verified media properties

### Video

- Codec: H.264 / AVC, High profile, level 4.2.
- MP4 codec identifier: `avc1.64002a`.
- Resolution: 1920 × 1080.
- Frame rate: approximately 59.94 fps (600 frames; 10.01 s).
- Pixel format: `yuv420p`, 8-bit.
- No B-frames; PTS and DTS coincide in the MP4.
- GOP/keyframe interval: 60 frames, approximately 1.001 s.
- Ten IDR access points were verified in the Annex B stream.
- SPS and PPS NAL units are present; the stream contains 11 of each.
- The MP4 uses AVC length-prefixed NAL units with a four-byte length field.
  The `.h264` file was extracted with FFmpeg's `h264_mp4toannexb`
  bitstream filter, which converts the stream to Annex B framing.

The source was a 3840 × 2160 HEVC Main 10, 59.94 fps video tagged with
BT.2020/PQ colour metadata. It was scaled and converted to 8-bit
`yuv420p`. The output still carries BT.2020/PQ colour tags. Therefore,
do not assume this sample is SDR or treat its colour metadata as proof that
the 10-bit HDR source was converted through a colour-managed HDR-to-SDR
transform. The sample is intended primarily for encoded-packet and timing
experiments.

### Audio

- Codec: AC-3.
- Sample rate: 48,000 Hz.
- Channel count/layout: 6 channels, 5.1(side).
- Bit rate: 384 kbit/s.
- 313 AC-3 frames/packets; each AC-3 frame is 1,536 bytes.

**Important:** the source file's audio was AAC stereo. The AC-3 5.1 track
was encoded from that stereo source with six output channels. It is an
upmix, not an original discrete 5.1 recording, and must not be used as
evidence of genuine multichannel source content.

## Reproduction

The test MP4 was generated from a local source file named
`videotest.mp4` using:

```powershell
.\ffmpeg.exe -t 10 -i videotest.mp4 -vf "scale=1920:1080,format=yuv420p" -c:v libx264 -g 60 -bf 0 -x264-params repeat-headers=1:scenecut=0 -c:a ac3 -ac 6 -b:a 384k output_1080p_5.1.mp4
```

The command preserves the source frame rate (approximately 59.94 fps).
It encodes the stereo source audio to a six-channel AC-3 stream; this does
not create discrete surround information.

The elementary streams were extracted without re-encoding:

```powershell
.\ffmpeg.exe -i output_1080p_5.1.mp4 -map 0:v:0 -c:v copy -bsf:v h264_mp4toannexb -f h264 video.264
.\ffmpeg.exe -i output_1080p_5.1.mp4 -map 0:a:0 -c:a copy -f ac3 audio.ac3
```

Packet and frame inspection was performed with FFprobe. The MP4 contains
600 video packets and 313 audio packets. In the MP4, video packet PTS and
DTS are equal, and each video packet has a duration of 1,001 ticks in a
1/60,000 time base (approximately 16.683 ms). The standalone H.264 stream
does not retain container timestamps; its packet PTS/DTS are consequently
reported as unavailable by FFprobe.

The MP4 audio track has encoder delay/skip-sample metadata. The extracted
raw AC-3 elementary stream does not retain MP4 container timestamps or
that container-level skip-sample metadata. Account for this if reconstructing
the original audio timeline.

## SHA-256

Hashes verified for the elementary-stream files:

| File | SHA-256 |
|---|---|
| `test-video-1080p-5994.h264` | `966609B7355AE31A564BE47151ED8ED026C4810F91F185D0C3C622B1B6AE1E28` |
| `test-audio-ac3-48khz-51.ac3` | `C8C4BE12923CB7380A6417D7D393DC7684932AE3BD0D6C9EDB7F030565DFD345` |

The MP4 SHA-256 has not yet been recorded. Git blob IDs are not substitutes
for file SHA-256 checksums.

## Source and licensing

The source file used to create this sample was a local file named
`videotest.mp4`; its original source URL, author, and licence have not
been established in this diagnostic record. The generated files therefore
must not be assumed to be freely redistributable. Confirm the source
licence and redistribution rights before treating this media as a
publicly reusable test fixture.

The original source file is not included in this directory.

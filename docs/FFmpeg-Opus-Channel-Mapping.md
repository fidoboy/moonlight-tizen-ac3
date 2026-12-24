# FFmpeg Opus 5.1 channel-mapping compensation

## Scope

This note records a verified property of the autonomous laboratory pipeline on the
vendored FFmpeg 9.0.2 build when using its external `libopus` decoder and a
six-channel OpusHead with mapping family 255. It is not a general Opus mapping
rule and must not be copied to another decoder or FFmpeg version without
re-running the channel-identity test.

## Observed decoder behavior

The laboratory encoder uses the Sunshine-style 5.1 arrangement:

- Four Opus elementary streams, two coupled streams.
- Encoder mapping: `{0, 1, 2, 3, 4, 5}`.
- Intended channel order: FL, FR, FC, LFE, BL, BR.

In FFmpeg 9.0.2 `libavcodec/libopusdec.c`, the external libopus decoder
reorders the six-channel mapping using the six-channel Vorbis offset:

```text
{0, 2, 1, 5, 3, 4}
```

The decoder applies that permutation when constructing the mapping array for
multichannel Opus. With an identity mapping in OpusHead, the measured output
does not retain the intended channel identity: the 300-Hz FR test tone is
reported in the FC plane, and the FR plane is silent.

## Verified compensation

For this exact decoder path, supply the inverse permutation in OpusHead:

```text
Encoder mapping:             {0, 1, 2, 3, 4, 5}
FFmpeg OpusHead mapping:     {0, 2, 1, 4, 5, 3}
FFmpeg decoder permutation: {0, 2, 1, 5, 3, 4}
Effective mapping:           {0, 1, 2, 3, 4, 5}
```

The autonomous test generates a distinct sine tone on every input channel
(FL 200 Hz, FR 300 Hz, FC 400 Hz, LFE 500 Hz, BL 600 Hz, BR 700 Hz). It then
checks channel identity after FFmpeg/libopus decoding and again after the
384-kbps E-AC-3 encode/decode round trip. All six tones remain in their
original channels. The measured output amplitudes are close to the decoded
Opus amplitudes.

## Laboratory pipeline and next test

`tests/opus_eac3_autonomous_pipeline_test.cpp` is intentionally independent
of Moonlight headers, classes and production source. It uses libopus to create
multistream packets, FFmpeg's external libopus decoder, the FFmpeg E-AC-3
encoder and decoder, and (in the second phase) an independently assembled
FFmpeg filter graph matching the production graph:

```text
abuffer -> pan("stereo|c0=FL|c1=FR") -> surround -> abuffersink
```

The filter settings under test are `chl_in=stereo`, 5.1-back output,
`lfe=1`, `win_size=1024`, and `overlap=0.5`. The second-phase input has
signal only in FL and FR; FC, LFE, BL and BR are silent. Its 440-Hz tone is
checked after the E-AC-3 round trip in FL, FR, FC, BL and BR. LFE is reported
but is not required to contain that tone.

Run the complete laboratory with:

```sh
JOBS=2 scripts/test-surround-upmix.sh
```

## Applying this in Moonlight

Do not change the production encoder mapping. The compensation belongs in the
OpusHead mapping passed to this specific FFmpeg external libopus decoder path.
Before production adoption, confirm that Moonlight constructs the same OpusHead
and uses the same FFmpeg decoder implementation/version. Preserve the six-tone
channel-identity test as a regression test. No production code is changed by
this laboratory note or its autonomous test.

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

## General compensation algorithm

Do not hardcode the inverse mapping as though the incoming mapping were always
identity. Let:

- `M` be the six-entry mapping received from the host/OpusHead before the
  FFmpeg-specific compensation.
- `V = {0, 2, 1, 5, 3, 4}` be FFmpeg's fixed six-channel Vorbis offset.
- `H` be the mapping written into the OpusHead consumed by this FFmpeg
  decoder.

FFmpeg constructs its effective mapping as `E[ch] = H[V[ch]]`. To preserve
the actual incoming mapping for any valid six-channel permutation, require
`E[ch] = M[ch]`. Thus:

```text
H[V[ch]] = M[ch]
H[j]     = M[inverse(V)[j]]
```

The inverse of this fixed Vorbis permutation is
`inverse(V) = {0, 2, 1, 4, 5, 3}`. The algorithm must calculate the inverse
(or use that verified fixed inverse) and apply it to the mapping actually
received. It must validate that each non-silent entry references a coded stream in
`0..5`; Opus's `255` silent-channel marker is preserved. The compensation
reorders mapping entries; it does not require the host mapping itself to be a
permutation, and it must not assume `M = {0,1,2,3,4,5}`.

The laboratory now checks the composition for **all 720 possible six-channel
permutations**, in addition to tests for the silent-channel marker and an
out-of-range coded-stream index. This proves the compensation rule
algebraically for every six-channel permutation, rather than just the identity
example. The shared implementation is
`moonlight-common-c/src/FfmpegOpusMapping.h`; both WMP and EMSS/WASM call it
when constructing the OpusHead for FFmpeg. The current correction is
intentionally limited to six-channel Opus; other channel counts are copied
unchanged pending separate validation.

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
signal only in FL and FR; FC, LFE, BL and BR are silent. A 440-Hz programme
tone is checked after the E-AC-3 round trip in FL, FR, FC, BL and BR. An
additional 80-Hz bass component in the same stereo programme must be present
in the synthesized LFE channel. The test requires measurable signal in all
six E-AC-3 channels after decoding.

Run the complete laboratory with:

```sh
JOBS=2 scripts/test-surround-upmix.sh
```

## Production integration

The shared compensation helper is used by both production Opus-to-E-AC-3
transcoders:

- WMP native backend: `wmp/engine/mlclient/opus_eac3_transcoder.cpp`.
- EMSS/WASM backend: `wasm/opus_dolby_transcoder.cpp`.

The validated surround graph is
`abuffer -> pan("stereo|c0=FL|c1=FR") -> surround -> abuffersink`,
with `chl_in=stereo`, the configured 5.1 output layout, `lfe=1`,
`win_size=1024`, and `overlap=0.5`. Both backends use this graph for the
manual upmix request. The existing runtime enable/disable control remains
unchanged; when disabled, decoded multichannel PCM continues through the
existing bypass path.

The regression harness now exercises the real WMP and EMSS transcoders with
six-channel Opus whose programme is present only in FL/FR, and checks the
E-AC-3 decode for the five main-channel programme plus synthesized 80-Hz LFE.
The independent autonomous test remains the reference for the algorithm and
the mapping composition.

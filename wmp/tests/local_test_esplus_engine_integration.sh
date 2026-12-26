#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

python3 - "$ROOT" "$TMP/fixture_index.h" <<'PY'
import json
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
output = pathlib.Path(sys.argv[2])
streams = [
    ("video", "LFE-SBR-video-index.json", "h264", "LFE-SBR-video.h264"),
    ("audio", "LFE-SBR-ac3-index.json", "ac3", "LFE-SBR-audio.ac3"),
    ("opus", "LFE-SBR-opus-index.json", "opus", "LFE-SBR-audio.opus"),
]
lines = ['#include "local_test_esplus.h"', '#include <stddef.h>']
for name, index_name, codec, media_name in streams:
    document = json.loads((root / "res" / index_name).read_text())
    media_size = (root / "res" / media_name).stat().st_size
    if document.get("codec") != codec or document.get("time_unit") != "microseconds":
        raise SystemExit(f"unexpected fixture metadata: {index_name}")
    if document.get("media_size") != media_size:
        raise SystemExit(f"fixture size mismatch: {media_name}")
    packets = document["packets"]
    if len(packets) != document.get("packet_count"):
        raise SystemExit(f"fixture packet count mismatch: {index_name}")
    lines.append(f"static const ml_local_esplus_packet_index fixture_{name}_index[] = {{")
    expected = 0
    for packet in packets:
        pos, size = packet["pos"], packet["size"]
        if pos != expected or size <= 0 or pos + size > media_size:
            raise SystemExit(f"non-contiguous packet index: {index_name}")
        expected += size
        keyframe = 1 if packet.get("flags", "").startswith("K") else 0
        lines.append(
            "    {%d, %d, %dLL, %dLL, %dLL, %d, %d, %d}," % (
                pos, size, packet["pts_us"], packet["dts_us"],
                packet["duration_us"], keyframe,
                int(packet.get("skip_samples", 0)),
                int(packet.get("discard_padding_samples", 0))))
    if expected != media_size:
        raise SystemExit(f"index does not cover media: {index_name}")
    lines.append("};")
    lines.append(f"static const size_t fixture_{name}_count = sizeof(fixture_{name}_index) / sizeof(fixture_{name}_index[0]);")
opus_index = json.loads((root / "res" / "LFE-SBR-opus-index.json").read_text())
if opus_index.get("sample_rate") != 48000 or opus_index.get("channels") != 6:
    raise SystemExit("Opus fixture must be 48 kHz 5.1")
if opus_index["packets"][0]["duration_us"] != 5000:
    raise SystemExit("ESPlus Opus fixture must use 5 ms packets")
if opus_index["packets"][0]["pts_us"] != -3000:
    raise SystemExit("unexpected Opus initial packet timestamp")
opus_head = bytes.fromhex(opus_index["codec_data_hex"])
if not opus_head.startswith(b"OpusHead") or len(opus_head) != opus_index["codec_data_size"]:
    raise SystemExit("invalid OpusHead fixture")
if opus_index["opus_head"]["pre_skip"] != int.from_bytes(opus_head[10:12], "little"):
    raise SystemExit("OpusHead pre-skip metadata mismatch")
if opus_head[9] != 6 or opus_head[18] != 1 or len(opus_head) != 27:
    raise SystemExit("OpusHead must describe 5.1 mapping family 1")
if (opus_head[19], opus_head[20], list(opus_head[21:27])) != (
        4, 2, [0, 4, 1, 2, 3, 5]):
    raise SystemExit("unexpected Opus multistream mapping")
last = opus_index["packets"][-1]
discard = int(last.get("discard_padding_samples", 0))
expected_duration = last["coded_duration_us"] - (
    discard * 1_000_000 + opus_index["sample_rate"] // 2
) // opus_index["sample_rate"]
if discard <= 0 or last["duration_us"] != expected_duration:
    raise SystemExit("Opus final packet duration does not apply discard padding")
lines.append("static const unsigned char fixture_opus_head[] = {")
for start in range(0, len(opus_head), 12):
    lines.append("    " + ", ".join(str(value) for value in opus_head[start:start + 12]) + ",")
lines.append("};")
lines.append("static const size_t fixture_opus_head_size = sizeof(fixture_opus_head);")
output.write_text("\n".join(lines) + "\n")
PY

cc -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra \
  -ffunction-sections -fdata-sections -pthread \
  -I"$ROOT/common" \
  -I"$ROOT/wmp/service/src" \
  -I"$ROOT/wmp/engine/mlclient" \
  -I"$ROOT/h264bitstream" \
  -I"$TMP" \
  "$ROOT/wmp/tests/local_test_esplus_engine_integration.c" \
  "$ROOT/common/local_test_feeder.c" \
  "$ROOT/common/audio_route_policy.c" \
  "$ROOT/h264bitstream/h264_nal.c" \
  "$ROOT/h264bitstream/h264_sei.c" \
  "$ROOT/h264bitstream/h264_stream.c" \
  -Wl,--gc-sections -pthread -ldl -lm \
  -o "$TMP/esplus-engine-integration"

cc -std=c11 -Wall -Wextra -Werror -shared -fPIC -DFAKE_ECORE_CORE \
  "$ROOT/wmp/tests/local_test_esplus_fake_ecore.c" -o "$TMP/libecore.so.1"
cc -std=c11 -Wall -Wextra -Werror -shared -fPIC -DFAKE_ECORE_WL2 \
  "$ROOT/wmp/tests/local_test_esplus_fake_ecore.c" -o "$TMP/libecore_wl2.so.1"

for codec in ac3 opus; do
  LD_LIBRARY_PATH="$TMP${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$TMP/esplus-engine-integration" "$ROOT" "$codec"
done

#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

cc -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra \
  -ffunction-sections -fdata-sections -pthread \
  -I"$ROOT/common" \
  -I"$ROOT/wmp/service/src" \
  -I"$ROOT/wmp/engine/mlclient" \
  -I"$ROOT/h264bitstream" \
  "$ROOT/wmp/tests/local_test_esplus_core_harness.c" \
  "$ROOT/common/audio_route_policy.c" \
  -Wl,--gc-sections -ldl -o "$TMP/esplus-core-harness"

"$TMP/esplus-core-harness"

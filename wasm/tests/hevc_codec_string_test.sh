#!/bin/sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)"
CXX="${CXX:-c++}"
BIN="${TMPDIR:-/tmp}/hevc_codec_string_test"
"$CXX" -std=c++11 -Wall -Wextra -Werror -I"$ROOT/wasm" \
  "$ROOT/wasm/tests/hevc_codec_string_test.cpp" -o "$BIN"
"$BIN"

#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
COMMON=(-std=c11 -Wall -Wextra -Werror -pthread -D_POSIX_C_SOURCE=200809L -I"$ROOT/common")
"$CC" "${COMMON[@]}" "$ROOT/common/local_test_feeder.c" \
  "$ROOT/wmp/tests/local_test_feeder_test.c" -o "$TMP/local-test-feeder"
timeout 10s "$TMP/local-test-feeder"

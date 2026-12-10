#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
SOURCE="$ROOT/wmp/engine/mlclient/nudge_obs.c"
TEST="$ROOT/wmp/tests/nudge_obs_test.c"
COMMON=(-std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/wmp/engine/mlclient")

build_and_run() {
  local name="$1"
  shift
  echo "::group::Build NUDGE observer tests ($name)"
  "$CC" "${COMMON[@]}" "$@" "$SOURCE" "$TEST" -o "$TMP/nudge-obs-test"
  echo "::endgroup::"
  "$TMP/nudge-obs-test"
}

build_and_run normal
build_and_run address-sanitizer -fsanitize=address -fno-omit-frame-pointer
build_and_run undefined-behavior-sanitizer -fsanitize=undefined -fno-omit-frame-pointer

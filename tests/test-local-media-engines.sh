#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
POLICY_TMP="$(mktemp -d)"
trap 'rm -rf "$POLICY_TMP"' EXIT
cc -std=c11 -Wall -Wextra -Werror -I"$ROOT/common" \
  "$ROOT/common/audio_route_policy.c" "$ROOT/tests/audio_route_policy_test.c" \
  -o "$POLICY_TMP/audio-route-policy-test"
"$POLICY_TMP/audio-route-policy-test"
python3 "$ROOT/tests/local_media_engine_contract_test.py"
bash "$ROOT/wmp/tests/local_test_feeder_test.sh"
# Exercises both ESPlus ABI families with dynamically loaded mock libraries,
# including asynchronous callback delivery and unknown callback values.
bash "$ROOT/wmp/tests/wmp_esplus_abi_test.sh"

# Compile and execute the SDK-independent event seam used by the real EMSS listeners.
EMSS_TMP="$(mktemp -d)"
trap 'rm -rf "$EMSS_TMP"' EXIT
c++ -std=c++14 -Wall -Wextra -Werror -pthread \
  "$ROOT/wasm/tests/local_test_emss_lifecycle_test.cpp" \
  -o "$EMSS_TMP/emss-lifecycle-test"
"$EMSS_TMP/emss-lifecycle-test"
# Exercise the production ESPlus core's callback, packet hand-off and teardown paths.
bash "$ROOT/wmp/tests/local_test_esplus_core_harness.sh"
# Run the complete production worker, feeder and teardown against mocked firmware.
bash "$ROOT/wmp/tests/local_test_esplus_engine_integration.sh"

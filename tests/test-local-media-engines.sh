#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
python3 "$ROOT/tests/local_media_engine_contract_test.py"
bash "$ROOT/wmp/tests/local_test_feeder_test.sh"
# Exercises both ESPlus ABI families with dynamically loaded mock libraries,
# including asynchronous callback delivery and unknown callback values.
bash "$ROOT/wmp/tests/wmp_esplus_abi_test.sh"

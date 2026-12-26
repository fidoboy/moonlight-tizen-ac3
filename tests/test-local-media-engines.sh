#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
python3 "$ROOT/tests/local_media_engine_contract_test.py"
bash "$ROOT/wmp/tests/local_test_feeder_test.sh"

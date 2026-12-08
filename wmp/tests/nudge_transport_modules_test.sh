#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
CC_LIST="${CC_LIST:-gcc clang}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
COMMON="-std=c11 -Wall -Wextra -Werror -pedantic -O2"

for CC in $CC_LIST; do
    command -v "$CC" >/dev/null 2>&1 || {
        echo "SKIP: $CC not installed" >&2
        continue
    }
    echo "== $CC: isolated NUDGE modules =="
    "$CC" $COMMON -I"$ROOT/wmp/engine/mlclient" \
        "$ROOT/wmp/engine/mlclient/nudge_seek_event.c" \
        "$ROOT/wmp/tests/nudge_seek_event_test.c" \
        -o "$TMP/nudge_seek_event_test"
    "$TMP/nudge_seek_event_test"

    "$CC" $COMMON -pthread -I"$ROOT/wmp/engine/mlclient" \
        "$ROOT/wmp/engine/mlclient/nudge_obs.c" \
        "$ROOT/wmp/engine/mlclient/nudge_obs_queue.c" \
        "$ROOT/wmp/tests/nudge_obs_queue_test.c" \
        -lm -o "$TMP/nudge_obs_queue_test"
    "$TMP/nudge_obs_queue_test"

    "$CC" $COMMON -pthread -I"$ROOT/wmp/engine/mlclient" \
        "$ROOT/wmp/engine/mlclient/nudge_obs.c" \
        "$ROOT/wmp/engine/mlclient/nudge_obs_queue.c" \
        "$ROOT/wmp/engine/mlclient/nudge_obs_transport.c" \
        "$ROOT/wmp/engine/mlclient/nudge_seek_event.c" \
        "$ROOT/wmp/tests/nudge_obs_transport_test.c" \
        -lm -o "$TMP/nudge_obs_transport_test"
    "$TMP/nudge_obs_transport_test"

    for SAN in address undefined thread; do
        echo "== $CC: $SAN sanitizer =="
        "$CC" -std=c11 -Wall -Wextra -Werror -pedantic -O1 -g \
            -fsanitize="$SAN" -fno-omit-frame-pointer \
            -I"$ROOT/wmp/engine/mlclient" \
            "$ROOT/wmp/engine/mlclient/nudge_seek_event.c" \
            "$ROOT/wmp/tests/nudge_seek_event_test.c" \
            -o "$TMP/nudge_seek_event_$SAN"
        "$TMP/nudge_seek_event_$SAN"

        "$CC" -std=c11 -Wall -Wextra -Werror -pedantic -O1 -g \
            -pthread -fsanitize="$SAN" -fno-omit-frame-pointer \
            -I"$ROOT/wmp/engine/mlclient" \
            "$ROOT/wmp/engine/mlclient/nudge_obs.c" \
            "$ROOT/wmp/engine/mlclient/nudge_obs_queue.c" \
            "$ROOT/wmp/tests/nudge_obs_queue_test.c" \
            -lm -o "$TMP/nudge_obs_queue_$SAN"
        "$TMP/nudge_obs_queue_$SAN"

        "$CC" -std=c11 -Wall -Wextra -Werror -pedantic -O1 -g \
            -pthread -fsanitize="$SAN" -fno-omit-frame-pointer \
            -I"$ROOT/wmp/engine/mlclient" \
            "$ROOT/wmp/engine/mlclient/nudge_obs.c" \
            "$ROOT/wmp/engine/mlclient/nudge_obs_queue.c" \
            "$ROOT/wmp/engine/mlclient/nudge_obs_transport.c" \
        "$ROOT/wmp/engine/mlclient/nudge_seek_event.c" \
            "$ROOT/wmp/tests/nudge_obs_transport_test.c" \
            -lm -o "$TMP/nudge_obs_transport_$SAN"
        "$TMP/nudge_obs_transport_$SAN"
    done
done

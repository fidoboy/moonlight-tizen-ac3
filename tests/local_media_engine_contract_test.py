#!/usr/bin/env python3
"""Source-contract checks for the isolated local EMSS and ESPlus test engines.

These checks do not emulate Samsung EMSS or ESPlus. They verify production
isolation, worker, callback, A/V feeder, and teardown contracts. The common
feeder's runtime behavior is exercised by wmp/tests/local_test_feeder_test.sh.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

def require(condition, message):
    if not condition:
        raise AssertionError(message)

def body(source, start, end):
    a = source.find(start)
    require(a >= 0, f"missing source marker: {start}")
    b = source.find(end, a + len(start))
    require(b >= 0, f"missing end marker after: {start}")
    return source[a:b]

emss = (ROOT / "wasm/local_test_emss.cpp").read_text()
esplus = (ROOT / "wmp/engine/mlclient/local_test_esplus.c").read_text()
feeder = (ROOT / "common/local_test_feeder.c").read_text()

require("pthread_create(&m_worker, nullptr, workerEntry, this)" in emss,
        "EMSS local test must create its own worker")
require("ml_local_test_feeder_start(&m_feeder, &config)" in emss and
        "ml_local_test_feeder_join(&m_feeder)" in emss,
        "EMSS worker must own feeder start/join")
require("config.video = m_videoPackets.data()" in emss and
        "config.audio = m_audioPackets.data()" in emss,
        "EMSS feeder must receive both elementary streams")
require(emss.count("AppendPacketAsync(emssPacket)") == 2,
        "EMSS audio and video must both use AppendPacketAsync")
require("OnSessionIdChanged(SessionId id)" in emss and
        "m_videoSession.load()" in emss and "m_audioSession.load()" in emss,
        "EMSS packet submission must use current per-track session IDs")
for callback in ("OnSourceOpen()", "OnSourceClosed()", "OnTrackOpen()",
                 "OnTrackClosed(", "OnAppendError("):
    require(callback in emss, f"EMSS lifecycle callback missing: {callback}")
require("pthread_join(self->m_worker, nullptr)" in emss and
        "!self->m_sourceClosed.load()" in emss,
        "EMSS teardown must wait for worker and source-close notification")
require("m_feeder.result < 0" in emss,
        "EMSS worker must propagate feeder submission failures")
append_error = body(emss, "void setAppendError(", "void setTrackOpen(")
require("ml_local_test_feeder_stop(&m_feeder)" in append_error,
        "asynchronous EMSS append errors must interrupt pending feeder waits")
for forbidden in ("StartStream(", "StartSessionV2(", "LiStartConnection("):
    require(forbidden not in emss,
            f"EMSS local test must not call {forbidden}")

require("pthread_create(&g_test.worker, NULL, worker_main, &g_test)" in esplus,
        "ESPlus local test must create its own worker")
require("feeder_config.video = test->video_packets + feeder_video_start" in esplus and
        "feeder_config.audio = test->audio_packets + feeder_audio_start" in esplus,
        "ESPlus feeder must receive both elementary streams")
for callback in ("callback_ready", "callback_prepared", "callback_error",
                 "callback_conflict"):
    require(callback in esplus, f"ESPlus callback missing: {callback}")
for operation in ("wmp_esplus_adapter_bind(", "wmp_esplus_adapter_open(",
                  "wmp_esplus_adapter_prepare_async(",
                  "wmp_esplus_adapter_start(", "wmp_esplus_adapter_submit("):
    require(operation in esplus, f"ESPlus lifecycle operation missing: {operation}")
require("ml_local_test_feeder_stop(&g_test.feeder)" in esplus and
        "pthread_join(g_test.worker, NULL)" in esplus,
        "ESPlus stop must interrupt feeder and join its worker")
error_handler = body(esplus, "static void set_error(", "static int wait_for(")
require("ml_local_test_feeder_stop(&test->feeder)" in error_handler,
        "asynchronous ESPlus errors must interrupt pending feeder waits")
require("callbacks_inflight" in esplus and
        "while (atomic_load_explicit(&test->callbacks_inflight" in esplus and
        "callback_leave(test)" in esplus,
        "ESPlus teardown must quiesce in-flight callbacks before destroying player state")
teardown = body(esplus, "static void teardown_player(", "static void *worker_main(")
ordered = [
    "ml_local_test_feeder_stop(", "ml_local_test_feeder_join(",
    "ml_local_test_feeder_destroy(", "wmp_esplus_adapter_stop(",
    "wmp_esplus_adapter_close(", "wmp_esplus_adapter_destroy(",
    "wmp_esplus_adapter_unbind(", "wmp_esplus_close(", "cleanup_payloads("
]
positions = [teardown.find(token) for token in ordered]
require(all(p >= 0 for p in positions) and positions == sorted(positions),
        "ESPlus teardown must stop/join feeder before player close and payload release")
for forbidden in ("StartStream(", "StartSessionV2(", "LiStartConnection("):
    require(forbidden not in esplus,
            f"ESPlus local test must not call {forbidden}")

require("packet->stream == ML_LOCAL_TEST_VIDEO ? packet->dts_us : packet->pts_us" in feeder,
        "feeder must schedule video by DTS and audio by PTS")
require("pthread_create(&feeder->thread, NULL, feeder_thread, feeder)" in feeder,
        "feeder must execute submissions on its own thread")
require("pthread_cond_timedwait(" in feeder and
        "ML_LOCAL_TEST_FEEDER_STOPPING" in feeder,
        "feeder stop must interrupt timestamp waits")
require("pthread_equal(pthread_self(), thread)" in feeder,
        "feeder must reject self-join")

print("Local EMSS/ESPlus source-contract checks passed.")

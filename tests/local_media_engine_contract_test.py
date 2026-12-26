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
opus_renderer = (ROOT / "wmp/engine/mlclient/audio_opus.c").read_text()
sdp_generator = (ROOT / "moonlight-common-c/src/SdpGenerator.c").read_text()
feeder = (ROOT / "common/local_test_feeder.c").read_text()

route_policy = (ROOT / "common/audio_route_policy.h").read_text()
route_policy_impl = (ROOT / "common/audio_route_policy.c").read_text()
require("m_audioCodecData.clear()" in emss and
        "m_opusPreSkipSamples = 0" in emss,
        "EMSS must clear codec-private state between local tests")
require("readJsonHexBytes(root, \"codec_data_hex\", *codecData)" in emss and
        "validateOpusHead(*codecData, parsedPreSkip)" in emss and
        "mime, codecData, m_audioDecodingMode" in emss,
        "EMSS Opus track must register the fixture OpusHead, including its validated pre-skip")
require("packet.skip_samples = skipSamples" in emss and
        "packet.discard_padding_samples = discardPaddingSamples" in emss,
        "EMSS packet parsing must preserve per-packet skip and discard metadata")
require('#include "audio_route_policy.h"' in emss and
        "ml_audio_resolve_route(&routeRequest, &routeCapabilities, &m_audioRoute)" in emss and
        "routeRequest.requested_output_channels = requestedOutputChannels" in emss and
        "m_audioRoute.decoding_mode" in emss and
        "m_audioRoute.output_format" in emss,
        "EMSS local test must execute the shared route resolver and use its selected output/decoder mode")
require("m_audioRoute.processing != ML_AUDIO_PROCESS_NONE" in emss and
        "return -24;" in emss,
        "EMSS local test must fail closed when the resolved processing route has no matching packet converter")
require("ml_audio_resolve_route(" in route_policy_impl and
        "ML_AUDIO_ENGINE_EMSS" in route_policy,
        "the shared deterministic route policy must remain the production resolver contract")

require("pthread_create(&m_worker, nullptr, workerEntry, this)" in emss,
        "EMSS local test must create its own worker")
require("ml_local_test_feeder_start(&m_feeder, &config)" in emss and
        "ml_local_test_feeder_join(&m_feeder)" in emss,
        "EMSS worker must own feeder start/join")
require("config.video = m_videoPackets.data()" in emss and
        "const auto& audioPackets = m_convertedAudioPackets.empty()" in emss and
        "config.audio = audioPackets.data()" in emss and
        "config.audio_count = audioPackets.size()" in emss and
        "prepareAudioRoute() && addAudioTrack()" in emss,
        "EMSS feeder must receive the resolved audio route after any required conversion")
require("m_opusPcmDecoder.Decode(" in emss and
        "m_opusDolbyTranscoder.Transcode(" in emss and
        "input.skip_samples, input.discard_padding_samples" in emss and
        "m_opusPreSkipSamples" in emss,
        "EMSS local conversion must preserve Opus pre-skip and packet trim metadata")
require(emss.count("AppendPacketAsync(emssPacket)") == 2,
        "EMSS audio and video must both use AppendPacketAsync")
require("OnSessionIdChanged(SessionId id)" in emss and
        "m_events.session_id(true)" in emss and "m_events.session_id(false)" in emss,
        "EMSS packet submission must use current per-track session IDs")
for callback in ("OnSourceOpen()", "OnSourceClosed()", "OnTrackOpen()",
                 "OnTrackClosed(", "OnAppendError("):
    require(callback in emss, f"EMSS lifecycle callback missing: {callback}")
require("pthread_join(self->m_worker, nullptr)" in emss and
        "!self->m_events.source_is_closed()" in emss,
        "EMSS teardown must wait for worker and source-close notification")
require("m_feeder.result < 0" in emss,
        "EMSS worker must propagate feeder submission failures")
append_error = body(emss, "void setAppendError(", "bool waitFor(")
require("ml_local_test_feeder_stop(&m_feeder)" in append_error,
        "asynchronous EMSS append errors must interrupt pending feeder waits")
for forbidden in ("StartStream(", "StartSessionV2(", "LiStartConnection("):
    require(forbidden not in emss,
            f"EMSS local test must not call {forbidden}")

require("callbacks->capabilities = CAPABILITY_DIRECT_SUBMIT;" in opus_renderer and
        "CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION" not in opus_renderer and
        "CAPABILITY_SLOW_OPUS_DECODER" not in opus_renderer,
        "ESPlus Opus renderer must retain the 5 ms negotiated packet-duration contract")
require("AudioPacketDuration = 5;" in sdp_generator and
        "AudioPacketDuration = 10;" in sdp_generator,
        "SDP negotiation must document 5 ms default and conditional 10 ms Opus packets")
generator_source = (ROOT / "scripts/generate-local-test-media.py").read_text()
require('"-frame_duration", "5"' in generator_source,
        "Opus fixture must use 5 ms packets like the ESPlus negotiation")
require('#include "../../../common/audio_route_policy.h"' in (ROOT / "wmp/engine/mlclient/local_test_esplus.h").read_text() and
        "ml_audio_resolve_route(&routeRequest, &routeCapabilities" in esplus and
        "routeRequest.requested_output_channels = requested_output_channels" in esplus and
        "ml_audio_playback_mode audio_playback_mode" in esplus and
        "test->audio_route.output_format" in esplus,
        "ESPlus local test must execute the shared route resolver and register its selected output format")
require("packets[i].skip_samples = entry->skip_samples" in esplus and
        "packets[i].discard_padding_samples = entry->discard_padding_samples" in esplus,
        "ESPlus index copying must preserve Opus skip/discard metadata for packet conversion")
require("test->audio_route.processing != ML_AUDIO_PROCESS_NONE" in esplus and
        "return -17;" in esplus and "audio_direct" not in esplus,
        "ESPlus local test must fail closed instead of silently degrading a non-DIRECT route")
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

require("timestampOriginUs = std::min(" in emss and
        "for (const auto& packet : m_videoPackets)" in emss and
        "for (const auto& packet : m_audioPackets)" in emss and
        "packet.pts_us -= timestampOriginUs" in emss and
        "packet.dts_us -= timestampOriginUs" in emss,
        "EMSS must derive one origin from every PTS/DTS before normalizing A/V")
import importlib.util
spec = importlib.util.spec_from_file_location(
    "generate_local_test_media", ROOT / "scripts/generate-local-test-media.py")
generator_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(generator_module)
generator_source = (ROOT / "scripts/generate-local-test-media.py").read_text()
require('"fps=30,negate"' in generator_source and
        '"frame_rate": "30"' in generator_source and
        '"frame_rate_conversion": "duplicate"' in generator_source,
        "local video fixture must duplicate source frames to a fixed 30 fps")
cfr_timestamps = generator_module.cfr_packet_timestamps(3, generator_module.Fraction(30, 1))
require(cfr_timestamps == [(0, 33333), (33333, 33334), (66667, 33333)],
        "30 fps video packet timestamps must use exact rounded microsecond cadence")
opus_head_dump = (
    "00000000: 4f70 7573 4865 6164 0106 7800 80bb 0000  OpusHead..x.....\n"
    "00000010: 0000 0104 0200 0401 0203 05              ..........."
)
parsed_opus_head = generator_module.parse_ffprobe_hex_dump(opus_head_dump)
require(len(parsed_opus_head) == 27 and parsed_opus_head[-1] == 5,
        "FFprobe OpusHead parser must retain a final one-byte mapping entry")
valid_duration, discarded = generator_module.packet_valid_duration_us(
    5000, [{"side_data_type": "Skip Samples", "discard_padding": 100}], 48000, "opus-last")
require((valid_duration, discarded) == (2917, 100),
        "100 Opus end-trim samples must shorten a 5 ms packet")
require(generator_module.packet_valid_duration_us(32000, [], 48000, "ac3") ==
        (32000, 0), "AC-3 packet duration must remain unchanged")
try:
    generator_module.packet_valid_duration_us(
        1000, [{"side_data_type": "Skip Samples", "discard_padding": 100}], 48000, "bad")
except RuntimeError:
    pass
else:
    raise AssertionError("invalid end-trim larger than packet duration must be rejected")
generator = (ROOT / "scripts/generate-local-test-media.py").read_text()
require('"discard_padding_samples"' in generator and
        '"coded_duration_us": coded_duration' in generator and
        "valid_duration = coded_duration_us -" in generator,
        "generated packet duration must exclude codec end-trimming without losing coded duration")
require("packet->stream == ML_LOCAL_TEST_VIDEO ? packet->dts_us : packet->pts_us" in feeder,
        "feeder must schedule video by DTS and audio by PTS")
require("pthread_create(&feeder->thread, NULL, feeder_thread, feeder)" in feeder,
        "feeder must execute submissions on its own thread")
require("pthread_cond_timedwait(" in feeder and
        "ML_LOCAL_TEST_FEEDER_STOPPING" in feeder,
        "feeder stop must interrupt timestamp waits")
require("pthread_equal(pthread_self(), thread)" in feeder,
        "feeder must reject self-join")



# Callback-driven lifecycle and failure-path coverage. These are deliberately
# source-contract checks: the Samsung EMSS SDK is not part of this repository,
# so they must not be reported as a runtime EMSS mock test.
require("void OnSourceOpen() override" in emss and
        "void OnSourceClosed() override" in emss,
        "EMSS source open/close notifications must be handled")
require("void OnTrackOpen() override" in emss and
        "void OnTrackClosed(Track::CloseReason)" in emss and
        "void OnSessionIdChanged(SessionId id)" in emss,
        "EMSS track lifecycle and session callbacks must be handled")
require("m_events.session_is_ready(false) && m_events.session_is_ready(true)" in emss,
        "EMSS setup must wait for both track session IDs")
require("m_audioTrack.AppendPacketAsync(emssPacket)" in emss and
        "m_videoTrack.AppendPacketAsync(emssPacket)" in emss,
        "both EMSS elementary streams must use asynchronous packet submission")
require("m_videoDescription.width" in emss and
        "m_videoDescription.height" in emss,
        "EMSS video packets must carry parsed source dimensions")
require("m_stopRequested.load() || condition()" in emss,
        "EMSS setup waits must be interruptible by stop")
require("!self->m_events.source_is_closed()" in emss and
        "pthread_join(self->m_worker, nullptr)" in emss,
        "EMSS objects must outlive asynchronous source close and worker completion")
emss_poll = body(emss, "static void poll(void* context)", "void resetObjectsOnMainThread()")
require(emss_poll.find("!self->m_events.source_is_closed()") <
        emss_poll.find("pthread_join(self->m_worker, nullptr)") <
        emss_poll.find("self->resetObjectsOnMainThread()"),
        "EMSS teardown must wait for source close, join worker, then release objects")
require("ml_local_test_feeder_stop(&m_feeder)" in
        body(emss, "void setAppendError(", "bool waitFor("),
        "EMSS asynchronous append failure must stop the feeder")

# ESPlus callback generation, in-flight callback barrier and failure handling.
for token in ("callback_owner(context)", "callback_leave(test)",
              "atomic_load_explicit(&test->stop_requested",
              "set_error(test, \"esplus_native_error\"",
              "set_error(test, \"esplus_resource_conflict\""):
    require(token in esplus, f"ESPlus callback lifecycle missing: {token}")
require("atomic_fetch_add_explicit(&g_test.callbacks_inflight" in esplus and
        "while (atomic_load_explicit(&test->callbacks_inflight" in esplus,
        "ESPlus teardown must quiesce callbacks already in flight")
require("generation != atomic_load_explicit(&g_test.generation" in esplus,
        "ESPlus must reject callbacks from previous test generations")
require("if (atomic_load_explicit(&test->stop_requested" in esplus and
        "return -1;" in body(esplus, "static int submit_packet(", "static void teardown_player("),
        "ESPlus packet submission must abort after stop/error")
require("WMP_ESPLUS_SUBMIT_BACKPRESSURE" in esplus and
        "LOCAL_ESPLUS_BACKPRESSURE_TIMEOUT_MS" in esplus,
        "ESPlus feeder must handle bounded native backpressure")
require("native_packet.pts_ns" in esplus and
        "native_packet.duration_ns" in esplus,
        "ESPlus must preserve packet PTS and duration in its native packet ABI")


# The production EMSS listeners and the mock harness share this event state.
emss_events = (ROOT / "wasm/local_test_emss_lifecycle.h").read_text()
emss_harness = (ROOT / "wasm/tests/local_test_emss_lifecycle_test.cpp").read_text()
require('#include "local_test_emss_lifecycle.h"' in emss and
        "EmssLifecycleEvents<SessionId> m_events" in emss,
        "production EMSS callbacks must use the injectable lifecycle event seam")
for event in ("source_opened", "source_closed", "track_opened",
              "session_changed", "append_error"):
    require(event in emss_events and event in emss_harness,
            f"EMSS mock lifecycle event is not covered: {event}")
require("test_callbacks_racing_close" in emss_harness and
        "test_async_append_error_is_first_error_and_sticky" in emss_harness,
        "EMSS harness must cover callback races and append errors")

# The ESPlus harness includes the production core and drives its real static
# callback/packet/teardown paths with mocked firmware-facing functions.
esplus_harness = (ROOT / "wmp/tests/local_test_esplus_core_harness.c").read_text()
require('#include "../engine/mlclient/local_test_esplus.c"' in esplus_harness,
        "ESPlus core harness must compile the production implementation")
for token in ("submit_packet(&g_test, &audio)", "callback_ready(",
              "callback_prepared(", "callback_error(", "callback_conflict(",
              "teardown_player(&g_test)", "ml_local_esplus_test_stop()"):
    require(token in esplus_harness,
            f"ESPlus production-core lifecycle path is not exercised: {token}")

print("Local EMSS/ESPlus source-contract checks passed.")

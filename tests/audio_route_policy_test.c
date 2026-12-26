#include "audio_route_policy.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static ml_audio_route_capabilities unknown_caps(void)
{
    ml_audio_route_capabilities caps;
    memset(&caps, 0, sizeof(caps));
    return caps;
}

static ml_audio_route_request request_for(ml_audio_engine engine,
    ml_audio_source source, ml_audio_playback_mode mode, int dolby)
{
    ml_audio_route_request request;
    request.engine = engine;
    request.source = source;
    request.playback_mode = mode;
    request.dolby_passthrough_enabled = dolby;
    request.channels = 6;
    request.sample_rate = 48000;
    request.requested_output_channels = 6;
    request.channel_layout = ML_AUDIO_LAYOUT_NORMAL;
    return request;
}

static void test_emss_opus_routes(void)
{
    ml_audio_route_capabilities caps = unknown_caps();
    ml_audio_route_result result;
    ml_audio_route_request request = request_for(ML_AUDIO_ENGINE_EMSS,
        ML_AUDIO_SOURCE_OPUS_51, ML_AUDIO_MODE_EMSS_OPUS_HARDWARE, 0);

    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_OPUS);
    assert(result.processing == ML_AUDIO_PROCESS_NONE);
    assert(result.decoding_mode == ML_AUDIO_DECODING_HARDWARE);
    assert(result.runtime_requirements & ML_AUDIO_REQUIRE_EMSS_OPUS);

    request.playback_mode = ML_AUDIO_MODE_EMSS_OPUS_HARDWARE_FALLBACK;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.decoding_mode == ML_AUDIO_DECODING_HARDWARE_FALLBACK);
    assert(result.runtime_requirements & ML_AUDIO_REQUIRE_EMSS_DECODING_MODE);

    request.playback_mode = ML_AUDIO_MODE_EMSS_OPUS_TV;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.decoding_mode == ML_AUDIO_DECODING_SOFTWARE);

    request.playback_mode = ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_PCM_S16);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_PCM);
    assert((result.runtime_requirements & (ML_AUDIO_REQUIRE_OPUS_DECODER |
        ML_AUDIO_REQUIRE_EMSS_PCM)) == (ML_AUDIO_REQUIRE_OPUS_DECODER |
        ML_AUDIO_REQUIRE_EMSS_PCM));
}

static void test_emss_dolby_and_ac3_input(void)
{
    ml_audio_route_capabilities caps = unknown_caps();
    ml_audio_route_result result;
    ml_audio_route_request request = request_for(ML_AUDIO_ENGINE_EMSS,
        ML_AUDIO_SOURCE_OPUS_51, ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE, 1);

    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_EAC3);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_EAC3);
    assert((result.runtime_requirements & (ML_AUDIO_REQUIRE_EAC3_ENCODER |
        ML_AUDIO_REQUIRE_EMSS_EAC3)) == (ML_AUDIO_REQUIRE_EAC3_ENCODER |
        ML_AUDIO_REQUIRE_EMSS_EAC3));

    request = request_for(ML_AUDIO_ENGINE_EMSS, ML_AUDIO_SOURCE_AC3_51,
        ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE, 0);
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_AC3);
    assert(result.processing == ML_AUDIO_PROCESS_NONE);
    assert(result.decoding_mode == ML_AUDIO_DECODING_HARDWARE);
    assert(result.runtime_requirements & ML_AUDIO_REQUIRE_EMSS_AC3);

    request.playback_mode = ML_AUDIO_MODE_WMP_MOONLIGHT_PCM;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_AC3);
    assert(result.decoding_mode == ML_AUDIO_DECODING_HARDWARE);

    request = request_for(ML_AUDIO_ENGINE_EMSS, ML_AUDIO_SOURCE_OPUS_51,
        ML_AUDIO_MODE_EMSS_DOLBY_SOFTWARE, 0);
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_PCM_S16);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_PCM);

    request.dolby_passthrough_enabled = 1;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_EAC3);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_EAC3);
}

static void test_esplus_routes_and_real_fallback_gate(void)
{
    ml_audio_route_capabilities caps = unknown_caps();
    ml_audio_route_result result;
    ml_audio_route_request request = request_for(ML_AUDIO_ENGINE_ESPLUS,
        ML_AUDIO_SOURCE_OPUS_51, ML_AUDIO_MODE_WMP_DIRECT, 0);

    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_OPUS);
    assert(result.opus_esplus_preroll_fallback_eligible);
    assert(result.runtime_requirements & ML_AUDIO_REQUIRE_ESPLUS_OPUS);
    assert(result.runtime_requirements & ML_AUDIO_REQUIRE_OPUS_DECODER);
    assert(result.runtime_requirements & ML_AUDIO_REQUIRE_ESPLUS_PCM);

    request.playback_mode = ML_AUDIO_MODE_WMP_MOONLIGHT_PCM;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_PCM_S16);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_PCM);
    assert(!result.opus_esplus_preroll_fallback_eligible);

    request.playback_mode = ML_AUDIO_MODE_WMP_DIRECT;
    request.dolby_passthrough_enabled = 1;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_EAC3);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_EAC3);
    assert(!result.opus_esplus_preroll_fallback_eligible);

    request = request_for(ML_AUDIO_ENGINE_ESPLUS, ML_AUDIO_SOURCE_AC3_51,
        ML_AUDIO_MODE_WMP_DIRECT, 0);
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_AC3);

    request.playback_mode = ML_AUDIO_MODE_WMP_MOONLIGHT_PCM;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_PCM_S16);
    assert(result.processing == ML_AUDIO_PROCESS_AC3_TO_PCM);

    request.playback_mode = ML_AUDIO_MODE_WMP_PULSEAUDIO;
    request.requested_output_channels = 2; /* PulseAudio's effective config is Stereo. */
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_PULSEAUDIO);
    assert(result.processing == ML_AUDIO_PROCESS_AC3_TO_PULSEAUDIO);
}

static void test_capabilities_fail_closed_and_disabled(void)
{
    ml_audio_route_capabilities caps = unknown_caps();
    ml_audio_route_result result;
    ml_audio_route_request request = request_for(ML_AUDIO_ENGINE_ESPLUS,
        ML_AUDIO_SOURCE_OPUS_51, ML_AUDIO_MODE_WMP_DIRECT, 0);

    caps.esplus_opus = ML_AUDIO_CAP_UNAVAILABLE;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_UNSUPPORTED);
    assert(result.output_format == ML_AUDIO_OUTPUT_NONE);

    request = request_for(ML_AUDIO_ENGINE_EMSS, ML_AUDIO_SOURCE_OPUS_51,
        ML_AUDIO_MODE_DISABLED, 0);
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_NONE);

    request.playback_mode = ML_AUDIO_MODE_WEBAUDIO;
    assert(ml_audio_resolve_route(&request, &caps, &result) ==
        ML_AUDIO_ROUTE_INCOMPATIBLE_MODE);

    request = request_for(ML_AUDIO_ENGINE_ESPLUS, ML_AUDIO_SOURCE_OPUS_51,
        ML_AUDIO_MODE_WMP_DIRECT, 0);
    request.channels = 2;
    assert(ml_audio_resolve_route(&request, &caps, &result) ==
        ML_AUDIO_ROUTE_INVALID_ARGUMENT);
    assert(ml_audio_resolve_route(NULL, &caps, &result) ==
        ML_AUDIO_ROUTE_INVALID_ARGUMENT);
}

static void test_emss_explicit_mode_precedence(void)
{
    ml_audio_route_capabilities caps = unknown_caps();
    ml_audio_route_result result;
    ml_audio_route_request request = request_for(ML_AUDIO_ENGINE_EMSS,
        ML_AUDIO_SOURCE_OPUS_51, ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE, 1);

    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_PCM_S16);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_PCM);

    request.playback_mode = ML_AUDIO_MODE_EMSS_OPUS_HARDWARE;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_OPUS);
    assert(result.processing == ML_AUDIO_PROCESS_NONE);

    request.playback_mode = ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE;
    request.dolby_passthrough_enabled = 0;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_format == ML_AUDIO_OUTPUT_EAC3);
    assert(result.processing == ML_AUDIO_PROCESS_OPUS_TO_EAC3);
}

static void test_output_channel_resolution(void)
{
    ml_audio_route_capabilities caps = unknown_caps();
    ml_audio_route_result result;
    ml_audio_route_request request = request_for(ML_AUDIO_ENGINE_EMSS,
        ML_AUDIO_SOURCE_OPUS_51, ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE, 0);

    request.channel_layout = ML_AUDIO_LAYOUT_STEREO;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 2);
    request.channel_layout = ML_AUDIO_LAYOUT_SURROUND;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 3);
    request.channel_layout = ML_AUDIO_LAYOUT_3_1;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 4);
    request.channel_layout = ML_AUDIO_LAYOUT_NORMAL;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 6);
    request.channel_layout = ML_AUDIO_LAYOUT_BACK;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 6);
    request.channel_layout = ML_AUDIO_LAYOUT_7_1;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 8);
    request.channel_layout = ML_AUDIO_LAYOUT_DISCRETE;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 6);

    request = request_for(ML_AUDIO_ENGINE_ESPLUS, ML_AUDIO_SOURCE_OPUS_51,
        ML_AUDIO_MODE_WMP_MOONLIGHT_PCM, 0);
    request.requested_output_channels = 2;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 2);
    request.requested_output_channels = 8;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 8);

    request.playback_mode = ML_AUDIO_MODE_WMP_PULSEAUDIO;
    request.requested_output_channels = 2;
    assert(ml_audio_resolve_route(&request, &caps, &result) == ML_AUDIO_ROUTE_OK);
    assert(result.output_channels == 2);
    request.requested_output_channels = 6;
    assert(ml_audio_resolve_route(&request, &caps, &result) ==
        ML_AUDIO_ROUTE_INCOMPATIBLE_MODE);

    request = request_for(ML_AUDIO_ENGINE_ESPLUS, ML_AUDIO_SOURCE_OPUS_51,
        ML_AUDIO_MODE_WMP_DIRECT, 1);
    request.requested_output_channels = 8;
    assert(ml_audio_resolve_route(&request, &caps, &result) ==
        ML_AUDIO_ROUTE_INCOMPATIBLE_MODE);
}

int main(void)
{
    test_emss_opus_routes();
    test_emss_dolby_and_ac3_input();
    test_esplus_routes_and_real_fallback_gate();
    test_capabilities_fail_closed_and_disabled();
    test_output_channel_resolution();
    test_emss_explicit_mode_precedence();
    puts("Shared audio route policy harness passed.");
    return 0;
}

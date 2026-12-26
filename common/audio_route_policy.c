#include "audio_route_policy.h"

#include <string.h>

static int capability_check(ml_audio_capability capability, uint32_t bit,
                            uint32_t *requirements)
{
    if (capability == ML_AUDIO_CAP_UNAVAILABLE) return 0;
    if (capability == ML_AUDIO_CAP_UNKNOWN) *requirements |= bit;
    return 1;
}

static ml_audio_route_status require_capability(
    ml_audio_capability capability, uint32_t bit, uint32_t *requirements)
{
    return capability_check(capability, bit, requirements)
        ? ML_AUDIO_ROUTE_OK : ML_AUDIO_ROUTE_UNSUPPORTED;
}

static int is_emss_hardware_fallback(ml_audio_playback_mode mode)
{
    return mode == ML_AUDIO_MODE_EMSS_OPUS_HARDWARE_FALLBACK ||
           mode == ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE_FALLBACK;
}

static int is_emss_software_decode(ml_audio_playback_mode mode)
{
    return mode == ML_AUDIO_MODE_EMSS_OPUS_TV ||
           mode == ML_AUDIO_MODE_EMSS_DOLBY_TV;
}

static int is_emss_mode(ml_audio_playback_mode mode)
{
    return mode >= ML_AUDIO_MODE_EMSS_OPUS_HARDWARE &&
           mode <= ML_AUDIO_MODE_EMSS_DOLBY_TV;
}

static int is_emss_dolby_mode(ml_audio_playback_mode mode) {
    return mode == ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE ||
           mode == ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE_FALLBACK ||
           mode == ML_AUDIO_MODE_EMSS_DOLBY_TV;
}

static int emss_layout_channels(ml_audio_channel_layout layout,
                                  int input_channels) {
    switch (layout) {
    case ML_AUDIO_LAYOUT_STEREO: return 2;
    case ML_AUDIO_LAYOUT_SURROUND: return 3;
    case ML_AUDIO_LAYOUT_3_1: return 4;
    case ML_AUDIO_LAYOUT_NORMAL:
    case ML_AUDIO_LAYOUT_BACK: return 6;
    case ML_AUDIO_LAYOUT_7_1: return 8;
    case ML_AUDIO_LAYOUT_DISCRETE: return input_channels;
    default: return 0;
    }
}

static ml_audio_route_status resolve_emss(
    const ml_audio_route_request *request,
    const ml_audio_route_capabilities *caps,
    ml_audio_route_result *result)
{
    ml_audio_playback_mode mode = request->playback_mode;
    ml_audio_route_status status;

    /* Legacy settings are normalized exactly as the production EMSS setup. */
    if (mode == ML_AUDIO_MODE_WMP_DIRECT) {
        mode = request->dolby_passthrough_enabled
            ? ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE
            : ML_AUDIO_MODE_EMSS_OPUS_HARDWARE;
    } else if (mode == ML_AUDIO_MODE_WMP_MOONLIGHT_PCM) {
        mode = request->dolby_passthrough_enabled
            ? ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE
            : ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE;
    } else if (mode == ML_AUDIO_MODE_EMSS_DOLBY_SOFTWARE) {
        mode = request->dolby_passthrough_enabled
            ? ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE
            : ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE;
    } else if (mode == ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE ||
               mode == ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE_FALLBACK ||
               mode == ML_AUDIO_MODE_EMSS_DOLBY_TV) {
        /* Already normalized. */
    } else if (mode == ML_AUDIO_MODE_DISABLED) {
        result->output_format = ML_AUDIO_OUTPUT_NONE;
        result->output_channels = 0;
        result->output_sample_rate = 0;
        return ML_AUDIO_ROUTE_OK;
    } else if (mode == ML_AUDIO_MODE_WEBAUDIO ||
               mode == ML_AUDIO_MODE_WMP_PULSEAUDIO) {
        return ML_AUDIO_ROUTE_INCOMPATIBLE_MODE;
    }

    if (!is_emss_mode(mode)) return ML_AUDIO_ROUTE_INCOMPATIBLE_MODE;

    result->decoding_mode = is_emss_hardware_fallback(mode)
        ? ML_AUDIO_DECODING_HARDWARE_FALLBACK
        : is_emss_software_decode(mode)
            ? ML_AUDIO_DECODING_SOFTWARE : ML_AUDIO_DECODING_HARDWARE;

    if (result->decoding_mode != ML_AUDIO_DECODING_HARDWARE) {
        status = require_capability(caps->emss_decoding_mode,
            ML_AUDIO_REQUIRE_EMSS_DECODING_MODE, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
    }

    if (request->source == ML_AUDIO_SOURCE_AC3_51) {
        /* A negotiated Dolby input is kept compressed in the EMSS route.
         * The selected decoding mode controls EMSS's decoder, not conversion. */
        status = require_capability(caps->emss_ac3, ML_AUDIO_REQUIRE_EMSS_AC3,
                                    &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        result->output_format = ML_AUDIO_OUTPUT_AC3;
        result->output_channels = request->channels;
        return ML_AUDIO_ROUTE_OK;
    }

    if (is_emss_dolby_mode(mode)) {
        status = require_capability(caps->eac3_encoder,
            ML_AUDIO_REQUIRE_EAC3_ENCODER, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        status = require_capability(caps->emss_eac3,
            ML_AUDIO_REQUIRE_EMSS_EAC3, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        result->processing = ML_AUDIO_PROCESS_OPUS_TO_EAC3;
        result->output_format = ML_AUDIO_OUTPUT_EAC3;
        result->output_channels = request->requested_output_channels == 8
            ? 6 : request->requested_output_channels;
        result->channel_layout = request->channel_layout;
        return ML_AUDIO_ROUTE_OK;
    }

    if (mode == ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE) {
        status = require_capability(caps->opus_decoder,
            ML_AUDIO_REQUIRE_OPUS_DECODER, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        status = require_capability(caps->emss_pcm,
            ML_AUDIO_REQUIRE_EMSS_PCM, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        result->processing = ML_AUDIO_PROCESS_OPUS_TO_PCM;
        result->output_format = ML_AUDIO_OUTPUT_PCM_S16;
        result->output_channels = emss_layout_channels(request->channel_layout,
                                                       request->channels);
        if (result->output_channels == 0) return ML_AUDIO_ROUTE_INVALID_ARGUMENT;
        result->channel_layout = request->channel_layout;
        return ML_AUDIO_ROUTE_OK;
    }

    status = require_capability(caps->emss_opus, ML_AUDIO_REQUIRE_EMSS_OPUS,
                                &result->runtime_requirements);
    if (status != ML_AUDIO_ROUTE_OK) return status;
    result->output_format = ML_AUDIO_OUTPUT_OPUS;
    result->output_channels = request->channels;
    return ML_AUDIO_ROUTE_OK;
}

static ml_audio_route_status resolve_esplus(
    const ml_audio_route_request *request,
    const ml_audio_route_capabilities *caps,
    ml_audio_route_result *result)
{
    ml_audio_route_status status;
    const ml_audio_playback_mode mode = request->playback_mode;

    if (mode == ML_AUDIO_MODE_DISABLED) {
        result->output_format = ML_AUDIO_OUTPUT_NONE;
        result->output_channels = 0;
        result->output_sample_rate = 0;
        return ML_AUDIO_ROUTE_OK;
    }

    if (mode == ML_AUDIO_MODE_WMP_PULSEAUDIO) {
        status = require_capability(caps->pulseaudio,
            ML_AUDIO_REQUIRE_PULSEAUDIO, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        if (request->source == ML_AUDIO_SOURCE_AC3_51) {
            status = require_capability(caps->ac3_decoder,
                ML_AUDIO_REQUIRE_AC3_DECODER, &result->runtime_requirements);
            result->processing = ML_AUDIO_PROCESS_AC3_TO_PULSEAUDIO;
        } else {
            status = require_capability(caps->opus_decoder,
                ML_AUDIO_REQUIRE_OPUS_DECODER, &result->runtime_requirements);
            result->processing = ML_AUDIO_PROCESS_OPUS_TO_PULSEAUDIO;
        }
        if (status != ML_AUDIO_ROUTE_OK) return status;
        if (request->requested_output_channels != 2)
            return ML_AUDIO_ROUTE_INCOMPATIBLE_MODE;
        result->output_format = ML_AUDIO_OUTPUT_PULSEAUDIO;
        result->output_channels = 2;
        return ML_AUDIO_ROUTE_OK;
    }

    if (mode != ML_AUDIO_MODE_WMP_DIRECT &&
        mode != ML_AUDIO_MODE_WMP_MOONLIGHT_PCM) {
        return ML_AUDIO_ROUTE_INCOMPATIBLE_MODE;
    }

    if (request->source == ML_AUDIO_SOURCE_AC3_51) {
        if (mode == ML_AUDIO_MODE_WMP_DIRECT) {
            status = require_capability(caps->esplus_ac3,
                ML_AUDIO_REQUIRE_ESPLUS_AC3, &result->runtime_requirements);
            if (status != ML_AUDIO_ROUTE_OK) return status;
            result->output_format = ML_AUDIO_OUTPUT_AC3;
            result->output_channels = request->channels;
        } else {
            status = require_capability(caps->ac3_decoder,
                ML_AUDIO_REQUIRE_AC3_DECODER, &result->runtime_requirements);
            if (status != ML_AUDIO_ROUTE_OK) return status;
            status = require_capability(caps->esplus_pcm,
                ML_AUDIO_REQUIRE_ESPLUS_PCM, &result->runtime_requirements);
            if (status != ML_AUDIO_ROUTE_OK) return status;
            result->processing = ML_AUDIO_PROCESS_AC3_TO_PCM;
            result->output_format = ML_AUDIO_OUTPUT_PCM_S16;
            result->output_channels = request->requested_output_channels;
        }
        return ML_AUDIO_ROUTE_OK;
    }

    /* ESPlus preserves the established exception: with Dolby requested,
     * both DIRECT and MOONLIGHT_PCM adapt incoming Opus to E-AC-3. */
    if (request->dolby_passthrough_enabled) {
        status = require_capability(caps->eac3_encoder,
            ML_AUDIO_REQUIRE_EAC3_ENCODER, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        status = require_capability(caps->esplus_eac3,
            ML_AUDIO_REQUIRE_ESPLUS_EAC3, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        if (request->requested_output_channels == 8)
            return ML_AUDIO_ROUTE_INCOMPATIBLE_MODE;
        result->processing = ML_AUDIO_PROCESS_OPUS_TO_EAC3;
        result->output_format = ML_AUDIO_OUTPUT_EAC3;
        result->output_channels = request->requested_output_channels;
        return ML_AUDIO_ROUTE_OK;
    }

    if (mode == ML_AUDIO_MODE_WMP_MOONLIGHT_PCM) {
        status = require_capability(caps->opus_decoder,
            ML_AUDIO_REQUIRE_OPUS_DECODER, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        status = require_capability(caps->esplus_pcm,
            ML_AUDIO_REQUIRE_ESPLUS_PCM, &result->runtime_requirements);
        if (status != ML_AUDIO_ROUTE_OK) return status;
        result->processing = ML_AUDIO_PROCESS_OPUS_TO_PCM;
        result->output_format = ML_AUDIO_OUTPUT_PCM_S16;
        result->output_channels = request->requested_output_channels;
        return ML_AUDIO_ROUTE_OK;
    }

    status = require_capability(caps->esplus_opus,
        ML_AUDIO_REQUIRE_ESPLUS_OPUS, &result->runtime_requirements);
    if (status != ML_AUDIO_ROUTE_OK) return status;
    result->output_format = ML_AUDIO_OUTPUT_OPUS;
    result->output_channels = request->channels;

    /* This is an eligibility declaration only. The ESPlus worker must wait
     * for the real NOT_SUPPORTED_FORMAT callback during preroll before using it. */
    result->opus_esplus_preroll_fallback_eligible = 1;
    if (!capability_check(caps->opus_decoder, ML_AUDIO_REQUIRE_OPUS_DECODER,
                          &result->runtime_requirements) ||
        !capability_check(caps->esplus_pcm, ML_AUDIO_REQUIRE_ESPLUS_PCM,
                          &result->runtime_requirements)) {
        result->opus_esplus_preroll_fallback_eligible = 0;
    }
    return ML_AUDIO_ROUTE_OK;
}

ml_audio_route_status ml_audio_resolve_route(
    const ml_audio_route_request *request,
    const ml_audio_route_capabilities *capabilities,
    ml_audio_route_result *result)
{
    ml_audio_route_status status;

    if (request == NULL || capabilities == NULL || result == NULL)
        return ML_AUDIO_ROUTE_INVALID_ARGUMENT;
    if ((request->engine != ML_AUDIO_ENGINE_EMSS &&
         request->engine != ML_AUDIO_ENGINE_ESPLUS) ||
        (request->source != ML_AUDIO_SOURCE_OPUS_51 &&
         request->source != ML_AUDIO_SOURCE_AC3_51) ||
        request->channels != 6 || request->sample_rate != 48000 ||
        (request->requested_output_channels != 2 &&
         request->requested_output_channels != 6 &&
         request->requested_output_channels != 8) ||
        request->channel_layout < ML_AUDIO_LAYOUT_DEFAULT ||
        request->channel_layout > ML_AUDIO_LAYOUT_DISCRETE ||
        (request->dolby_passthrough_enabled != 0 &&
         request->dolby_passthrough_enabled != 1))
        return ML_AUDIO_ROUTE_INVALID_ARGUMENT;

    memset(result, 0, sizeof(*result));
    result->output_channels = 6;
    result->output_sample_rate = 48000;
    result->channel_layout = request->channel_layout;
    result->decoding_mode = ML_AUDIO_DECODING_HARDWARE;

    status = request->engine == ML_AUDIO_ENGINE_EMSS
        ? resolve_emss(request, capabilities, result)
        : resolve_esplus(request, capabilities, result);

    if (status != ML_AUDIO_ROUTE_OK) {
        memset(result, 0, sizeof(*result));
    }
    return status;
}

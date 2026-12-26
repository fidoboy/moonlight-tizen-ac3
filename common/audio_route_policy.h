#ifndef MOONLIGHT_AUDIO_ROUTE_POLICY_H
#define MOONLIGHT_AUDIO_ROUTE_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ML_AUDIO_ENGINE_EMSS = 1,
    ML_AUDIO_ENGINE_ESPLUS = 2
} ml_audio_engine;

typedef enum {
    ML_AUDIO_SOURCE_OPUS_51 = 1,
    ML_AUDIO_SOURCE_AC3_51 = 2
} ml_audio_source;

typedef enum {
    ML_AUDIO_MODE_EMSS_OPUS_HARDWARE = 1,
    ML_AUDIO_MODE_EMSS_OPUS_HARDWARE_FALLBACK,
    ML_AUDIO_MODE_EMSS_OPUS_TV,
    ML_AUDIO_MODE_EMSS_OPUS_SOFTWARE,
    ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE,
    ML_AUDIO_MODE_EMSS_DOLBY_HARDWARE_FALLBACK,
    ML_AUDIO_MODE_EMSS_DOLBY_TV,
    ML_AUDIO_MODE_EMSS_DOLBY_SOFTWARE,
    ML_AUDIO_MODE_WMP_DIRECT,
    ML_AUDIO_MODE_WMP_MOONLIGHT_PCM,
    ML_AUDIO_MODE_WMP_PULSEAUDIO,
    ML_AUDIO_MODE_DISABLED,
    ML_AUDIO_MODE_WEBAUDIO
} ml_audio_playback_mode;

typedef enum {
    ML_AUDIO_LAYOUT_DEFAULT = 0,
    ML_AUDIO_LAYOUT_STEREO,
    ML_AUDIO_LAYOUT_SURROUND,
    ML_AUDIO_LAYOUT_3_1,
    ML_AUDIO_LAYOUT_NORMAL,
    ML_AUDIO_LAYOUT_BACK,
    ML_AUDIO_LAYOUT_7_1,
    ML_AUDIO_LAYOUT_DISCRETE
} ml_audio_channel_layout;

typedef enum {
    ML_AUDIO_CAP_UNKNOWN = 0,
    ML_AUDIO_CAP_AVAILABLE = 1,
    ML_AUDIO_CAP_UNAVAILABLE = 2
} ml_audio_capability;

typedef enum {
    ML_AUDIO_ROUTE_OK = 0,
    ML_AUDIO_ROUTE_INVALID_ARGUMENT,
    ML_AUDIO_ROUTE_INCOMPATIBLE_MODE,
    ML_AUDIO_ROUTE_UNSUPPORTED
} ml_audio_route_status;

typedef enum {
    ML_AUDIO_PROCESS_NONE = 0,
    ML_AUDIO_PROCESS_OPUS_TO_PCM,
    ML_AUDIO_PROCESS_OPUS_TO_EAC3,
    ML_AUDIO_PROCESS_AC3_TO_PCM,
    ML_AUDIO_PROCESS_AC3_TO_PULSEAUDIO,
    ML_AUDIO_PROCESS_OPUS_TO_PULSEAUDIO
} ml_audio_processing;

typedef enum {
    ML_AUDIO_OUTPUT_NONE = 0,
    ML_AUDIO_OUTPUT_OPUS,
    ML_AUDIO_OUTPUT_AC3,
    ML_AUDIO_OUTPUT_EAC3,
    ML_AUDIO_OUTPUT_PCM_S16,
    ML_AUDIO_OUTPUT_PULSEAUDIO
} ml_audio_output_format;

typedef enum {
    ML_AUDIO_DECODING_HARDWARE = 0,
    ML_AUDIO_DECODING_HARDWARE_FALLBACK,
    ML_AUDIO_DECODING_SOFTWARE
} ml_audio_decoding_mode;

/* Capability bits whose UNKNOWN state must be checked by the selected engine
 * before it invokes the corresponding platform or codec operation. */
#define ML_AUDIO_REQUIRE_EMSS_DECODING_MODE (1u << 0)
#define ML_AUDIO_REQUIRE_EMSS_OPUS          (1u << 1)
#define ML_AUDIO_REQUIRE_EMSS_AC3           (1u << 2)
#define ML_AUDIO_REQUIRE_EMSS_EAC3          (1u << 3)
#define ML_AUDIO_REQUIRE_EMSS_PCM           (1u << 4)
#define ML_AUDIO_REQUIRE_ESPLUS_OPUS        (1u << 5)
#define ML_AUDIO_REQUIRE_ESPLUS_AC3         (1u << 6)
#define ML_AUDIO_REQUIRE_ESPLUS_EAC3        (1u << 7)
#define ML_AUDIO_REQUIRE_ESPLUS_PCM         (1u << 8)
#define ML_AUDIO_REQUIRE_PULSEAUDIO          (1u << 9)
#define ML_AUDIO_REQUIRE_OPUS_DECODER        (1u << 10)
#define ML_AUDIO_REQUIRE_AC3_DECODER         (1u << 11)
#define ML_AUDIO_REQUIRE_EAC3_ENCODER        (1u << 12)

typedef struct {
    ml_audio_engine engine;
    ml_audio_source source;
    ml_audio_playback_mode playback_mode;
    int dolby_passthrough_enabled;
    int channels;       /* Input fixture channels: fixed at six. */
    int sample_rate;    /* Input fixture sample rate: fixed at 48000 Hz. */
    int requested_output_channels; /* Persisted audioConfig: 2, 6 or 8. */
    ml_audio_channel_layout channel_layout; /* Active persisted Dolby layout. */
} ml_audio_route_request;

typedef struct {
    ml_audio_capability emss_decoding_mode;
    ml_audio_capability emss_opus;
    ml_audio_capability emss_ac3;
    ml_audio_capability emss_eac3;
    ml_audio_capability emss_pcm;
    ml_audio_capability esplus_opus;
    ml_audio_capability esplus_ac3;
    ml_audio_capability esplus_eac3;
    ml_audio_capability esplus_pcm;
    ml_audio_capability pulseaudio;
    ml_audio_capability opus_decoder;
    ml_audio_capability ac3_decoder;
    ml_audio_capability eac3_encoder;
} ml_audio_route_capabilities;

typedef struct {
    ml_audio_processing processing;
    ml_audio_output_format output_format;
    ml_audio_decoding_mode decoding_mode;
    int output_channels;
    int output_sample_rate;
    ml_audio_channel_layout channel_layout;
    int opus_esplus_preroll_fallback_eligible;
    uint32_t runtime_requirements;
} ml_audio_route_result;

/* Resolve only the deterministic route. No session negotiation, platform
 * calls, preference mutation, decoder initialization or fallback execution.
 * A fallback flag means the engine may attempt recovery only after the actual
 * ESPlus Opus rejection callback occurs during preroll.
 */
ml_audio_route_status ml_audio_resolve_route(
    const ml_audio_route_request *request,
    const ml_audio_route_capabilities *capabilities,
    ml_audio_route_result *result);

#ifdef __cplusplus
}
#endif
#endif

#ifndef MOONLIGHT_LOCAL_TEST_EMSS_H
#define MOONLIGHT_LOCAL_TEST_EMSS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Start an isolated EMSS local-media test.
 *
 * The caller owns the supplied memory only for the duration of this call;
 * the implementation copies all fixture bytes and index metadata before
 * starting its worker.
 *
 * audio_codec: 1 = AC-3, 2 = Opus.
 * audio_backend: 0 = EMSS, 1 = WebAudio, 2 = disabled.
 */
/* Negative start results:
 * -1 busy; -2 selected audio backend is not EMSS; -3 unsupported codec;
 * -4 the fixture must be 5.1; -5 missing playback/layout settings;
 * -6 invalid fixture/index or OpusHead; -7 invalid H.264 SPS;
 * -10 EMSS unavailable; -11 invalid channel layout; -13 source creation;
 * -14 source listener; -15 media attachment; -16 feeder initialization;
 * -17 worker creation; -20 empty packet stream; -21 timestamp range overflow;
 * -22 unknown playback mode; -23 route resolver rejected the combination;
 * -24 the resolved route requires a converter not yet attached to this worker.
 * Such routes fail explicitly; the original compressed input is never sent
 * through a different route as a fallback.
 */
int ml_local_emss_test_start(
    const uint8_t *video_data, size_t video_size, const char *video_index_json,
    const uint8_t *audio_data, size_t audio_size, const char *audio_index_json,
    int audio_codec, int audio_backend, int audio_channels,
    int requested_output_channels, const char *dolby_channel_layout, const char *audio_playback_mode,
    int optical_output_enabled);

void ml_local_emss_test_stop(void);

/* 0=idle, 1=starting, 2=running, 3=stopping, 4=finished, 5=failed. */
int ml_local_emss_test_state(void);

/* Copies the current asynchronous error into the caller's buffer. */
size_t ml_local_emss_test_get_error(char *buffer, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif

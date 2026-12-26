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
int ml_local_emss_test_start(
    const uint8_t *video_data, size_t video_size, const char *video_index_json,
    const uint8_t *audio_data, size_t audio_size, const char *audio_index_json,
    int audio_codec, int audio_backend, int audio_channels,
    const char *dolby_channel_layout, const char *audio_playback_mode,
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

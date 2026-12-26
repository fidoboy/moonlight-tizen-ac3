#ifndef MOONLIGHT_LOCAL_TEST_FEEDER_H
#define MOONLIGHT_LOCAL_TEST_FEEDER_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ML_LOCAL_TEST_VIDEO = 1,
    ML_LOCAL_TEST_AUDIO = 2
} ml_local_test_stream;

typedef struct {
    ml_local_test_stream stream;
    const uint8_t *data;
    uint32_t size;
    int64_t pts_us;
    int64_t dts_us;
    int64_t duration_us;
    int keyframe;
    /* Opus packet trim metadata; zero for packets without side data. */
    uint32_t skip_samples;
    uint32_t discard_padding_samples;
} ml_local_test_packet;

typedef struct {
    const ml_local_test_packet *video;
    size_t video_count;
    const ml_local_test_packet *audio;
    size_t audio_count;
    int (*submit)(void *userdata, const ml_local_test_packet *packet);
    void (*finished)(void *userdata, int result);
    void *userdata;
} ml_local_test_feeder_config;

typedef enum {
    ML_LOCAL_TEST_FEEDER_IDLE = 0,
    ML_LOCAL_TEST_FEEDER_RUNNING = 1,
    ML_LOCAL_TEST_FEEDER_STOPPING = 2,
    ML_LOCAL_TEST_FEEDER_FINISHED = 3
} ml_local_test_feeder_state;

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    pthread_t thread;
    ml_local_test_feeder_config config;
    ml_local_test_feeder_state state;
    int result;
    int initialized;
    int thread_started;
} ml_local_test_feeder;

/* The caller owns packet arrays and payloads until join/destroy completes.
 * Video entries must be in decode order (nondecreasing DTS); audio entries
 * must be in presentation order (nondecreasing PTS). */
int ml_local_test_feeder_init(ml_local_test_feeder *feeder);
int ml_local_test_feeder_start(ml_local_test_feeder *feeder,
                               const ml_local_test_feeder_config *config);
int ml_local_test_feeder_stop(ml_local_test_feeder *feeder);
int ml_local_test_feeder_join(ml_local_test_feeder *feeder);
ml_local_test_feeder_state ml_local_test_feeder_get_state(
    ml_local_test_feeder *feeder);
void ml_local_test_feeder_destroy(ml_local_test_feeder *feeder);

#ifdef __cplusplus
}
#endif
#endif

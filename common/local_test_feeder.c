#define _POSIX_C_SOURCE 200809L
#include "local_test_feeder.h"

#include <errno.h>
#include <string.h>
#include <time.h>

static int64_t packet_clock_us(const ml_local_test_packet *packet)
{
    return packet->stream == ML_LOCAL_TEST_VIDEO ? packet->dts_us : packet->pts_us;
}

static int validate_packets(const ml_local_test_packet *packets, size_t count,
                            ml_local_test_stream stream)
{
    size_t i;
    int64_t previous = INT64_MIN;
    if (count && !packets) return -1;
    for (i = 0; i < count; ++i) {
        int64_t timestamp;
        if (packets[i].stream != stream || !packets[i].data ||
            packets[i].size == 0 || packets[i].duration_us < 0)
            return -1;
        timestamp = packet_clock_us(&packets[i]);
        if (timestamp < previous) return -1;
        previous = timestamp;
    }
    return 0;
}

static int monotonic_now(struct timespec *value)
{
    return clock_gettime(CLOCK_MONOTONIC, value) == 0 ? 0 : -1;
}

static struct timespec add_us(struct timespec value, int64_t delta_us)
{
    int64_t ns = (int64_t)value.tv_nsec + (delta_us % 1000000) * 1000;
    value.tv_sec += (time_t)(delta_us / 1000000);
    if (ns >= 1000000000) {
        value.tv_sec++;
        ns -= 1000000000;
    }
    value.tv_nsec = (long)ns;
    return value;
}

static int deadline_reached(const struct timespec *now,
                            const struct timespec *deadline)
{
    return now->tv_sec > deadline->tv_sec ||
        (now->tv_sec == deadline->tv_sec && now->tv_nsec >= deadline->tv_nsec);
}

static int wait_until_or_stop(ml_local_test_feeder *feeder,
                              const struct timespec *deadline)
{
    int wait_result = 0;
    pthread_mutex_lock(&feeder->mutex);
    while (feeder->state == ML_LOCAL_TEST_FEEDER_RUNNING) {
        struct timespec now;
        if (monotonic_now(&now) != 0) {
            wait_result = -1;
            break;
        }
        if (deadline_reached(&now, deadline)) break;
        wait_result = pthread_cond_timedwait(&feeder->changed,
                                             &feeder->mutex, deadline);
        if (wait_result != 0 && wait_result != ETIMEDOUT) {
            wait_result = -1;
            break;
        }
    }
    if (feeder->state != ML_LOCAL_TEST_FEEDER_RUNNING) wait_result = 1;
    pthread_mutex_unlock(&feeder->mutex);
    return wait_result;
}

static void *feeder_thread(void *opaque)
{
    ml_local_test_feeder *feeder = (ml_local_test_feeder *)opaque;
    size_t video_index = 0, audio_index = 0;
    int64_t origin_us = INT64_MAX;
    struct timespec monotonic_origin;
    int result = 0;

    if (feeder->config.video_count)
        origin_us = packet_clock_us(&feeder->config.video[0]);
    if (feeder->config.audio_count &&
        packet_clock_us(&feeder->config.audio[0]) < origin_us)
        origin_us = packet_clock_us(&feeder->config.audio[0]);
    if (monotonic_now(&monotonic_origin) != 0) result = -2;

    while (result == 0 &&
           (video_index < feeder->config.video_count ||
            audio_index < feeder->config.audio_count)) {
        const ml_local_test_packet *packet;
        int64_t timestamp;
        struct timespec deadline;
        int wait_result;

        if (video_index >= feeder->config.video_count) {
            packet = &feeder->config.audio[audio_index++];
        } else if (audio_index >= feeder->config.audio_count) {
            packet = &feeder->config.video[video_index++];
        } else if (packet_clock_us(&feeder->config.video[video_index]) <=
                   packet_clock_us(&feeder->config.audio[audio_index])) {
            packet = &feeder->config.video[video_index++];
        } else {
            packet = &feeder->config.audio[audio_index++];
        }

        timestamp = packet_clock_us(packet);
        if (timestamp < origin_us) {
            result = -3;
            break;
        }
        deadline = add_us(monotonic_origin, timestamp - origin_us);
        wait_result = wait_until_or_stop(feeder, &deadline);
        if (wait_result == 1) break;
        if (wait_result < 0) {
            result = -2;
            break;
        }
        if (feeder->config.submit(feeder->config.userdata, packet) != 0) {
            result = -4;
            break;
        }
    }

    pthread_mutex_lock(&feeder->mutex);
    if (feeder->state == ML_LOCAL_TEST_FEEDER_STOPPING && result == 0)
        result = 1;
    feeder->result = result;
    feeder->state = ML_LOCAL_TEST_FEEDER_FINISHED;
    pthread_cond_broadcast(&feeder->changed);
    pthread_mutex_unlock(&feeder->mutex);

    if (feeder->config.finished)
        feeder->config.finished(feeder->config.userdata, result);
    return NULL;
}

int ml_local_test_feeder_init(ml_local_test_feeder *feeder)
{
    pthread_condattr_t attr;
    if (!feeder) return -1;
    memset(feeder, 0, sizeof(*feeder));
    if (pthread_mutex_init(&feeder->mutex, NULL) != 0) return -1;
    if (pthread_condattr_init(&attr) != 0) {
        pthread_mutex_destroy(&feeder->mutex);
        return -1;
    }
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0 ||
        pthread_cond_init(&feeder->changed, &attr) != 0) {
        pthread_condattr_destroy(&attr);
        pthread_mutex_destroy(&feeder->mutex);
        return -1;
    }
    pthread_condattr_destroy(&attr);
    feeder->state = ML_LOCAL_TEST_FEEDER_IDLE;
    feeder->initialized = 1;
    return 0;
}

int ml_local_test_feeder_start(ml_local_test_feeder *feeder,
                               const ml_local_test_feeder_config *config)
{
    if (!feeder || !feeder->initialized || !config || !config->submit ||
        (!config->video_count && !config->audio_count) ||
        validate_packets(config->video, config->video_count, ML_LOCAL_TEST_VIDEO) ||
        validate_packets(config->audio, config->audio_count, ML_LOCAL_TEST_AUDIO))
        return -1;

    pthread_mutex_lock(&feeder->mutex);
    if (feeder->thread_started ||
        (feeder->state != ML_LOCAL_TEST_FEEDER_IDLE &&
         feeder->state != ML_LOCAL_TEST_FEEDER_FINISHED)) {
        pthread_mutex_unlock(&feeder->mutex);
        return -1;
    }
    feeder->config = *config;
    feeder->result = 0;
    feeder->state = ML_LOCAL_TEST_FEEDER_RUNNING;
    if (pthread_create(&feeder->thread, NULL, feeder_thread, feeder) != 0) {
        feeder->state = ML_LOCAL_TEST_FEEDER_IDLE;
        pthread_mutex_unlock(&feeder->mutex);
        return -1;
    }
    feeder->thread_started = 1;
    pthread_mutex_unlock(&feeder->mutex);
    return 0;
}

int ml_local_test_feeder_stop(ml_local_test_feeder *feeder)
{
    if (!feeder || !feeder->initialized) return -1;
    pthread_mutex_lock(&feeder->mutex);
    if (feeder->state == ML_LOCAL_TEST_FEEDER_RUNNING)
        feeder->state = ML_LOCAL_TEST_FEEDER_STOPPING;
    pthread_cond_broadcast(&feeder->changed);
    pthread_mutex_unlock(&feeder->mutex);
    return 0;
}

int ml_local_test_feeder_join(ml_local_test_feeder *feeder)
{
    pthread_t thread;
    if (!feeder || !feeder->initialized) return -1;
    pthread_mutex_lock(&feeder->mutex);
    if (!feeder->thread_started) {
        pthread_mutex_unlock(&feeder->mutex);
        return 0;
    }
    thread = feeder->thread;
    pthread_mutex_unlock(&feeder->mutex);
    /* Joining from the feeder callback would clear ownership before the
     * worker has returned. Require the lifecycle owner to join externally. */
    if (pthread_equal(pthread_self(), thread)) return -1;
    if (pthread_join(thread, NULL) != 0) return -1;
    pthread_mutex_lock(&feeder->mutex);
    feeder->thread_started = 0;
    pthread_mutex_unlock(&feeder->mutex);
    return 0;
}

ml_local_test_feeder_state ml_local_test_feeder_get_state(
    ml_local_test_feeder *feeder)
{
    ml_local_test_feeder_state state;
    if (!feeder || !feeder->initialized) return ML_LOCAL_TEST_FEEDER_IDLE;
    pthread_mutex_lock(&feeder->mutex);
    state = feeder->state;
    pthread_mutex_unlock(&feeder->mutex);
    return state;
}

void ml_local_test_feeder_destroy(ml_local_test_feeder *feeder)
{
    if (!feeder || !feeder->initialized) return;
    (void)ml_local_test_feeder_stop(feeder);
    (void)ml_local_test_feeder_join(feeder);
    pthread_cond_destroy(&feeder->changed);
    pthread_mutex_destroy(&feeder->mutex);
    memset(feeder, 0, sizeof(*feeder));
}

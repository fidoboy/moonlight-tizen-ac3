#define _POSIX_C_SOURCE 200809L
#include "local_test_esplus.h"

#include "wmp_esplus_abi.h"
#include "wmp_esplus_adapter.h"
#include "local_test_feeder.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <h264_stream.h>

#define LOCAL_ESPLUS_IDLE 0
#define LOCAL_ESPLUS_STARTING 1
#define LOCAL_ESPLUS_RUNNING 2
#define LOCAL_ESPLUS_STOPPING 3
#define LOCAL_ESPLUS_FINISHED 4
#define LOCAL_ESPLUS_FAILED 5

#define LOCAL_ESPLUS_SETUP_TIMEOUT_MS 10000
#define LOCAL_ESPLUS_BACKPRESSURE_TIMEOUT_MS 1000
#define LOCAL_ESPLUS_VIDEO_WIDTH 640
#define LOCAL_ESPLUS_VIDEO_HEIGHT 360

typedef struct {
    int width;
    int height;
    int fps;
} local_video_description;

typedef struct {
    int width;
    int height;
    int rc;
} local_window_request;

typedef struct {
    void *ecore_lib;
    void *ecore_wl2_lib;
    int (*ecore_init)(void);
    int (*ecore_shutdown)(void);
    int (*ecore_wl2_init)(void);
    int (*ecore_wl2_shutdown)(void);
    void *(*display_connect)(const char *);
    void (*display_disconnect)(void *);
    void *(*window_new)(void *, void *, int, int, int, int);
    void (*window_show)(void *);
    void (*window_lower)(void *);
    void (*window_activate)(void *);
    void (*window_alpha_set)(void *, unsigned char);
    void (*window_free)(void *);
    void (*display_flush)(void *);
    void (*display_screen_size_get)(void *, int *, int *);
    void (*display_sync)(void *);
    void *(*main_loop_thread_safe_call_sync)(void *(*)(void *), void *);
    void *display;
    void *window;
    int ecore_initialized;
    int wl2_initialized;
} local_ecore_context;

typedef struct {
    pthread_mutex_t control_mutex;
    pthread_mutex_t feeder_mutex;
    pthread_mutex_t state_mutex;
    pthread_cond_t state_changed;
    pthread_t worker;
    int worker_started;
    atomic_int state;
    atomic_int stop_requested;
    atomic_int worker_finished;
    atomic_int error_code;
    atomic_uint generation;
    atomic_uint callbacks_inflight;
    int ready_audio;
    int ready_video;
    int prepare_done;
    int prepare_success;
    int started;
    int bound;
    int feeder_initialized;
    int video_submitted;
    char error[192];

    wmp_esplus_api_t api;
    wmp_esplus_adapter_t adapter;
    void *player;
    local_ecore_context ecore;
    ml_local_test_feeder feeder;

    uint8_t *video_data;
    size_t video_size;
    uint8_t *audio_data;
    size_t audio_size;
    ml_local_test_packet *video_packets;
    size_t video_count;
    ml_local_test_packet *audio_packets;
    size_t audio_count;
    int64_t timestamp_origin_us;
    int audio_codec;
    int audio_channels;
    ml_audio_route_result audio_route;
    uint16_t opus_pre_skip_samples;
    int audio_sample_rate;
    int legacy_mode_enabled;
    int game_mode_enabled;
    int audio_sync_enabled;
    int video_sync_enabled;
    int disable_preroll;
    int prepared;
    const ml_local_test_packet *pending_audio[32];
    size_t pending_audio_count;
    uint8_t *audio_codec_data;
    size_t audio_codec_data_size;
    local_video_description video;
} local_esplus_test;

static local_esplus_test g_test = {
    .control_mutex = PTHREAD_MUTEX_INITIALIZER,
    .feeder_mutex = PTHREAD_MUTEX_INITIALIZER,
    .state_mutex = PTHREAD_MUTEX_INITIALIZER,
    .state_changed = PTHREAD_COND_INITIALIZER,
    .state = ATOMIC_VAR_INIT(LOCAL_ESPLUS_IDLE),
    .stop_requested = ATOMIC_VAR_INIT(0),
    .worker_finished = ATOMIC_VAR_INIT(1),
    .error_code = ATOMIC_VAR_INIT(0),
    .generation = ATOMIC_VAR_INIT(0),
    .callbacks_inflight = ATOMIC_VAR_INIT(0)
};

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static struct timespec realtime_deadline_ms(unsigned timeout_ms)
{
    struct timespec result;
    clock_gettime(CLOCK_REALTIME, &result);
    result.tv_sec += (time_t)(timeout_ms / 1000u);
    result.tv_nsec += (long)(timeout_ms % 1000u) * 1000000l;
    if (result.tv_nsec >= 1000000000l) {
        ++result.tv_sec;
        result.tv_nsec -= 1000000000l;
    }
    return result;
}

static void set_error(local_esplus_test *test, const char *reason, int code)
{
    pthread_mutex_lock(&test->state_mutex);
    if (test->error[0] == '\0') {
        snprintf(test->error, sizeof(test->error), "%s",
                 reason ? reason : "unknown");
        atomic_store_explicit(&test->error_code, code, memory_order_release);
    }
    pthread_cond_broadcast(&test->state_changed);
    pthread_mutex_unlock(&test->state_mutex);
    if (__atomic_load_n(&test->feeder_initialized, __ATOMIC_ACQUIRE))
        (void)ml_local_test_feeder_stop(&test->feeder);
}

static int wait_for(local_esplus_test *test, int (*predicate)(local_esplus_test *),
                    unsigned timeout_ms)
{
    struct timespec deadline = realtime_deadline_ms(timeout_ms);
    int result = 0;
    pthread_mutex_lock(&test->state_mutex);
    while (!atomic_load_explicit(&test->stop_requested, memory_order_acquire) &&
           atomic_load_explicit(&test->error_code, memory_order_acquire) == 0 &&
           !predicate(test)) {
        int rc = pthread_cond_timedwait(&test->state_changed,
                                        &test->state_mutex, &deadline);
        if (rc != 0) break;
    }
    result = !atomic_load_explicit(&test->stop_requested, memory_order_acquire) &&
             atomic_load_explicit(&test->error_code, memory_order_acquire) == 0 &&
             predicate(test);
    pthread_mutex_unlock(&test->state_mutex);
    return result;
}

static int ready_predicate(local_esplus_test *test)
{
    return test->ready_audio && test->ready_video;
}

static int prepare_predicate(local_esplus_test *test)
{
    return test->prepare_done;
}

static local_esplus_test *callback_owner(void *context)
{
    unsigned generation = (unsigned)(uintptr_t)context;
    if (generation == 0 ||
        generation != atomic_load_explicit(&g_test.generation, memory_order_acquire))
        return NULL;

    atomic_fetch_add_explicit(&g_test.callbacks_inflight, 1, memory_order_acq_rel);
    if (generation != atomic_load_explicit(&g_test.generation, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&g_test.callbacks_inflight, 1, memory_order_acq_rel);
        return NULL;
    }
    return &g_test;
}

static void callback_leave(local_esplus_test *test)
{
    if (test)
        atomic_fetch_sub_explicit(&test->callbacks_inflight, 1, memory_order_acq_rel);
}

static void callback_ready(wmp_esplus_stream_e stream, void *context)
{
    local_esplus_test *test = callback_owner(context);
    if (!test) return;
    if (atomic_load_explicit(&test->stop_requested, memory_order_acquire)) {
        callback_leave(test);
        return;
    }
    pthread_mutex_lock(&test->state_mutex);
    if (stream == WMP_ESPLUS_STREAM_VIDEO) test->ready_video = 1;
    else if (stream == WMP_ESPLUS_STREAM_AUDIO) test->ready_audio = 1;
    pthread_cond_broadcast(&test->state_changed);
    pthread_mutex_unlock(&test->state_mutex);
    callback_leave(test);
}

static void callback_prepared(bool success, void *context)
{
    local_esplus_test *test = callback_owner(context);
    if (!test) return;
    if (atomic_load_explicit(&test->stop_requested, memory_order_acquire)) {
        callback_leave(test);
        return;
    }
    pthread_mutex_lock(&test->state_mutex);
    test->prepare_success = success ? 1 : 0;
    test->prepare_done = 1;
    pthread_cond_broadcast(&test->state_changed);
    pthread_mutex_unlock(&test->state_mutex);
    callback_leave(test);
}

static void callback_error(int error, void *context)
{
    local_esplus_test *test = callback_owner(context);
    if (!test) return;
    set_error(test, "esplus_native_error", error ? error : -1);
    callback_leave(test);
}

static void callback_buffer(wmp_esplus_stream_e stream,
                            wmp_esplus_buffer_status_e status, void *context)
{
    (void)stream;
    (void)status;
    (void)context;
}

static void callback_conflict(void *context)
{
    local_esplus_test *test = callback_owner(context);
    if (!test) return;
    set_error(test, "esplus_resource_conflict", -1);
    callback_leave(test);
}

static void callback_eos(void *context)
{
    (void)context;
}

static void callback_seek(void *context)
{
    (void)context;
}

static void cleanup_payloads(local_esplus_test *test)
{
    free(test->video_packets);
    free(test->audio_packets);
    free(test->video_data);
    free(test->audio_data);
    free(test->audio_codec_data);
    test->video_packets = NULL;
    test->audio_packets = NULL;
    test->video_data = NULL;
    test->audio_data = NULL;
    test->audio_codec_data = NULL;
    test->video_count = test->audio_count = 0;
    test->video_size = test->audio_size = 0;
    test->audio_codec_data_size = 0;
}

static int parse_video_description(const uint8_t *data, size_t size,
                                   const ml_local_test_packet *packets,
                                   size_t packet_count,
                                   local_video_description *description)
{
    h264_stream_t *parser;
    size_t p;
    int found = 0;

    if (!data || !size || !packets || !packet_count || !description)
        return -1;
    parser = h264_new();
    if (!parser) return -1;

    for (p = 0; p < packet_count && !found; ++p) {
        const uint8_t *bytes = packets[p].data;
        size_t length = packets[p].size;
        size_t cursor = 0;
        while (cursor + 3 <= length) {
            size_t start = length, prefix = 0, end;
            for (size_t i = cursor; i + 3 <= length; ++i) {
                if (bytes[i] == 0 && bytes[i + 1] == 0 &&
                    bytes[i + 2] == 1) {
                    start = i;
                    prefix = 3;
                    break;
                }
                if (i + 4 <= length && bytes[i] == 0 && bytes[i + 1] == 0 &&
                    bytes[i + 2] == 0 && bytes[i + 3] == 1) {
                    start = i;
                    prefix = 4;
                    break;
                }
            }
            if (start == length) break;
            end = length;
            for (size_t i = start + prefix; i + 3 <= length; ++i) {
                if (bytes[i] == 0 && bytes[i + 1] == 0 &&
                    (bytes[i + 2] == 1 ||
                     (i + 4 <= length && bytes[i + 2] == 0 && bytes[i + 3] == 1))) {
                    end = i;
                    break;
                }
            }
            while (end > start + prefix && bytes[end - 1] == 0) --end;
            if (end > start + prefix && (bytes[start + prefix] & 0x1f) == 7) {
                size_t nal_size = end - (start + prefix);
                uint8_t *nal = (uint8_t *)malloc(nal_size);
                if (!nal) {
                    h264_free(parser);
                    return -1;
                }
                memcpy(nal, bytes + start + prefix, nal_size);
                if (read_nal_unit(parser, nal, (int)nal_size) >= 0 &&
                    parser->sps) {
                    const sps_t *sps = parser->sps;
                    int chroma = sps->chroma_format_idc;
                    int frame_factor = 2 - sps->frame_mbs_only_flag;
                    int sub_width = (chroma == 1 || chroma == 2) ? 2 : 1;
                    int sub_height = chroma == 1 ? 2 : 1;
                    int crop_unit_x = chroma == 0 ? 1 : sub_width;
                    int crop_unit_y = chroma == 0 ? frame_factor :
                                      sub_height * frame_factor;
                    int coded_width = (sps->pic_width_in_mbs_minus1 + 1) * 16;
                    int coded_height = frame_factor *
                        (sps->pic_height_in_map_units_minus1 + 1) * 16;
                    int crop_x = sps->frame_cropping_flag
                        ? (sps->frame_crop_left_offset +
                           sps->frame_crop_right_offset) * crop_unit_x : 0;
                    int crop_y = sps->frame_cropping_flag
                        ? (sps->frame_crop_top_offset +
                           sps->frame_crop_bottom_offset) * crop_unit_y : 0;
                    description->width = coded_width - crop_x;
                    description->height = coded_height - crop_y;
                    found = description->width > 0 && description->height > 0;
                }
                free(nal);
            }
            cursor = end > start ? end : start + prefix;
        }
    }

    h264_free(parser);
    if (!found || packets[0].duration_us <= 0) return -1;
    description->fps = (int)((1000000ll + packets[0].duration_us / 2) /
                             packets[0].duration_us);
    return description->fps > 0 ? 0 : -1;
}

static int copy_indexed_stream(const uint8_t *source, size_t source_size,
                               const ml_local_esplus_packet_index *index,
                               size_t count, ml_local_test_stream stream,
                               uint8_t **owned_data,
                               ml_local_test_packet **owned_packets)
{
    uint64_t expected_offset = 0;
    size_t i;
    uint8_t *data_copy;
    ml_local_test_packet *packets;

    if (!source || !source_size || !index || !count ||
        source_size > UINT32_MAX || count > SIZE_MAX / sizeof(*packets))
        return -1;

    data_copy = (uint8_t *)malloc(source_size);
    packets = (ml_local_test_packet *)calloc(count, sizeof(*packets));
    if (!data_copy || !packets) {
        free(data_copy);
        free(packets);
        return -1;
    }
    memcpy(data_copy, source, source_size);

    for (i = 0; i < count; ++i) {
        const ml_local_esplus_packet_index *entry = &index[i];
        if (entry->offset != expected_offset || entry->size == 0 ||
            entry->duration_us <= 0 ||
            (uint64_t)entry->offset > source_size ||
            (uint64_t)entry->size > source_size - entry->offset ||
            (i > 0 && ((stream == ML_LOCAL_TEST_VIDEO &&
                        entry->dts_us < index[i - 1].dts_us) ||
                       (stream == ML_LOCAL_TEST_AUDIO &&
                        entry->pts_us < index[i - 1].pts_us)))) {
            free(data_copy);
            free(packets);
            return -1;
        }
        packets[i].stream = stream;
        packets[i].data = data_copy + entry->offset;
        packets[i].size = entry->size;
        packets[i].pts_us = entry->pts_us;
        packets[i].dts_us = entry->dts_us;
        packets[i].duration_us = entry->duration_us;
        packets[i].keyframe = entry->keyframe != 0;
        packets[i].skip_samples = entry->skip_samples;
        packets[i].discard_padding_samples = entry->discard_padding_samples;
        expected_offset += entry->size;
    }

    if (expected_offset != source_size) {
        free(data_copy);
        free(packets);
        return -1;
    }
    *owned_data = data_copy;
    *owned_packets = packets;
    return 0;
}

static int validate_opus_head(const uint8_t *data, size_t size, int channels)
{
    size_t i;
    unsigned streams, coupled, coded_channels;
    if (!data || size < 19 || memcmp(data, "OpusHead", 8) != 0 ||
        data[8] == 0 || data[9] != channels)
        return 0;
    if (data[18] == 0) return channels == 2 && size == 19;
    if (data[18] != 1 || size != (size_t)(21 + channels)) return 0;
    streams = data[19];
    coupled = data[20];
    coded_channels = streams + coupled;
    if (streams == 0 || coupled > streams || coded_channels > 255) return 0;
    for (i = 0; i < (size_t)channels; ++i) {
        if (data[21 + i] != 255 && data[21 + i] >= coded_channels)
            return 0;
    }
    return 1;
}

static int load_ecore(local_ecore_context *ctx)
{
#define LOAD_ECORE(lib, field, symbol) do { \
    *(void **)(&ctx->field) = dlsym((lib), (symbol)); \
    if (!ctx->field) goto fail; \
} while (0)
    ctx->ecore_lib = dlopen("libecore.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!ctx->ecore_lib) goto fail;
    ctx->ecore_wl2_lib = dlopen("libecore_wl2.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!ctx->ecore_wl2_lib) goto fail;

    LOAD_ECORE(ctx->ecore_lib, ecore_init, "ecore_init");
    LOAD_ECORE(ctx->ecore_lib, ecore_shutdown, "ecore_shutdown");
    LOAD_ECORE(ctx->ecore_lib, main_loop_thread_safe_call_sync,
               "ecore_main_loop_thread_safe_call_sync");
    LOAD_ECORE(ctx->ecore_wl2_lib, ecore_wl2_init, "ecore_wl2_init");
    LOAD_ECORE(ctx->ecore_wl2_lib, ecore_wl2_shutdown, "ecore_wl2_shutdown");
    LOAD_ECORE(ctx->ecore_wl2_lib, display_connect, "ecore_wl2_display_connect");
    LOAD_ECORE(ctx->ecore_wl2_lib, display_disconnect, "ecore_wl2_display_disconnect");
    LOAD_ECORE(ctx->ecore_wl2_lib, window_new, "ecore_wl2_window_new");
    LOAD_ECORE(ctx->ecore_wl2_lib, window_show, "ecore_wl2_window_show");
    LOAD_ECORE(ctx->ecore_wl2_lib, window_alpha_set, "ecore_wl2_window_alpha_set");
    LOAD_ECORE(ctx->ecore_wl2_lib, window_free, "ecore_wl2_window_free");
    LOAD_ECORE(ctx->ecore_wl2_lib, display_flush, "ecore_wl2_display_flush");
    ctx->window_lower = (void (*)(void *))dlsym(ctx->ecore_wl2_lib,
                                                "ecore_wl2_window_lower");
    ctx->window_activate = (void (*)(void *))dlsym(ctx->ecore_wl2_lib,
                                                  "ecore_wl2_window_activate");
    ctx->display_screen_size_get =
        (void (*)(void *, int *, int *))dlsym(ctx->ecore_wl2_lib,
                                              "ecore_wl2_display_screen_size_get");
    ctx->display_sync = (void (*)(void *))dlsym(ctx->ecore_wl2_lib,
                                                "ecore_wl2_display_sync");
    return 0;
fail:
    if (ctx->ecore_wl2_lib) dlclose(ctx->ecore_wl2_lib);
    if (ctx->ecore_lib) dlclose(ctx->ecore_lib);
    memset(ctx, 0, sizeof(*ctx));
    return -1;
#undef LOAD_ECORE
}

static void *create_window_main(void *opaque)
{
    local_window_request *request = (local_window_request *)opaque;
    local_ecore_context *ctx = &g_test.ecore;
    int screen_width = 0, screen_height = 0;
    int video_width, video_height;
    wmp_esplus_call_result_t result;

    if (ctx->ecore_wl2_init() <= 0) {
        request->rc = -1;
        return NULL;
    }
    ctx->wl2_initialized = 1;
    ctx->display = ctx->display_connect(NULL);
    if (!ctx->display) {
        request->rc = -2;
        return NULL;
    }
    if (ctx->display_sync) ctx->display_sync(ctx->display);
    if (ctx->display_screen_size_get)
        ctx->display_screen_size_get(ctx->display, &screen_width, &screen_height);
    if (screen_width <= 0 || screen_height <= 0) {
        screen_width = 1920;
        screen_height = 1080;
    }
    ctx->window = ctx->window_new(ctx->display, NULL, 0, 0,
                                  screen_width, screen_height);
    if (!ctx->window) {
        request->rc = -3;
        return NULL;
    }
    ctx->window_alpha_set(ctx->window, 0);
    ctx->window_show(ctx->window);
    if (ctx->window_activate) ctx->window_activate(ctx->window);
    ctx->display_flush(ctx->display);
    if (ctx->display_sync) ctx->display_sync(ctx->display);

    video_width = request->width < LOCAL_ESPLUS_VIDEO_WIDTH
        ? request->width : LOCAL_ESPLUS_VIDEO_WIDTH;
    video_height = request->height < LOCAL_ESPLUS_VIDEO_HEIGHT
        ? request->height : LOCAL_ESPLUS_VIDEO_HEIGHT;
    if (video_width > screen_width) video_width = screen_width;
    if (video_height > screen_height) video_height = screen_height;

    result = wmp_esplus_adapter_set_ecore_display(
        &g_test.adapter, 1 /* OVERLAY */, ctx->window,
        (screen_width - video_width) / 2,
        (screen_height - video_height) / 2,
        video_width, video_height);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        request->rc = -4;
        return NULL;
    }
    result = wmp_esplus_adapter_set_display_mode(&g_test.adapter,
                                                 0 /* LETTER_BOX */);
    request->rc = result.status == WMP_ESPLUS_CALL_SUCCESS ? 0 : 1;
    return NULL;
}

static void *reveal_window_main(void *opaque)
{
    local_ecore_context *ctx = (local_ecore_context *)opaque;
    if (!ctx || !ctx->window) return NULL;
    if (ctx->window_lower) ctx->window_lower(ctx->window);
    ctx->window_alpha_set(ctx->window, 1);
    if (ctx->display) ctx->display_flush(ctx->display);
    return NULL;
}

static void *destroy_window_main(void *opaque)
{
    local_ecore_context *ctx = (local_ecore_context *)opaque;
    if (!ctx) return NULL;
    if (ctx->window) {
        ctx->window_free(ctx->window);
        ctx->window = NULL;
    }
    if (ctx->display) {
        ctx->display_disconnect(ctx->display);
        ctx->display = NULL;
    }
    if (ctx->wl2_initialized) {
        ctx->ecore_wl2_shutdown();
        ctx->wl2_initialized = 0;
    }
    return NULL;
}

static int create_video_window(local_esplus_test *test)
{
    local_window_request request;
    int init_result;
    if (load_ecore(&test->ecore) != 0) return -1;
    init_result = test->ecore.ecore_init();
    if (init_result <= 0) return -2;
    test->ecore.ecore_initialized = 1;
    request.width = test->video.width;
    request.height = test->video.height;
    request.rc = -99;
    test->ecore.main_loop_thread_safe_call_sync(create_window_main, &request);
    if (request.rc < 0) return request.rc;
    return 0;
}

static void destroy_video_window(local_esplus_test *test)
{
    if (test->ecore.ecore_lib && test->ecore.main_loop_thread_safe_call_sync &&
        (test->ecore.window || test->ecore.display || test->ecore.wl2_initialized))
        test->ecore.main_loop_thread_safe_call_sync(destroy_window_main, &test->ecore);
    if (test->ecore.ecore_initialized && test->ecore.ecore_shutdown)
        test->ecore.ecore_shutdown();
    if (test->ecore.ecore_wl2_lib) dlclose(test->ecore.ecore_wl2_lib);
    if (test->ecore.ecore_lib) dlclose(test->ecore.ecore_lib);
    memset(&test->ecore, 0, sizeof(test->ecore));
}

static int submit_native_packet(local_esplus_test *test,
                                const ml_local_test_packet *packet)
{
    wmp_esplus_packet_t native_packet;
    wmp_esplus_submit_result_t result;
    uint64_t deadline;
    int64_t relative_pts;

    relative_pts = packet->pts_us - test->timestamp_origin_us;
    if (relative_pts < 0 || (uint64_t)relative_pts > UINT64_MAX / 1000ull ||
        packet->duration_us <= 0 ||
        (uint64_t)packet->duration_us > UINT64_MAX / 1000ull)
        return -1;

    memset(&native_packet, 0, sizeof(native_packet));
    native_packet.type = packet->stream == ML_LOCAL_TEST_VIDEO
        ? WMP_ESPLUS_STREAM_VIDEO : WMP_ESPLUS_STREAM_AUDIO;
    native_packet.data = packet->data;
    native_packet.size = packet->size;
    native_packet.pts_ns = (uint64_t)relative_pts * 1000ull;
    native_packet.duration_ns = (uint64_t)packet->duration_us * 1000ull;

    deadline = monotonic_ns() +
        (uint64_t)LOCAL_ESPLUS_BACKPRESSURE_TIMEOUT_MS * 1000000ull;
    do {
        result = wmp_esplus_adapter_submit(&test->adapter, &native_packet);
        if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
            if (packet->stream == ML_LOCAL_TEST_VIDEO &&
                !__atomic_exchange_n(&test->video_submitted, 1, __ATOMIC_ACQ_REL)) {
                if (test->ecore.main_loop_thread_safe_call_sync)
                    test->ecore.main_loop_thread_safe_call_sync(
                        reveal_window_main, &test->ecore);
            }
            return 0;
        }
        if (result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE)
            break;
        if (atomic_load_explicit(&test->stop_requested, memory_order_acquire))
            return -1;
        {
            struct timespec pause = { 0, 2000000 };
            nanosleep(&pause, NULL);
        }
    } while (monotonic_ns() < deadline);

    set_error(test, "esplus_packet_submit_failed", result.raw_status);
    return -1;
}

static int submit_packet(void *opaque, const ml_local_test_packet *packet)
{
    local_esplus_test *test = (local_esplus_test *)opaque;
    size_t i;
    wmp_esplus_call_result_t start_result;

    if (!test || !packet ||
        atomic_load_explicit(&test->stop_requested, memory_order_acquire) ||
        atomic_load_explicit(&test->error_code, memory_order_acquire) != 0)
        return -1;

    /*
     * Keep audio behind the first post-prepare video packet, matching the
     * streaming player's start hand-off. Preserve early audio packets and
     * submit them with their original PTS immediately after start succeeds.
     */
    if (test->prepared && !test->started &&
        packet->stream == ML_LOCAL_TEST_AUDIO) {
        if (test->pending_audio_count >=
            sizeof(test->pending_audio) / sizeof(test->pending_audio[0])) {
            set_error(test, "esplus_audio_preroll_queue_full", -1);
            return -1;
        }
        test->pending_audio[test->pending_audio_count++] = packet;
        return 0;
    }

    if (test->prepared && !test->started &&
        packet->stream == ML_LOCAL_TEST_VIDEO) {
        start_result = wmp_esplus_adapter_start(&test->adapter);
        if (start_result.status != WMP_ESPLUS_CALL_SUCCESS) {
            set_error(test, "esplus_start_failed", start_result.raw_status);
            return -1;
        }
        test->started = 1;
        for (i = 0; i < test->pending_audio_count; ++i) {
            if (submit_native_packet(test, test->pending_audio[i]) != 0)
                return -1;
        }
        test->pending_audio_count = 0;
    }

    return submit_native_packet(test, packet);
}

enum {
    LOCAL_ESPLUS_LOW_LATENCY_AUDIO = 0x0001,
    LOCAL_ESPLUS_LOW_LATENCY_VIDEO = 0x0010,
    LOCAL_ESPLUS_LOW_LATENCY_DISABLE_SYNC = 0x0100,
    LOCAL_ESPLUS_LOW_LATENCY_DISABLE_PREROLL = 0x0200,
    LOCAL_ESPLUS_LOW_LATENCY_GAME_MODE = 0x2000
};

static void configure_player_options(local_esplus_test *test,
                                     int legacy_mode, int game_mode,
                                     int audio_sync, int video_sync)
{
    int modern_mode;
    int selected_mode;
    int raw_status = INT_MIN;
    wmp_esplus_call_result_t result;

    test->disable_preroll = 0;
    if (test->api.selected_family != WMP_ESPLUS_FAMILY_SET)
        return;

    modern_mode = LOCAL_ESPLUS_LOW_LATENCY_VIDEO |
        LOCAL_ESPLUS_LOW_LATENCY_DISABLE_PREROLL |
        (game_mode ? LOCAL_ESPLUS_LOW_LATENCY_GAME_MODE : 0) |
        (audio_sync ? LOCAL_ESPLUS_LOW_LATENCY_AUDIO : 0) |
        (video_sync ? 0 : LOCAL_ESPLUS_LOW_LATENCY_DISABLE_SYNC);
    selected_mode = legacy_mode ? 0 : modern_mode;

    result = wmp_esplus_adapter_set_low_latency_mode(
        &test->adapter, selected_mode, &raw_status);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS &&
        result.status != WMP_ESPLUS_CALL_MISSING_FUNCTION &&
        result.status != WMP_ESPLUS_CALL_NOT_SUPPORTED &&
        result.status != WMP_ESPLUS_CALL_INVALID_ARGUMENT &&
        !legacy_mode && game_mode) {
        selected_mode = modern_mode & ~LOCAL_ESPLUS_LOW_LATENCY_GAME_MODE;
        result = wmp_esplus_adapter_set_low_latency_mode(
            &test->adapter, selected_mode, &raw_status);
    }
    if (result.status == WMP_ESPLUS_CALL_SUCCESS &&
        (selected_mode & LOCAL_ESPLUS_LOW_LATENCY_DISABLE_PREROLL))
        test->disable_preroll = 1;
}

static int register_streams(local_esplus_test *test)
{
    wmp_esplus_video_info_t video_info;
    wmp_esplus_audio_info_t audio_info;
    wmp_esplus_call_result_t result;

    memset(&video_info, 0, sizeof(video_info));
    video_info.mime_type = WMP_ESPLUS_VIDEO_MIME_H264;
    video_info.width = (uint32_t)test->video.width;
    video_info.height = (uint32_t)test->video.height;
    video_info.max_width = video_info.width;
    video_info.max_height = video_info.height;
    video_info.frame_rate_num = (uint32_t)test->video.fps;
    video_info.frame_rate_den = 1;
    video_info.stride = video_info.width;
    video_info.slice_height = video_info.height;
    video_info.frame_rate = (uint32_t)test->video.fps;
    video_info.interlaced = 0;
    result = wmp_esplus_adapter_set_video_info(&test->adapter, &video_info);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        set_error(test, "esplus_video_registration_failed", result.raw_status);
        return -1;
    }

    memset(&audio_info, 0, sizeof(audio_info));
    audio_info.mime_type = test->audio_route.output_format == ML_AUDIO_OUTPUT_AC3
        ? WMP_ESPLUS_AUDIO_MIME_AC3 : WMP_ESPLUS_AUDIO_MIME_OPUS;
    audio_info.bitrate = test->audio_route.output_format == ML_AUDIO_OUTPUT_AC3
        ? 384000u : 0u;
    audio_info.channels = (uint32_t)test->audio_route.output_channels;
    audio_info.sample_rate = (uint32_t)test->audio_route.output_sample_rate;
    audio_info.codec_data = test->audio_route.output_format == ML_AUDIO_OUTPUT_OPUS
        ? test->audio_codec_data : NULL;
    audio_info.codec_data_size = test->audio_route.output_format == ML_AUDIO_OUTPUT_OPUS
        ? (uint32_t)test->audio_codec_data_size : 0u;
    result = wmp_esplus_adapter_set_audio_info(&test->adapter, &audio_info);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        set_error(test, "esplus_audio_registration_failed", result.raw_status);
        return -1;
    }
    return 0;
}

static int64_t feeder_clock_us(const ml_local_test_packet *packet)
{
    return packet->stream == ML_LOCAL_TEST_VIDEO ? packet->dts_us : packet->pts_us;
}

/*
 * Match the normal ESPlus startup contract when DisablePreroll is not active:
 * queue an IDR plus two following video access units and the audio packets
 * whose presentation times fall within that video preroll before prepare_async.
 * All submissions still happen on this dedicated worker, never the main thread.
 */
static int prime_preroll(local_esplus_test *test,
                         size_t *video_start, size_t *audio_start)
{
    const size_t video_prime_count = test->video_count < 3
        ? test->video_count : 3;
    size_t audio_prime_count = 0;
    size_t vi = 0, ai = 0;
    int64_t video_preroll_end;

    if (video_prime_count < 3 || !test->video_packets[0].keyframe)
        return -1;
    video_preroll_end = test->video_count > video_prime_count
        ? test->video_packets[video_prime_count].dts_us
        : test->video_packets[video_prime_count - 1].dts_us;
    while (audio_prime_count < test->audio_count &&
           test->audio_packets[audio_prime_count].pts_us <= video_preroll_end)
        ++audio_prime_count;
    if (audio_prime_count == 0) return -1;

    while (vi < video_prime_count || ai < audio_prime_count) {
        const ml_local_test_packet *packet;
        if (vi >= video_prime_count) {
            packet = &test->audio_packets[ai++];
        } else if (ai >= audio_prime_count) {
            packet = &test->video_packets[vi++];
        } else if (feeder_clock_us(&test->video_packets[vi]) <=
                   feeder_clock_us(&test->audio_packets[ai])) {
            packet = &test->video_packets[vi++];
        } else {
            packet = &test->audio_packets[ai++];
        }
        if (submit_packet(test, packet) != 0) return -1;
    }

    *video_start = video_prime_count;
    *audio_start = audio_prime_count;
    return 0;
}

static void teardown_player(local_esplus_test *test)
{
    unsigned generation = atomic_fetch_add_explicit(
        &test->generation, 1, memory_order_acq_rel) + 1;
    if (generation == 0)
        (void)atomic_fetch_add_explicit(&test->generation, 1, memory_order_acq_rel);

    while (atomic_load_explicit(&test->callbacks_inflight, memory_order_acquire) != 0) {
        struct timespec pause = { 0, 1000000 };
        nanosleep(&pause, NULL);
    }

    pthread_mutex_lock(&test->feeder_mutex);
    if (__atomic_load_n(&test->feeder_initialized, __ATOMIC_ACQUIRE)) {
        (void)ml_local_test_feeder_stop(&test->feeder);
        (void)ml_local_test_feeder_join(&test->feeder);
        ml_local_test_feeder_destroy(&test->feeder);
        __atomic_store_n(&test->feeder_initialized, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&test->feeder_mutex);

    if (test->player) {
        (void)wmp_esplus_adapter_stop(&test->adapter);
        (void)wmp_esplus_adapter_close(&test->adapter);
        if (test->api.destroy)
            (void)wmp_esplus_adapter_destroy(&test->adapter);
        test->player = NULL;
    }
    if (test->bound) {
        wmp_esplus_adapter_unbind(&test->adapter);
        test->bound = 0;
    }
    if (test->api.library) wmp_esplus_close(&test->api);
    test->started = 0;
    test->prepared = 0;
    test->pending_audio_count = 0;
    destroy_video_window(test);
    cleanup_payloads(test);
}

static void *worker_main(void *opaque)
{
    local_esplus_test *test = (local_esplus_test *)opaque;
    char report[2048];
    wmp_esplus_probe_result_e probe;
    wmp_esplus_callbacks_t callbacks;
    wmp_esplus_call_result_t result;
    ml_local_test_feeder_config feeder_config;
    size_t feeder_video_start = 0, feeder_audio_start = 0;
    int success = 0;

    if (atomic_load_explicit(&test->stop_requested, memory_order_acquire))
        goto done;
    memset(&test->api, 0, sizeof(test->api));
    memset(&test->adapter, 0, sizeof(test->adapter));
    memset(report, 0, sizeof(report));
    probe = wmp_esplus_probe(&test->api, report, sizeof(report));
    if (probe != WMP_ESPLUS_PROBE_OK) {
        set_error(test, "esplus_probe_failed", (int)probe);
        goto done;
    }

    test->player = wmp_esplus_adapter_create(&test->api);
    if (!test->player) {
        set_error(test, "esplus_create_failed", -1);
        goto done;
    }

    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.error = callback_error;
    callbacks.buffer_status = callback_buffer;
    callbacks.resource_conflicted = callback_conflict;
    callbacks.eos = callback_eos;
    callbacks.seek_done = callback_seek;
    callbacks.ready_to_prepare = callback_ready;
    callbacks.prepare_async_done = callback_prepared;
    test->bound = 1; /* Retain/unbind adapter storage even after a partial SET bind. */
    if (wmp_esplus_adapter_bind(&test->adapter, &test->api, test->player,
                                &callbacks,
                                (void *)(uintptr_t)atomic_load_explicit(
                                    &test->generation, memory_order_acquire)) != 0) {
        set_error(test, "esplus_callback_bind_failed", -1);
        goto done;
    }

    result = wmp_esplus_adapter_open(&test->adapter);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        set_error(test, "esplus_open_failed", result.raw_status);
        goto done;
    }
    configure_player_options(test, test->legacy_mode_enabled,
                             test->game_mode_enabled,
                             test->audio_sync_enabled,
                             test->video_sync_enabled);

    if (create_video_window(test) != 0) {
        set_error(test, "esplus_video_window_failed", -1);
        goto done;
    }
    if (register_streams(test) != 0) goto done;

    if (!test->disable_preroll) {
        if (!wait_for(test, ready_predicate, LOCAL_ESPLUS_SETUP_TIMEOUT_MS)) {
            if (!atomic_load_explicit(&test->stop_requested, memory_order_acquire) &&
                atomic_load_explicit(&test->error_code, memory_order_acquire) == 0)
                set_error(test, "esplus_ready_to_prepare_timeout", -1);
            goto done;
        }
        if (prime_preroll(test, &feeder_video_start, &feeder_audio_start) != 0) {
            if (atomic_load_explicit(&test->error_code, memory_order_acquire) == 0 &&
                !atomic_load_explicit(&test->stop_requested, memory_order_acquire))
                set_error(test, "esplus_preroll_submit_failed", -1);
            goto done;
        }
    }

    result = wmp_esplus_adapter_prepare_async(&test->adapter);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        set_error(test, "esplus_prepare_async_failed", result.raw_status);
        goto done;
    }
    if (!wait_for(test, prepare_predicate, LOCAL_ESPLUS_SETUP_TIMEOUT_MS)) {
        if (!atomic_load_explicit(&test->stop_requested, memory_order_acquire) &&
            atomic_load_explicit(&test->error_code, memory_order_acquire) == 0)
            set_error(test, "esplus_prepare_timeout", -1);
        goto done;
    }
    if (!test->prepare_success) {
        set_error(test, "esplus_prepare_rejected", -1);
        goto done;
    }
    test->prepared = 1;
    test->pending_audio_count = 0;

    if (atomic_load_explicit(&test->stop_requested, memory_order_acquire))
        goto done;

    memset(&feeder_config, 0, sizeof(feeder_config));
    feeder_config.video = test->video_packets + feeder_video_start;
    feeder_config.video_count = test->video_count - feeder_video_start;
    feeder_config.audio = test->audio_packets + feeder_audio_start;
    feeder_config.audio_count = test->audio_count - feeder_audio_start;
    feeder_config.submit = submit_packet;
    feeder_config.userdata = test;
    pthread_mutex_lock(&test->feeder_mutex);
    if (ml_local_test_feeder_init(&test->feeder) != 0) {
        pthread_mutex_unlock(&test->feeder_mutex);
        set_error(test, "local_feeder_init_failed", -1);
        goto done;
    }
    __atomic_store_n(&test->feeder_initialized, 1, __ATOMIC_RELEASE);
    if (ml_local_test_feeder_start(&test->feeder, &feeder_config) != 0) {
        pthread_mutex_unlock(&test->feeder_mutex);
        set_error(test, "local_feeder_start_failed", -1);
        goto done;
    }
    pthread_mutex_unlock(&test->feeder_mutex);
    {
        int expected_state = LOCAL_ESPLUS_STARTING;
        (void)atomic_compare_exchange_strong_explicit(
            &test->state, &expected_state, LOCAL_ESPLUS_RUNNING,
            memory_order_acq_rel, memory_order_acquire);
    }
    if (ml_local_test_feeder_join(&test->feeder) != 0 ||
        test->feeder.result < 0) {
        if (!atomic_load_explicit(&test->stop_requested, memory_order_acquire))
            set_error(test, "local_feeder_failed", test->feeder.result);
        goto done;
    }
    success = !atomic_load_explicit(&test->stop_requested, memory_order_acquire) &&
              atomic_load_explicit(&test->error_code, memory_order_acquire) == 0 &&
              test->started &&
              __atomic_load_n(&test->video_submitted, __ATOMIC_ACQUIRE);

done:
    teardown_player(test);
    if (success) atomic_store_explicit(&test->state, LOCAL_ESPLUS_FINISHED,
                                       memory_order_release);
    else if (atomic_load_explicit(&test->stop_requested, memory_order_acquire))
        atomic_store_explicit(&test->state, LOCAL_ESPLUS_FINISHED, memory_order_release);
    else atomic_store_explicit(&test->state, LOCAL_ESPLUS_FAILED,
                               memory_order_release);
    atomic_store_explicit(&test->worker_finished, 1, memory_order_release);
    return NULL;
}

static int validate_input(local_esplus_test *test,
                          const uint8_t *video_data, size_t video_size,
                          const ml_local_esplus_packet_index *video_index,
                          size_t video_count,
                          const uint8_t *audio_data, size_t audio_size,
                          const ml_local_esplus_packet_index *audio_index,
                          size_t audio_count, int audio_codec,
                          int audio_channels, int requested_output_channels,
                          int audio_sample_rate,
                          const uint8_t *audio_codec_data,
                          size_t audio_codec_data_size,
                          ml_audio_playback_mode audio_playback_mode,
                          int optical_output_enabled)
{
    size_t i;
    int64_t origin, maximum_pts;
    ml_audio_route_request routeRequest;
    ml_audio_route_capabilities routeCapabilities;
    ml_audio_route_status routeStatus;
    if (audio_codec != 1 && audio_codec != 2) return -3;
    if (audio_channels != 6) return -4;
    if (requested_output_channels != 2 && requested_output_channels != 6 &&
        requested_output_channels != 8) return -4;
    if (audio_sample_rate != 48000) return -5;

    memset(&routeRequest, 0, sizeof(routeRequest));
    memset(&routeCapabilities, 0, sizeof(routeCapabilities));
    routeRequest.engine = ML_AUDIO_ENGINE_ESPLUS;
    routeRequest.source = audio_codec == 1
        ? ML_AUDIO_SOURCE_AC3_51 : ML_AUDIO_SOURCE_OPUS_51;
    routeRequest.playback_mode = audio_playback_mode;
    routeRequest.dolby_passthrough_enabled = optical_output_enabled != 0;
    routeRequest.channels = audio_channels;
    routeRequest.sample_rate = audio_sample_rate;
    routeRequest.requested_output_channels = requested_output_channels;
    routeRequest.channel_layout = ML_AUDIO_LAYOUT_DEFAULT;
    routeCapabilities.opus_decoder = ML_AUDIO_CAP_AVAILABLE;
    routeCapabilities.ac3_decoder = ML_AUDIO_CAP_AVAILABLE;
    routeCapabilities.eac3_encoder = ML_AUDIO_CAP_AVAILABLE;
    routeStatus = ml_audio_resolve_route(&routeRequest, &routeCapabilities,
                                         &test->audio_route);
    if (routeStatus != ML_AUDIO_ROUTE_OK) return -15;
    if (test->audio_route.output_format == ML_AUDIO_OUTPUT_NONE) return -16;
    if (test->audio_route.processing != ML_AUDIO_PROCESS_NONE ||
        (test->audio_route.output_format != ML_AUDIO_OUTPUT_OPUS &&
         test->audio_route.output_format != ML_AUDIO_OUTPUT_AC3)) {
        /* Do not silently substitute compressed DIRECT for the saved route. */
        return -17;
    }
    if (audio_codec == 2 &&
        (audio_codec_data_size > UINT32_MAX ||
         !validate_opus_head(audio_codec_data, audio_codec_data_size,
                             audio_channels))) return -6;
    test->opus_pre_skip_samples = audio_codec == 2
        ? (uint16_t)((uint16_t)audio_codec_data[10] |
                     ((uint16_t)audio_codec_data[11] << 8))
        : 0;

    if (copy_indexed_stream(video_data, video_size, video_index,
                            video_count, ML_LOCAL_TEST_VIDEO,
                            &test->video_data, &test->video_packets) != 0)
        return -7;
    test->video_size = video_size;
    test->video_count = video_count;
    if (copy_indexed_stream(audio_data, audio_size, audio_index,
                            audio_count, ML_LOCAL_TEST_AUDIO,
                            &test->audio_data, &test->audio_packets) != 0)
        return -8;
    test->audio_size = audio_size;
    test->audio_count = audio_count;

    if (parse_video_description(test->video_data, test->video_size,
                                test->video_packets, test->video_count,
                                &test->video) != 0)
        return -9;

    origin = test->video_packets[0].pts_us;
    maximum_pts = origin;
    for (i = 0; i < test->video_count; ++i) {
        if (test->video_packets[i].pts_us < origin)
            origin = test->video_packets[i].pts_us;
        if (test->video_packets[i].pts_us > maximum_pts)
            maximum_pts = test->video_packets[i].pts_us;
    }
    for (i = 0; i < test->audio_count; ++i) {
        if (test->audio_packets[i].pts_us < origin)
            origin = test->audio_packets[i].pts_us;
        if (test->audio_packets[i].pts_us > maximum_pts)
            maximum_pts = test->audio_packets[i].pts_us;
    }
    if (origin < 0 && maximum_pts > INT64_MAX + origin) return -13;
    test->timestamp_origin_us = origin;

    if (audio_codec == 2) {
        test->audio_codec_data = (uint8_t *)malloc(audio_codec_data_size);
        if (!test->audio_codec_data) return -10;
        memcpy(test->audio_codec_data, audio_codec_data, audio_codec_data_size);
        test->audio_codec_data_size = audio_codec_data_size;
    }
    test->audio_codec = audio_codec;
    test->audio_channels = audio_channels;
    test->audio_sample_rate = audio_sample_rate;
    return 0;
}

int ml_local_esplus_test_start(
    const uint8_t *video_data, size_t video_size,
    const ml_local_esplus_packet_index *video_index, size_t video_count,
    const uint8_t *audio_data, size_t audio_size,
    const ml_local_esplus_packet_index *audio_index, size_t audio_count,
    int audio_codec, int audio_channels, int requested_output_channels,
    int audio_sample_rate, const uint8_t *audio_codec_data, size_t audio_codec_data_size,
    ml_audio_playback_mode audio_playback_mode, int optical_output_enabled,
    int legacy_mode_enabled, int game_mode_enabled,
    int audio_sync_enabled, int video_sync_enabled)
{
    int rc;
    pthread_mutex_lock(&g_test.control_mutex);
    if (g_test.worker_started) {
        if (!atomic_load_explicit(&g_test.worker_finished, memory_order_acquire)) {
            pthread_mutex_unlock(&g_test.control_mutex);
            return -1;
        }
        pthread_join(g_test.worker, NULL);
        g_test.worker_started = 0;
    }

    pthread_mutex_lock(&g_test.state_mutex);
    g_test.error[0] = '\0';
    g_test.ready_audio = 0;
    g_test.ready_video = 0;
    g_test.prepare_done = 0;
    g_test.prepare_success = 0;
    g_test.started = 0;
    g_test.prepared = 0;
    g_test.pending_audio_count = 0;
    g_test.bound = 0;
    g_test.player = NULL;
    g_test.video_submitted = 0;
    g_test.legacy_mode_enabled = legacy_mode_enabled != 0;
    g_test.game_mode_enabled = game_mode_enabled != 0;
    g_test.audio_sync_enabled = audio_sync_enabled != 0;
    g_test.video_sync_enabled = video_sync_enabled != 0;
    pthread_mutex_unlock(&g_test.state_mutex);
    atomic_store_explicit(&g_test.error_code, 0, memory_order_release);
    {
        unsigned generation = atomic_fetch_add_explicit(
            &g_test.generation, 1, memory_order_acq_rel) + 1;
        if (generation == 0)
            (void)atomic_fetch_add_explicit(&g_test.generation, 1, memory_order_acq_rel);
    }
    atomic_store_explicit(&g_test.stop_requested, 0, memory_order_release);
    atomic_store_explicit(&g_test.worker_finished, 0, memory_order_release);
    atomic_store_explicit(&g_test.state, LOCAL_ESPLUS_STARTING, memory_order_release);

    rc = validate_input(&g_test, video_data, video_size, video_index, video_count,
                        audio_data, audio_size, audio_index, audio_count,
                        audio_codec, audio_channels, requested_output_channels,
                        audio_sample_rate, audio_codec_data, audio_codec_data_size,
                        audio_playback_mode,
                        optical_output_enabled);
    if (rc != 0) {
        set_error(&g_test, "invalid_local_test_input", rc);
        cleanup_payloads(&g_test);
        atomic_store_explicit(&g_test.state, LOCAL_ESPLUS_FAILED, memory_order_release);
        atomic_store_explicit(&g_test.worker_finished, 1, memory_order_release);
        pthread_mutex_unlock(&g_test.control_mutex);
        return rc;
    }

    if (pthread_create(&g_test.worker, NULL, worker_main, &g_test) != 0) {
        set_error(&g_test, "local_worker_create_failed", -11);
        cleanup_payloads(&g_test);
        atomic_store_explicit(&g_test.state, LOCAL_ESPLUS_FAILED, memory_order_release);
        atomic_store_explicit(&g_test.worker_finished, 1, memory_order_release);
        pthread_mutex_unlock(&g_test.control_mutex);
        return -11;
    }
    g_test.worker_started = 1;
    pthread_mutex_unlock(&g_test.control_mutex);
    return 0;
}

void ml_local_esplus_test_stop(void)
{
    int state;
    pthread_mutex_lock(&g_test.control_mutex);
    state = atomic_load_explicit(&g_test.state, memory_order_acquire);
    if (state == LOCAL_ESPLUS_STARTING || state == LOCAL_ESPLUS_RUNNING ||
        state == LOCAL_ESPLUS_STOPPING) {
        atomic_store_explicit(&g_test.state, LOCAL_ESPLUS_STOPPING, memory_order_release);
        atomic_store_explicit(&g_test.stop_requested, 1, memory_order_release);
        pthread_mutex_lock(&g_test.feeder_mutex);
        if (__atomic_load_n(&g_test.feeder_initialized, __ATOMIC_ACQUIRE))
            (void)ml_local_test_feeder_stop(&g_test.feeder);
        pthread_mutex_unlock(&g_test.feeder_mutex);
        pthread_mutex_lock(&g_test.state_mutex);
        pthread_cond_broadcast(&g_test.state_changed);
        pthread_mutex_unlock(&g_test.state_mutex);
    }
    if (g_test.worker_started &&
        !pthread_equal(pthread_self(), g_test.worker)) {
        pthread_join(g_test.worker, NULL);
        g_test.worker_started = 0;
    }
    pthread_mutex_unlock(&g_test.control_mutex);
}

int ml_local_esplus_test_state(void)
{
    return atomic_load_explicit(&g_test.state, memory_order_acquire);
}

size_t ml_local_esplus_test_get_error(char *buffer, size_t capacity)
{
    size_t length;
    pthread_mutex_lock(&g_test.state_mutex);
    length = strlen(g_test.error);
    if (buffer && capacity > 0) {
        size_t copied = length < capacity - 1 ? length : capacity - 1;
        if (copied) memcpy(buffer, g_test.error, copied);
        buffer[copied] = '\0';
    }
    pthread_mutex_unlock(&g_test.state_mutex);
    return length;
}

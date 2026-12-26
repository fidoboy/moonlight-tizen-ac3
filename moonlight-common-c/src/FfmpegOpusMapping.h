#pragma once

#include <stdint.h>

/*
 * FFmpeg 9.0.2 libopusdec applies fixed Vorbis-order permutations to
 * OpusHead.mapping, including mapping family 255:
 *   6ch: {0, 2, 1, 5, 3, 4}; inverse {0, 2, 1, 4, 5, 3}
 *   8ch: {0, 2, 1, 7, 5, 6, 3, 4}; inverse {0, 2, 1, 6, 7, 4, 5, 3}
 * Pre-compose the incoming mapping with the inverse to preserve host order.
 *
 * Other channel counts are copied unchanged. Opus mapping value 255
 * (silent channel) is preserved; ordinary entries must reference an
 * existing coded channel.
 *
 * Returns 1 on success and 0 for invalid arguments or mapping values.
 */
static inline int MoonlightCompensateFfmpegOpusMapping(
    const uint8_t* incoming,
    uint8_t* compensated,
    int channels,
    int codedChannels)
{
    static const uint8_t inverseVorbis6[6] = {0, 2, 1, 4, 5, 3};
    static const uint8_t inverseVorbis8[8] = {0, 2, 1, 6, 7, 4, 5, 3};
    uint8_t original[8];
    int i;

    if (incoming == 0 || compensated == 0 ||
        channels <= 0 || channels > 8 ||
        codedChannels <= 0 || codedChannels > 255) {
        return 0;
    }

    for (i = 0; i < channels; ++i) {
        original[i] = incoming[i];
        if (original[i] != 255 && original[i] >= codedChannels) {
            return 0;
        }
    }

    if (channels == 6) {
        for (i = 0; i < 6; ++i) {
            compensated[i] = original[inverseVorbis6[i]];
        }
    } else if (channels == 8) {
        for (i = 0; i < 8; ++i) {
            compensated[i] = original[inverseVorbis8[i]];
        }
    } else {
        for (i = 0; i < channels; ++i) {
            compensated[i] = original[i];
        }
    }

    return 1;
}

/*
 * Inverse of MoonlightCompensateFfmpegOpusMapping. This reconstructs the
 * Moonlight input mapping from a mapping table already stored in OpusHead.
 * It allows fixture/container OpusHead data to enter the same tested FFmpeg
 * decoder path without applying the Vorbis permutation twice.
 */
static inline int MoonlightRestoreFfmpegOpusMapping(
    const uint8_t* compensated,
    uint8_t* incoming,
    int channels,
    int codedChannels)
{
    static const uint8_t inverseVorbis6[6] = {0, 2, 1, 4, 5, 3};
    static const uint8_t inverseVorbis8[8] = {0, 2, 1, 6, 7, 4, 5, 3};
    int i;

    if (compensated == 0 || incoming == 0 ||
        channels <= 0 || channels > 8 ||
        codedChannels <= 0 || codedChannels > 255) {
        return 0;
    }

    for (i = 0; i < channels; ++i) {
        if (compensated[i] != 255 && compensated[i] >= codedChannels) {
            return 0;
        }
    }

    if (channels == 6) {
        for (i = 0; i < 6; ++i) incoming[inverseVorbis6[i]] = compensated[i];
    } else if (channels == 8) {
        for (i = 0; i < 8; ++i) incoming[inverseVorbis8[i]] = compensated[i];
    } else {
        for (i = 0; i < channels; ++i) incoming[i] = compensated[i];
    }

    return 1;
}

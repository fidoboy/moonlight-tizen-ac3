#pragma once

#include <stdint.h>

/*
 * FFmpeg 9.0.2 libopusdec applies the fixed six-channel Vorbis offset
 * {0, 2, 1, 5, 3, 4} to OpusHead.mapping, including mapping family 255.
 * To preserve the mapping received from the host, pre-compose it with the
 * inverse permutation {0, 2, 1, 4, 5, 3}.
 *
 * This correction is deliberately limited to six-channel Opus. Other
 * channel counts are copied unchanged because their FFmpeg permutations
 * require separate validation. Opus mapping value 255 (silent channel) is
 * preserved; ordinary entries must reference an existing coded channel.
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
    } else {
        for (i = 0; i < channels; ++i) {
            compensated[i] = original[i];
        }
    }

    return 1;
}

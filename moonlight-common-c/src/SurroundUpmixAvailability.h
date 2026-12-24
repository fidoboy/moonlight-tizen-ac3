#pragma once

/*
 * The optional surround filter is available only while FFmpeg is converting
 * audio and both sides of that conversion are multichannel (5.1 or above).
 * Keep this policy shared by the WMP and EMSS backends.
 */
static inline int MoonlightIsSurroundUpmixAvailable(
    int ffmpegConversionActive,
    int inputChannels,
    int outputChannels)
{
    return ffmpegConversionActive != 0 &&
        inputChannels >= 6 &&
        outputChannels >= 6;
}

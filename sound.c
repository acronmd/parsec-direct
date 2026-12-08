#include "sound.h"
#include "frame.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <switch.h>

#define SLOT_COUNT 4
#define PREBUFFER 2
#define RATE 48000
#define CHANNELS 2
#define MAX_SAMPLES 5760
#define MAX_OPUS_BYTES 1275
#define BUFFER_BYTES 0x6000

static _Alignas(0x1000) int16_t buffers[SLOT_COUNT][BUFFER_BYTES / sizeof(int16_t)];
static int16_t decoded[MAX_SAMPLES * CHANNELS];
static struct {
    HwopusDecoder decoder;
    AudioOutBuffer output[SLOT_COUNT];
    bool busy[SLOT_COUNT];
    bool decoder_open;
    bool output_open;
    bool playing;
    bool disabled;
    unsigned queued;
    unsigned submitted;
    unsigned dropped;
    unsigned decode_errors;
} sound;

static bool open_sound(void)
{
    Result result = hwopusDecoderInitialize(&sound.decoder, RATE, CHANNELS);
    if (R_FAILED(result)) {
        frame_log("Audio hwopusDecoderInitialize failed: 0x%x", result);
        return false;
    }
    sound.decoder_open = true;
    result = audoutInitialize();
    if (R_FAILED(result)) {
        frame_log("Audio audoutInitialize failed: 0x%x", result);
        return false;
    }
    sound.output_open = true;
    if (audoutGetSampleRate() != RATE || audoutGetChannelCount() != CHANNELS) {
        frame_log("Unexpected audio output format: %u Hz, %u channels",
                  audoutGetSampleRate(), audoutGetChannelCount());
        return false;
    }
    for (unsigned i = 0; i < SLOT_COUNT; ++i) {
        sound.output[i].buffer = buffers[i];
        sound.output[i].buffer_size = BUFFER_BYTES;
    }
    frame_log("Stereo Opus audio opened at 48000 Hz");
    return true;
}

static bool reclaim(void)
{
    while (sound.queued) {
        AudioOutBuffer *released = NULL;
        u32 count = 0;
        Result result = audoutGetReleasedAudioOutBuffer(&released, &count);
        if (R_FAILED(result)) {
            frame_log("Audio audoutGetReleasedAudioOutBuffer failed: 0x%x", result);
            return false;
        }
        if (!count)
            break;
        bool found = false;
        for (unsigned i = 0; i < SLOT_COUNT; ++i) {
            if (released == &sound.output[i] && sound.busy[i]) {
                sound.busy[i] = false;
                --sound.queued;
                found = true;
                break;
            }
        }
        if (!found) {
            frame_log("Audio output released an unexpected buffer");
            return false;
        }
    }
    return true;
}

void sound_receive(const uint8_t *packet, size_t bytes, uint32_t expected_samples)
{
    if (sound.disabled || !bytes || bytes > MAX_OPUS_BYTES ||
        !expected_samples || expected_samples > MAX_SAMPLES)
        return;
    if (!sound.output_open && !open_sound()) {
        sound.disabled = true;
        return;
    }
    if (!reclaim()) {
        sound.disabled = true;
        return;
    }

    _Alignas(8) uint8_t input[sizeof(HwopusHeader) + MAX_OPUS_BYTES];
    HwopusHeader header = {
        .size = __builtin_bswap32((uint32_t)bytes), .final_range = 0,
    };
    memcpy(input, &header, sizeof(header));
    memcpy(input + sizeof(header), packet, bytes);
    s32 consumed = 0;
    s32 samples = 0;
    Result result = hwopusDecodeInterleaved(&sound.decoder, &consumed, &samples, input,
                                          sizeof(header) + bytes, decoded, sizeof(decoded));
    if (R_FAILED(result) || samples != (s32)expected_samples) {
        if (++sound.decode_errors == 1)
            frame_log("Audio decode error: 0x%x expected=%u decoded=%d", result,
                      expected_samples, samples);
        return;
    }

    unsigned slot = 0;
    while (slot < SLOT_COUNT && sound.busy[slot])
        ++slot;
    if (slot == SLOT_COUNT) {
        ++sound.dropped;
        return;
    }
    size_t size = (size_t)samples * CHANNELS * sizeof(int16_t);
    memcpy(buffers[slot], decoded, size);
    armDCacheFlush(buffers[slot], size);
    sound.output[slot].data_size = size;
    result = audoutAppendAudioOutBuffer(&sound.output[slot]);
    if (R_FAILED(result)) {
        frame_log("Audio audoutAppendAudioOutBuffer failed: 0x%x", result);
        sound.disabled = true;
        return;
    }
    sound.busy[slot] = true;
    ++sound.queued;
    ++sound.submitted;
    if (!sound.playing && sound.queued >= PREBUFFER) {
        result = audoutStartAudioOut();
        if (R_FAILED(result)) {
            frame_log("Audio audoutStartAudioOut failed: 0x%x", result);
            sound.disabled = true;
            return;
        }
        sound.playing = true;
        frame_log("Stereo audio playing");
    }
}

void sound_close(void)
{
    if (sound.output_open) {
        if (sound.playing)
            audoutStopAudioOut();
        audoutExit();
        frame_log("Audio submitted=%u dropped=%u decode_errors=%u",
                  sound.submitted, sound.dropped, sound.decode_errors);
    }
    if (sound.decoder_open)
        hwopusDecoderExit(&sound.decoder);
    memset(&sound, 0, sizeof(sound));
}

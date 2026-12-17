// Glue between the USB audio endpoints (ISR context) and the RTP tasks.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

void audio_bridge_init(uint32_t mic_jitter_ms);
void audio_bridge_set_mic_jitter_ms(uint32_t ms);

// --- Called by the UAC1 driver ---------------------------------------------
// Raw S16LE stereo bytes received from the host on the speaker endpoint (ISR).
void audio_bridge_spk_rx_isr(const uint8_t *data, uint32_t len);
// Produce `frames` mono S16LE samples for the mic IN endpoint (ISR).
void audio_bridge_mic_fill_isr(int16_t *out, uint32_t frames);
void audio_bridge_spk_set_active(bool active);
void audio_bridge_mic_set_active(bool active);
// Volume in 1/256 dB (UAC1 encoding)
void audio_bridge_set_spk_volume(int16_t vol, bool mute);
void audio_bridge_set_mic_volume(int16_t vol, bool mute);

// --- Called by the RTP tasks -------------------------------------------------
// Block up to `timeout` for exactly `frames` stereo frames (any size up to ~90 ms) of speaker audio,
// already volume-scaled, host-endian interleaved int16. Returns frames read
// (0 on timeout; partial data is discarded on a stream gap).
size_t audio_bridge_spk_read(int16_t *buf, size_t frames, TickType_t timeout);
bool audio_bridge_spk_active(void);

// Push mono host-endian samples received over RTP into the mic jitter buffer.
void audio_bridge_mic_push(const int16_t *samples, uint32_t n);
void audio_bridge_mic_push_silence(uint32_t n);
bool audio_bridge_mic_active(void);

typedef struct {
    uint32_t spk_bytes_in;      // bytes received from USB host
    uint32_t spk_overflows;     // bytes dropped, net task too slow
    uint32_t mic_level;         // samples queued in jitter buffer
    uint32_t mic_underruns;
    uint32_t mic_overflows;
    int32_t  mic_ratio_ppm;     // current drift correction
    uint32_t mic_target;        // jitter target, samples
    int16_t  spk_vol, mic_vol;  // host volume, 1/256 dB
    bool     spk_mute, mic_mute;
} audio_bridge_stats_t;
void audio_bridge_get_stats(audio_bridge_stats_t *out);

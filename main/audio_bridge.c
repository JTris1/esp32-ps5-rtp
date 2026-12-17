// Audio plumbing between USB (ISR context) and the network tasks.
//
// Speaker path: USB ISR -> FreeRTOS stream buffer -> RTP TX task.
//   The USB host clock paces the RTP stream, and PipeWire's rtp-source
//   adapts its rate to it.
//
// Mic path: RTP RX task -> lock-free SPSC ring -> USB ISR.
//   The PipeWire sender runs on the PC's clock, not the USB clock, so the
//   ISR reads the ring with a fractional (linear-interpolating) step that a
//   slow P-controller nudges by up to +-0.5 % to hold the ring at its target
//   fill. Underruns re-prime the buffer, and excess latency is trimmed.
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "audio_bridge.h"
#include "uac1.h"

static const char *TAG = "bridge";

// ---------------------------------------------------------------------------
// Speaker
// ---------------------------------------------------------------------------
#define SPK_FRAME_BYTES     (UAC_SPK_CHANNELS * UAC_BYTES_PER_SAMPLE)
#define SPK_SB_BYTES        (UAC_SPK_EP_SIZE * 100)           // 100 ms of slack

static StreamBufferHandle_t s_spk_sb;
static volatile bool s_spk_active;
static volatile int32_t s_spk_gain_q15 = 32768;
static volatile uint32_t s_spk_bytes_in;
static volatile uint32_t s_spk_overflows;
static size_t s_spk_trigger;
static volatile int16_t s_spk_vol, s_mic_vol;
static volatile bool s_spk_mute, s_mic_mute;

// ---------------------------------------------------------------------------
// Mic jitter buffer
// ---------------------------------------------------------------------------
// Sized so the largest jitter target (200 ms) still has 3x headroom for bursts.
#define MIC_RB_BITS         15
#define MIC_RB_SIZE         (1u << MIC_RB_BITS)               // 32768 samples = 682 ms
#define MIC_RB_MASK         (MIC_RB_SIZE - 1)
_Static_assert(200 * UAC_FRAMES_PER_MS * 3 + 960 < MIC_RB_SIZE, "mic ring too small");
#define MIC_MAX_ADJ_Q16     328                               // 0.5 % of 65536

static int16_t s_mic_rb[MIC_RB_SIZE];
static uint32_t s_mic_wr;           // written by producer only
static uint32_t s_mic_rd;           // written by consumer (ISR) only
static volatile bool s_mic_active;
static volatile bool s_mic_reset_req;
static volatile int32_t s_mic_gain_q15 = 32768;
static volatile uint32_t s_mic_underruns, s_mic_overflows;
static volatile int32_t s_mic_adj_q16;
static volatile uint32_t s_mic_target = 30 * UAC_FRAMES_PER_MS;   // samples

// consumer-private state
static bool s_mic_primed;
static uint32_t s_mic_frac;         // Q16 fractional read position
static int32_t s_mic_level_f;       // filtered fill level, Q8

static inline int16_t sat16(int32_t v)
{
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

static int32_t db256_to_q15(int16_t vol, bool mute)
{
    if (mute) {
        return 0;
    }
    float g = powf(10.0f, (vol / 256.0f) / 20.0f);
    return (int32_t) lrintf(g * 32768.0f);
}

void audio_bridge_init(uint32_t mic_jitter_ms)
{
    s_spk_trigger = UAC_SPK_EP_SIZE;
    s_spk_sb = xStreamBufferCreate(SPK_SB_BYTES, s_spk_trigger);
    configASSERT(s_spk_sb);
    audio_bridge_set_mic_jitter_ms(mic_jitter_ms);
}

void audio_bridge_set_mic_jitter_ms(uint32_t ms)
{
    if (ms < 5) ms = 5;
    if (ms > 200) ms = 200;
    uint32_t target = ms * UAC_FRAMES_PER_MS;
    if (target != s_mic_target) {
        s_mic_target = target;
        s_mic_reset_req = true;   // re-prime at the new depth instead of drifting there
        ESP_LOGI(TAG, "mic jitter target %lu ms", (unsigned long) ms);
    }
}

void audio_bridge_set_spk_volume(int16_t vol, bool mute)
{
    s_spk_vol = vol;
    s_spk_mute = mute;
    s_spk_gain_q15 = db256_to_q15(vol, mute);
}

void audio_bridge_set_mic_volume(int16_t vol, bool mute)
{
    s_mic_vol = vol;
    s_mic_mute = mute;
    s_mic_gain_q15 = db256_to_q15(vol, mute);
}

// ---------------------------------------------------------------------------
// Speaker
// ---------------------------------------------------------------------------
void audio_bridge_spk_set_active(bool active)
{
    s_spk_active = active;
}

bool audio_bridge_spk_active(void)
{
    return s_spk_active;
}

void audio_bridge_spk_rx_isr(const uint8_t *data, uint32_t len)
{
    BaseType_t woken = pdFALSE;
    size_t sent;
    s_spk_bytes_in += len;
    // Drop whole packets only: a partial write would misalign the stereo frames.
    if (xStreamBufferSpacesAvailable(s_spk_sb) < len) {
        s_spk_overflows += len;
        return;
    }
    if (xPortInIsrContext()) {
        sent = xStreamBufferSendFromISR(s_spk_sb, data, len, &woken);
    } else {
        sent = xStreamBufferSend(s_spk_sb, data, len, 0);
    }
    if (sent < len) {
        s_spk_overflows += len - sent;
    }
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

size_t audio_bridge_spk_read(int16_t *buf, size_t frames, TickType_t timeout)
{
    const size_t want = frames * SPK_FRAME_BYTES;
    configASSERT(want > 0 && want < SPK_SB_BYTES);
    if (want != s_spk_trigger) {          // packet time changed at runtime
        xStreamBufferSetTriggerLevel(s_spk_sb, want);
        s_spk_trigger = want;
    }
    uint8_t *dst = (uint8_t *) buf;
    size_t got = 0;

    while (got < want) {
        size_t n = xStreamBufferReceive(s_spk_sb, dst + got, want - got, timeout);
        if (n == 0) {
            return 0;   // stream gap: drop the partial packet
        }
        got += n;
    }

    const int32_t g = s_spk_gain_q15;
    const size_t n = frames * UAC_SPK_CHANNELS;
    if (g != 32768) {
        for (size_t i = 0; i < n; i++) {
            buf[i] = sat16(((int32_t) buf[i] * g) >> 15);
        }
    }
    return frames;
}

// ---------------------------------------------------------------------------
// Mic
// ---------------------------------------------------------------------------
void audio_bridge_mic_set_active(bool active)
{
    if (active) {
        s_mic_reset_req = true;
    }
    s_mic_active = active;
}

bool audio_bridge_mic_active(void)
{
    return s_mic_active;
}

static void mic_write(const int16_t *samples, uint32_t n)
{
    if (!s_mic_active) {
        return;   // host isn't recording, so don't queue stale audio
    }
    uint32_t wr = s_mic_wr;
    uint32_t rd = __atomic_load_n(&s_mic_rd, __ATOMIC_ACQUIRE);
    uint32_t free_space = MIC_RB_SIZE - 1 - (wr - rd);
    if (free_space > MIC_RB_SIZE) {
        free_space = 0;
    }
    if (n > free_space) {
        s_mic_overflows += n - free_space;
        n = free_space;
    }
    for (uint32_t i = 0; i < n; i++) {
        s_mic_rb[(wr + i) & MIC_RB_MASK] = samples ? samples[i] : 0;
    }
    __atomic_store_n(&s_mic_wr, wr + n, __ATOMIC_RELEASE);
}

void audio_bridge_mic_push(const int16_t *samples, uint32_t n)
{
    mic_write(samples, n);
}

void audio_bridge_mic_push_silence(uint32_t n)
{
    mic_write(NULL, n);
}

void audio_bridge_mic_fill_isr(int16_t *out, uint32_t frames)
{
    uint32_t wr = __atomic_load_n(&s_mic_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = s_mic_rd;

    if (s_mic_reset_req) {
        s_mic_reset_req = false;
        rd = wr;
        s_mic_primed = false;
    }

    const uint32_t target = s_mic_target;
    const uint32_t max_latency = target * 3 + 960;
    uint32_t level = wr - rd;
    if (level > MIC_RB_SIZE) {          // should never happen; resync
        rd = wr;
        level = 0;
        s_mic_primed = false;
    }

    if (!s_mic_primed) {
        if (level < target) {
            goto silence;
        }
        s_mic_primed = true;
        s_mic_frac = 0;
        s_mic_level_f = (int32_t)(level << 8);
    }

    if (level < frames + 3) {
        s_mic_underruns++;
        s_mic_primed = false;
        goto silence;
    }

    if (level > max_latency) {      // e.g. a burst after a Wi-Fi stall
        rd = wr - target;
        level = target;
        s_mic_level_f = (int32_t)(level << 8);
        s_mic_overflows++;
    }

    // Low-pass the fill level (packets arrive in bursts) and steer the step.
    // ~1 s time constant: averages out the per-packet sawtooth and Wi-Fi jitter.
    s_mic_level_f += (((int32_t)(level << 8)) - s_mic_level_f) >> 10;
    int32_t err = (s_mic_level_f >> 8) - (int32_t) target;
    int32_t adj = err * MIC_MAX_ADJ_Q16 / (int32_t)(target / 2 + 1);
    if (adj > MIC_MAX_ADJ_Q16) {
        adj = MIC_MAX_ADJ_Q16;
    } else if (adj < -MIC_MAX_ADJ_Q16) {
        adj = -MIC_MAX_ADJ_Q16;
    }
    s_mic_adj_q16 = adj;
    const uint32_t step = 65536u + (uint32_t) adj;
    const int32_t g = s_mic_gain_q15;

    uint32_t frac = s_mic_frac;
    for (uint32_t i = 0; i < frames; i++) {
        int32_t s0 = s_mic_rb[rd & MIC_RB_MASK];
        int32_t s1 = s_mic_rb[(rd + 1) & MIC_RB_MASK];
        int32_t v = s0 + (((s1 - s0) * (int32_t) frac) >> 16);
        out[i] = sat16((v * g) >> 15);
        frac += step;
        rd += frac >> 16;
        frac &= 0xFFFF;
    }
    s_mic_frac = frac;
    __atomic_store_n(&s_mic_rd, rd, __ATOMIC_RELEASE);
    return;

silence:
    __atomic_store_n(&s_mic_rd, rd, __ATOMIC_RELEASE);
    memset(out, 0, frames * sizeof(int16_t));
}

void audio_bridge_get_stats(audio_bridge_stats_t *out)
{
    out->spk_bytes_in = s_spk_bytes_in;
    out->spk_overflows = s_spk_overflows;
    out->mic_level = __atomic_load_n(&s_mic_wr, __ATOMIC_ACQUIRE) -
                     __atomic_load_n(&s_mic_rd, __ATOMIC_ACQUIRE);
    out->mic_underruns = s_mic_underruns;
    out->mic_overflows = s_mic_overflows;
    out->mic_ratio_ppm = (int32_t)((int64_t) s_mic_adj_q16 * 1000000 / 65536);
    out->mic_target = s_mic_target;
    out->spk_vol = s_spk_vol;
    out->spk_mute = s_spk_mute;
    out->mic_vol = s_mic_vol;
    out->mic_mute = s_mic_mute;
}

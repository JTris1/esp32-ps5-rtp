#pragma once
#include <stdint.h>

typedef struct {
    uint32_t spk_tx_packets;
    uint32_t spk_tx_errors;          // sendto failed (Wi-Fi TX queue full / no route)
    uint32_t mic_rx_packets;
    uint32_t mic_lost_samples;       // gaps concealed with silence
    uint32_t mic_late_packets;       // duplicate / reordered, dropped
    uint32_t mic_bad_packets;        // not RTP / malformed
    uint32_t mic_last_packet_frames; // samples per incoming packet (shows sender ptime)
} rtp_stats_t;

// Start the RTP speaker sender, mic receiver and SAP announcer tasks.
void rtp_start(void);
void rtp_get_stats(rtp_stats_t *out);

// RTP/SAP networking, wire-compatible with PipeWire's module-rtp-source,
// module-rtp-sink and module-rtp-sap (L16 = S16BE, 48 kHz, PT 127 by default).
// All parameters come from settings.c and are re-read when they change.
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "audio_bridge.h"
#include "rtp.h"
#include "settings.h"
#include "uac1.h"
#include "wifi.h"

static const char *TAG = "rtp";

#define RTP_HDR_LEN         12
#define SPK_MAX_FRAMES      (SPK_PTIME_MAX_MS * UAC_FRAMES_PER_MS)
#define RX_BUF_LEN          1600
#define DSCP_EF_TOS         0xB8   // Expedited Forwarding -> Wi-Fi WMM voice queue

static uint32_t s_spk_ssrc;
static rtp_stats_t s_st;

static inline uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static inline void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = v >> 8;
    p[1] = v & 0xFF;
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

static bool is_multicast(in_addr_t a_net)
{
    return IN_MULTICAST(ntohl(a_net));
}

// ---------------------------------------------------------------------------
// Speaker: USB -> RTP
// ---------------------------------------------------------------------------
static void spk_tx_task(void *arg)
{
    static int16_t samples[SPK_MAX_FRAMES * UAC_SPK_CHANNELS];
    static uint8_t pkt[RTP_HDR_LEN + SPK_MAX_FRAMES * UAC_SPK_CHANNELS * UAC_BYTES_PER_SAMPLE];

    wifi_wait_connected(portMAX_DELAY);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    configASSERT(sock >= 0);
    int tos = DSCP_EF_TOS;
    setsockopt(sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
    uint8_t ttl = 1, loop = 0;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    uint16_t seq = esp_random() & 0xFFFF;
    uint32_t ts = esp_random();
    bool marker = true;
    bool streaming = false;
    int64_t last_us = 0;

    uint32_t gen = settings_generation() - 1;   // force initial load
    struct sockaddr_in dst = { .sin_family = AF_INET };
    uint32_t frames = 0;
    uint8_t pt = 127;

    for (;;) {
        uint32_t g = settings_generation();
        if (g != gen) {
            gen = g;
            bridge_settings_t cfg;
            settings_get(&cfg);
            dst.sin_port = htons(cfg.spk_dest_port);
            dst.sin_addr.s_addr = inet_addr(cfg.spk_dest_ip);
            frames = (uint32_t) cfg.spk_ptime_ms * UAC_FRAMES_PER_MS;
            pt = cfg.spk_payload_type & 0x7F;
            marker = true;
            ESP_LOGI(TAG, "speaker RTP -> %s:%u (%s), %u ms/packet, PT %u", cfg.spk_dest_ip,
                     cfg.spk_dest_port, is_multicast(dst.sin_addr.s_addr) ? "multicast" : "unicast",
                     cfg.spk_ptime_ms, pt);
        }

        size_t n = audio_bridge_spk_read(samples, frames, pdMS_TO_TICKS(50));
        int64_t now = esp_timer_get_time();
        if (n == 0) {
            if (streaming) {
                ESP_LOGI(TAG, "speaker stream idle");
            }
            streaming = false;
            continue;
        }
        if (!streaming) {
            // Advance the timestamp by the real time that passed during the
            // gap so the receiver's clock recovery sees a consistent timeline.
            if (last_us) {
                int64_t gap = (now - last_us) * UAC_SAMPLE_RATE / 1000000 - (int64_t) frames;
                if (gap > 0) {
                    ts += (uint32_t) gap;
                }
            }
            marker = true;
            streaming = true;
            ESP_LOGI(TAG, "speaker stream started");
        }
        last_us = now;

        pkt[0] = 0x80;                                   // V=2
        pkt[1] = (marker ? 0x80 : 0) | pt;
        wr_be16(&pkt[2], seq);
        wr_be32(&pkt[4], ts);
        wr_be32(&pkt[8], s_spk_ssrc);
        uint8_t *pl = &pkt[RTP_HDR_LEN];
        for (size_t i = 0; i < frames * UAC_SPK_CHANNELS; i++) {
            wr_be16(&pl[i * 2], (uint16_t) samples[i]);  // L16 is big-endian
        }
        size_t len = RTP_HDR_LEN + frames * UAC_SPK_CHANNELS * UAC_BYTES_PER_SAMPLE;
        if (sendto(sock, pkt, len, 0, (struct sockaddr *) &dst, sizeof(dst)) == (int) len) {
            s_st.spk_tx_packets++;
        } else {
            s_st.spk_tx_errors++;
        }

        marker = false;
        seq++;
        ts += frames;
    }
}

// ---------------------------------------------------------------------------
// Mic: RTP -> USB
// ---------------------------------------------------------------------------
static int mic_open_socket(const bridge_settings_t *cfg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_port = htons(cfg->mic_listen_port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *) &local, sizeof(local)) != 0) {
        ESP_LOGE(TAG, "bind to port %u failed", cfg->mic_listen_port);
        close(sock);
        return -1;
    }
    if (cfg->mic_group[0]) {
        struct ip_mreq mreq = {
            .imr_multiaddr.s_addr = inet_addr(cfg->mic_group),
            .imr_interface.s_addr = htonl(INADDR_ANY),
        };
        if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
            ESP_LOGE(TAG, "failed to join multicast group %s", cfg->mic_group);
        }
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(TAG, "mic RTP <- udp port %u%s%s, %u ch S16BE 48 kHz, jitter %u ms",
             cfg->mic_listen_port, cfg->mic_group[0] ? " group " : "", cfg->mic_group,
             cfg->mic_channels, cfg->mic_jitter_ms);
    return sock;
}

static void mic_rx_task(void *arg)
{
    static uint8_t buf[RX_BUF_LEN];
    static int16_t samples[RX_BUF_LEN / 2];

    wifi_wait_connected(portMAX_DELAY);

    int sock = -1;
    uint32_t gen = settings_generation() - 1;
    bridge_settings_t cfg = { 0 };
    bool have_last = false;
    bool receiving = false;
    uint32_t last_ssrc = 0, expected_ts = 0;

    for (;;) {
        uint32_t g = settings_generation();
        if (g != gen) {
            gen = g;
            bridge_settings_t n;
            settings_get(&n);
            audio_bridge_set_mic_jitter_ms(n.mic_jitter_ms);
            bool reopen = sock < 0 || n.mic_listen_port != cfg.mic_listen_port ||
                          strcmp(n.mic_group, cfg.mic_group) != 0;
            cfg = n;
            if (reopen) {
                if (sock >= 0) {
                    close(sock);
                }
                sock = mic_open_socket(&cfg);
                have_last = false;
            }
        }
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            gen--;    // retry opening
            continue;
        }

        int len = recv(sock, buf, sizeof(buf), 0);
        if (len < 0) {
            if (receiving) {
                ESP_LOGI(TAG, "mic stream idle");
            }
            receiving = false;
            have_last = false;
            continue;
        }
        if (len < RTP_HDR_LEN || (buf[0] >> 6) != 2) {
            s_st.mic_bad_packets++;
            continue;
        }
        int off = RTP_HDR_LEN + 4 * (buf[0] & 0x0F);    // CSRCs
        int end = len;
        if (buf[0] & 0x10) {                            // header extension
            if (off + 4 > len) {
                s_st.mic_bad_packets++;
                continue;
            }
            off += 4 + 4 * rd_be16(&buf[off + 2]);
        }
        if (buf[0] & 0x20) {                            // padding
            end -= buf[len - 1];
        }
        if (off >= end) {
            s_st.mic_bad_packets++;
            continue;
        }

        const uint32_t ch = cfg.mic_channels;
        uint32_t ts = rd_be32(&buf[4]);
        uint32_t ssrc = rd_be32(&buf[8]);
        uint32_t frames = (uint32_t)(end - off) / (2 * ch);
        if (frames == 0) {
            s_st.mic_bad_packets++;
            continue;
        }
        s_st.mic_rx_packets++;
        if (!receiving) {
            ESP_LOGI(TAG, "mic stream from ssrc %08lx", (unsigned long) ssrc);
            receiving = true;
        }

        if (!have_last || ssrc != last_ssrc) {
            have_last = false;
            last_ssrc = ssrc;
        } else {
            int32_t d = (int32_t)(ts - expected_ts);
            if (d < 0 && d > -UAC_SAMPLE_RATE) {
                s_st.mic_late_packets++;                // duplicate / late packet
                continue;
            }
            if (d > 0 && d <= UAC_SAMPLE_RATE / 10) {
                s_st.mic_lost_samples += (uint32_t) d;
                audio_bridge_mic_push_silence((uint32_t) d);   // conceal a loss
            }
            // larger jumps: sender restarted, just resync
        }

        const uint8_t *pl = &buf[off];
        if (ch == 1) {
            for (uint32_t i = 0; i < frames; i++) {
                samples[i] = (int16_t) rd_be16(&pl[i * 2]);
            }
        } else {
            for (uint32_t i = 0; i < frames; i++) {
                int32_t l = (int16_t) rd_be16(&pl[i * 4]);
                int32_t r = (int16_t) rd_be16(&pl[i * 4 + 2]);
                samples[i] = (int16_t)((l + r) / 2);
            }
        }
        audio_bridge_mic_push(samples, frames);
        s_st.mic_last_packet_frames = frames;
        expected_ts = ts + frames;
        have_last = true;
    }
}

// ---------------------------------------------------------------------------
// SAP announcer, so PipeWire's module-rtp-sap can discover the speaker stream
// ---------------------------------------------------------------------------
static void sap_task(void *arg)
{
    static uint8_t pkt[512];
    static const char mime[] = "application/sdp";

    wifi_wait_connected(portMAX_DELAY);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    configASSERT(sock >= 0);
    uint8_t ttl = 1;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    uint16_t msg_hash = esp_random() & 0xFFFF;
    uint32_t last_ip = 0, last_gen = settings_generation();

    for (;;) {
        bridge_settings_t cfg;
        settings_get(&cfg);
        uint32_t ip = wifi_get_ip();
        uint32_t g = settings_generation();
        if (ip && cfg.sap_enable) {
            if (ip != last_ip || g != last_gen) {
                msg_hash++;   // the session description changed
                last_ip = ip;
                last_gen = g;
            }
            char ipstr[16];
            inet_ntoa_r(*(struct in_addr *) &ip, ipstr, sizeof(ipstr));

            size_t h = 0;
            pkt[h++] = 0x20;                 // V=1, IPv4, announce, no auth/enc/compress
            pkt[h++] = 0;                    // auth len
            pkt[h++] = msg_hash >> 8;
            pkt[h++] = msg_hash & 0xFF;
            memcpy(&pkt[h], &ip, 4);         // originating source (network order)
            h += 4;
            memcpy(&pkt[h], mime, sizeof(mime));   // includes the NUL
            h += sizeof(mime);

            int n = snprintf((char *) &pkt[h], sizeof(pkt) - h,
                             "v=0\r\n"
                             "o=- %lu 0 IN IP4 %s\r\n"
                             "s=%s\r\n"
                             "c=IN IP4 %s\r\n"
                             "t=0 0\r\n"
                             "a=recvonly\r\n"
                             "m=audio %u RTP/AVP %u\r\n"
                             "a=rtpmap:%u L16/%d/%d\r\n"
                             "a=ptime:%u\r\n",
                             (unsigned long) s_spk_ssrc, ipstr, cfg.session_name,
                             cfg.spk_dest_ip, cfg.spk_dest_port, cfg.spk_payload_type,
                             cfg.spk_payload_type, UAC_SAMPLE_RATE, UAC_SPK_CHANNELS,
                             cfg.spk_ptime_ms);
            struct sockaddr_in dst = {
                .sin_family = AF_INET,
                .sin_port = htons(cfg.sap_port),
                .sin_addr.s_addr = inet_addr(cfg.sap_ip),
            };
            if (n > 0 && h + n < sizeof(pkt)) {
                sendto(sock, pkt, h + n, 0, (struct sockaddr *) &dst, sizeof(dst));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void rtp_get_stats(rtp_stats_t *out)
{
    *out = s_st;
}

void rtp_start(void)
{
    s_spk_ssrc = esp_random();
    xTaskCreatePinnedToCore(spk_tx_task, "rtp_tx", 4096, NULL, 18, NULL, 0);
    xTaskCreatePinnedToCore(mic_rx_task, "rtp_rx", 4096, NULL, 18, NULL, 0);
    xTaskCreatePinnedToCore(sap_task, "sap", 4096, NULL, 5, NULL, 0);
}

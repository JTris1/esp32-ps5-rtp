// Runtime-tunable settings, persisted in NVS. Defaults come from menuconfig.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    // Speaker RTP (PS5 -> PipeWire)
    char     spk_dest_ip[16];
    uint16_t spk_dest_port;
    uint8_t  spk_ptime_ms;       // 1..6
    uint8_t  spk_payload_type;   // 96..127
    // SAP announcements
    bool     sap_enable;
    char     sap_ip[16];
    uint16_t sap_port;
    char     session_name[48];
    // Mic RTP (PipeWire -> PS5)
    uint16_t mic_listen_port;
    char     mic_group[16];      // "" = unicast only
    uint8_t  mic_channels;       // 1..2
    uint16_t mic_jitter_ms;      // 5..200
    // USB (applied on reboot)
    bool     usb_headset;        // terminal types: headset vs speaker+mic
} bridge_settings_t;

#define SPK_PTIME_MAX_MS     6
#define MIC_JITTER_MAX_MS    200

void settings_init(void);
// Copy of the current settings (thread safe).
void settings_get(bridge_settings_t *out);
// Bumped every time settings change; tasks poll it cheaply.
uint32_t settings_generation(void);
// Validate, apply and persist. On error `err_msg` names the bad field.
// `*reboot_needed` is set if a changed field only takes effect after reboot.
esp_err_t settings_update(const bridge_settings_t *s, const char **err_msg, bool *reboot_needed);
esp_err_t settings_reset_defaults(void);
// Settings the device booted with (USB descriptors are fixed at boot).
bool settings_boot_usb_headset(void);

// ESP32-S3 USB Audio Class 1.0 headset for the PS5, bridged to PipeWire over RTP.
//
//   PS5 --USB iso OUT (48k/16/2ch)--> ESP32 --RTP L16--> PipeWire rtp-source
//   PS5 <--USB iso IN (48k/16/1ch)--- ESP32 <--RTP L16-- PipeWire rtp-sink
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "mdns.h"
#include "sdkconfig.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "audio_bridge.h"
#include "rtp.h"
#include "settings.h"
#include "uac1.h"
#include "web.h"
#include "wifi.h"

static const char *TAG = "main";

static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        ESP_LOGI(TAG, "USB configured by host");
        break;
    case TINYUSB_EVENT_DETACHED:
        ESP_LOGI(TAG, "USB detached");
        audio_bridge_spk_set_active(false);
        audio_bridge_mic_set_active(false);
        break;
    default:
        break;
    }
}

static void stats_task(void *arg)
{
    audio_bridge_stats_t prev = { 0 }, st;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        audio_bridge_get_stats(&st);
        ESP_LOGI(TAG, "spk %s %lu B/s ovf %lu | mic %s lvl %lu und %lu ovf %lu drift %ld ppm",
                 audio_bridge_spk_active() ? "on" : "off",
                 (unsigned long)((st.spk_bytes_in - prev.spk_bytes_in) / 10),
                 (unsigned long)(st.spk_overflows - prev.spk_overflows),
                 audio_bridge_mic_active() ? "on" : "off",
                 (unsigned long) st.mic_level,
                 (unsigned long)(st.mic_underruns - prev.mic_underruns),
                 (unsigned long)(st.mic_overflows - prev.mic_overflows),
                 (long) st.mic_ratio_ppm);
        prev = st;
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    settings_init();
    bridge_settings_t cfg;
    settings_get(&cfg);
    audio_bridge_init(cfg.mic_jitter_ms);
    uac1_descriptors_set_headset(cfg.usb_headset);

    // Bring USB up first so the PS5 enumerates without waiting on Wi-Fi.
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_event_cb);
    tusb_cfg.descriptor.device = &uac1_device_descriptor;
    tusb_cfg.descriptor.full_speed_config = uac1_config_descriptor;
    tusb_cfg.descriptor.string = uac1_string_descriptors;
    tusb_cfg.descriptor.string_count = uac1_string_descriptor_count;
    tusb_cfg.task.priority = 20;
    tusb_cfg.task.xCoreID = 1;     // USB ISR + task on core 1, Wi-Fi on core 0
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    ESP_LOGI(TAG, "USB UAC1 device started");

    wifi_start();
    rtp_start();

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(CONFIG_BRIDGE_HOSTNAME);
        mdns_instance_name_set("PS5 Audio Bridge");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        ESP_LOGI(TAG, "web UI: http://%s.local/", CONFIG_BRIDGE_HOSTNAME);
    }
    web_start();
    xTaskCreatePinnedToCore(stats_task, "stats", 3072, NULL, 2, NULL, 0);
}

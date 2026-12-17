// Small status/tuning web UI.
//
// Runs at low priority on core 1 (the USB core). Audio is unaffected: USB
// audio lives in the USB interrupt, and the RTP tasks on core 0 run at a
// higher priority than anything here. Each page poll is ~1 KB of JSON.
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "cJSON.h"
#include "lwip/inet.h"
#include "tusb.h"
#include "audio_bridge.h"
#include "rtp.h"
#include "settings.h"
#include "uac1.h"
#include "web.h"
#include "wifi.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

// ---------------------------------------------------------------------------
// CPU load per core, sampled once a second from the idle tasks' run time
// ---------------------------------------------------------------------------
static volatile uint8_t s_cpu_load[2];

static void cpu_sampler_task(void *arg)
{
    uint32_t prev_idle[2] = { 0 };
    int64_t prev_t = esp_timer_get_time();
    for (int c = 0; c < 2; c++) {
        prev_idle[c] = ulTaskGetIdleRunTimeCounterForCore(c);
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        int64_t t = esp_timer_get_time();
        uint32_t dt = (uint32_t)(t - prev_t);
        prev_t = t;
        for (int c = 0; c < 2; c++) {
            uint32_t idle = ulTaskGetIdleRunTimeCounterForCore(c);
            uint32_t d = idle - prev_idle[c];
            prev_idle[c] = idle;
            uint32_t pct = dt ? (uint32_t)((uint64_t) d * 100 / dt) : 100;
            s_cpu_load[c] = pct >= 100 ? 0 : (uint8_t)(100 - pct);
        }
    }
}

// ---------------------------------------------------------------------------
static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status)
{
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        return httpd_resp_send_500(req);
    }
    if (status) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    cJSON_free(txt);
    return err;
}

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t stats_get(httpd_req_t *req)
{
    audio_bridge_stats_t ab;
    rtp_stats_t rs;
    audio_bridge_get_stats(&ab);
    rtp_get_stats(&rs);
    bridge_settings_t cfg;
    settings_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime", (double)(esp_timer_get_time() / 1000000));

    cJSON *sys = cJSON_AddObjectToObject(root, "sys");
    uint32_t ip = wifi_get_ip();
    char ipstr[16] = "";
    if (ip) {
        inet_ntoa_r(*(struct in_addr *) &ip, ipstr, sizeof(ipstr));
    }
    cJSON_AddStringToObject(sys, "ip", ipstr);
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddNumberToObject(sys, "rssi", ap.rssi);
        cJSON_AddNumberToObject(sys, "channel", ap.primary);
    }
    cJSON_AddNumberToObject(sys, "heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(sys, "heap_min", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(sys, "cpu0", s_cpu_load[0]);
    cJSON_AddNumberToObject(sys, "cpu1", s_cpu_load[1]);
    cJSON_AddBoolToObject(sys, "reboot_pending", cfg.usb_headset != settings_boot_usb_headset());

    cJSON *usb = cJSON_AddObjectToObject(root, "usb");
    cJSON_AddBoolToObject(usb, "mounted", tud_mounted());
    cJSON_AddBoolToObject(usb, "headset", settings_boot_usb_headset());
    cJSON_AddBoolToObject(usb, "spk_active", audio_bridge_spk_active());
    cJSON_AddBoolToObject(usb, "mic_active", audio_bridge_mic_active());
    cJSON_AddNumberToObject(usb, "spk_vol", ab.spk_vol / 256.0);
    cJSON_AddBoolToObject(usb, "spk_mute", ab.spk_mute);
    cJSON_AddNumberToObject(usb, "mic_vol", ab.mic_vol / 256.0);
    cJSON_AddBoolToObject(usb, "mic_mute", ab.mic_mute);

    cJSON *spk = cJSON_AddObjectToObject(root, "spk");
    cJSON_AddNumberToObject(spk, "bytes_in", ab.spk_bytes_in);
    cJSON_AddNumberToObject(spk, "overflows", ab.spk_overflows);
    cJSON_AddNumberToObject(spk, "tx_packets", rs.spk_tx_packets);
    cJSON_AddNumberToObject(spk, "tx_errors", rs.spk_tx_errors);

    cJSON *mic = cJSON_AddObjectToObject(root, "mic");
    cJSON_AddNumberToObject(mic, "rx_packets", rs.mic_rx_packets);
    cJSON_AddNumberToObject(mic, "lost_samples", rs.mic_lost_samples);
    cJSON_AddNumberToObject(mic, "late", rs.mic_late_packets);
    cJSON_AddNumberToObject(mic, "bad", rs.mic_bad_packets);
    cJSON_AddNumberToObject(mic, "pkt_frames", rs.mic_last_packet_frames);
    cJSON_AddNumberToObject(mic, "level_ms", ab.mic_level / (double) UAC_FRAMES_PER_MS);
    cJSON_AddNumberToObject(mic, "target_ms", ab.mic_target / (double) UAC_FRAMES_PER_MS);
    cJSON_AddNumberToObject(mic, "underruns", ab.mic_underruns);
    cJSON_AddNumberToObject(mic, "overflows", ab.mic_overflows);
    cJSON_AddNumberToObject(mic, "drift_ppm", ab.mic_ratio_ppm);

    return send_json(req, root, NULL);
}

static cJSON *settings_to_json(const bridge_settings_t *s)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "spk_dest_ip", s->spk_dest_ip);
    cJSON_AddNumberToObject(o, "spk_dest_port", s->spk_dest_port);
    cJSON_AddNumberToObject(o, "spk_ptime_ms", s->spk_ptime_ms);
    cJSON_AddNumberToObject(o, "spk_payload_type", s->spk_payload_type);
    cJSON_AddBoolToObject(o, "sap_enable", s->sap_enable);
    cJSON_AddStringToObject(o, "sap_ip", s->sap_ip);
    cJSON_AddNumberToObject(o, "sap_port", s->sap_port);
    cJSON_AddStringToObject(o, "session_name", s->session_name);
    cJSON_AddNumberToObject(o, "mic_listen_port", s->mic_listen_port);
    cJSON_AddStringToObject(o, "mic_group", s->mic_group);
    cJSON_AddNumberToObject(o, "mic_channels", s->mic_channels);
    cJSON_AddNumberToObject(o, "mic_jitter_ms", s->mic_jitter_ms);
    cJSON_AddBoolToObject(o, "usb_headset", s->usb_headset);
    return o;
}

static esp_err_t settings_get_h(httpd_req_t *req)
{
    bridge_settings_t s;
    settings_get(&s);
    return send_json(req, settings_to_json(&s), NULL);
}

static bool json_str(cJSON *o, const char *k, char *dst, size_t len)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v == NULL) {
        return true;
    }
    if (!cJSON_IsString(v) || strlen(v->valuestring) >= len) {
        return false;
    }
    strlcpy(dst, v->valuestring, len);
    return true;
}

static bool json_int(cJSON *o, const char *k, long lo, long hi, long *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v == NULL) {
        return true;
    }
    if (!cJSON_IsNumber(v) || v->valuedouble < lo || v->valuedouble > hi) {
        return false;
    }
    *out = (long) v->valuedouble;
    return true;
}

static bool json_bool(cJSON *o, const char *k, bool *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v == NULL) {
        return true;
    }
    if (!cJSON_IsBool(v)) {
        return false;
    }
    *out = cJSON_IsTrue(v);
    return true;
}

static esp_err_t error_json(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON_AddStringToObject(r, "error", msg);
    return send_json(req, r, status);
}

static esp_err_t settings_post(httpd_req_t *req)
{
    char body[1024];
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        return error_json(req, "400 Bad Request", "body too large or empty");
    }
    int got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = 0;

    cJSON *in = cJSON_Parse(body);
    if (!in) {
        return error_json(req, "400 Bad Request", "invalid JSON");
    }

    // Start from the current settings so partial updates work.
    bridge_settings_t s;
    settings_get(&s);
    long v;
    const char *bad = NULL;
#define STR(k)  if (!bad && !json_str(in, #k, s.k, sizeof(s.k))) bad = #k
#define INT(k, lo, hi) if (!bad) { v = s.k; if (!json_int(in, #k, lo, hi, &v)) bad = #k; else s.k = v; }
#define BOOL(k) if (!bad && !json_bool(in, #k, &s.k)) bad = #k
    STR(spk_dest_ip);
    INT(spk_dest_port, 1, 65535);
    INT(spk_ptime_ms, 1, SPK_PTIME_MAX_MS);
    INT(spk_payload_type, 96, 127);
    BOOL(sap_enable);
    STR(sap_ip);
    INT(sap_port, 1, 65535);
    STR(session_name);
    INT(mic_listen_port, 1, 65535);
    STR(mic_group);
    INT(mic_channels, 1, 2);
    INT(mic_jitter_ms, 5, MIC_JITTER_MAX_MS);
    BOOL(usb_headset);
#undef STR
#undef INT
#undef BOOL
    cJSON_Delete(in);
    if (bad) {
        return error_json(req, "400 Bad Request", bad);
    }

    const char *err_msg = NULL;
    bool reboot = false;
    esp_err_t err = settings_update(&s, &err_msg, &reboot);
    if (err == ESP_ERR_INVALID_ARG) {
        return error_json(req, "400 Bad Request", err_msg ? err_msg : "invalid");
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", err == ESP_OK);
    if (err != ESP_OK) {
        cJSON_AddStringToObject(r, "error", err_msg ? err_msg : esp_err_to_name(err));
    }
    cJSON_AddBoolToObject(r, "reboot_needed", reboot);
    cJSON_AddItemToObject(r, "settings", settings_to_json(&s));
    return send_json(req, r, NULL);
}

static void reboot_cb(void *arg)
{
    esp_restart();
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    ESP_LOGW(TAG, "reboot requested from web UI");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    static esp_timer_handle_t t;
    const esp_timer_create_args_t args = { .callback = reboot_cb, .name = "reboot" };
    if (!t) {
        esp_timer_create(&args, &t);
    }
    esp_timer_start_once(t, 500 * 1000);
    return ESP_OK;
}

static esp_err_t defaults_post(httpd_req_t *req)
{
    esp_err_t err = settings_reset_defaults();
    if (err != ESP_OK) {
        return error_json(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return settings_get_h(req);
}

void web_start(void)
{
    xTaskCreatePinnedToCore(cpu_sampler_task, "cpumon", 2048, NULL, 1, NULL, 1);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.task_priority = 5;          // well below USB (20) and RTP (18)
    cfg.core_id = 1;                // keep core 0 for Wi-Fi + RTP
    cfg.stack_size = 6144;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;

    httpd_handle_t srv;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "failed to start web server");
        return;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/",              .method = HTTP_GET,  .handler = index_get },
        { .uri = "/api/stats",     .method = HTTP_GET,  .handler = stats_get },
        { .uri = "/api/settings",  .method = HTTP_GET,  .handler = settings_get_h },
        { .uri = "/api/settings",  .method = HTTP_POST, .handler = settings_post },
        { .uri = "/api/reboot",    .method = HTTP_POST, .handler = reboot_post },
        { .uri = "/api/defaults",  .method = HTTP_POST, .handler = defaults_post },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }
    ESP_LOGI(TAG, "web UI on port 80");
}

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"
#include "lwip/inet.h"
#include "sdkconfig.h"
#include "settings.h"

static const char *TAG = "settings";
#define NVS_NS        "bridge"
#define NVS_KEY       "cfg"
#define CFG_VERSION   1

typedef struct {
    uint32_t version;
    uint32_t size;
    bridge_settings_t s;
} stored_t;

static bridge_settings_t s_cur;
static SemaphoreHandle_t s_lock;
static uint32_t s_gen;
static bool s_boot_headset;

static void defaults(bridge_settings_t *s)
{
    memset(s, 0, sizeof(*s));
    strlcpy(s->spk_dest_ip, CONFIG_BRIDGE_SPK_DEST_IP, sizeof(s->spk_dest_ip));
    s->spk_dest_port = CONFIG_BRIDGE_SPK_DEST_PORT;
    s->spk_ptime_ms = CONFIG_BRIDGE_SPK_PTIME_MS;
    s->spk_payload_type = CONFIG_BRIDGE_SPK_PAYLOAD_TYPE;
#if CONFIG_BRIDGE_SAP_ENABLE
    s->sap_enable = true;
    strlcpy(s->sap_ip, CONFIG_BRIDGE_SAP_IP, sizeof(s->sap_ip));
    s->sap_port = CONFIG_BRIDGE_SAP_PORT;
    strlcpy(s->session_name, CONFIG_BRIDGE_SESSION_NAME, sizeof(s->session_name));
#else
    s->sap_enable = false;
    strlcpy(s->sap_ip, "224.0.0.56", sizeof(s->sap_ip));
    s->sap_port = 9875;
    strlcpy(s->session_name, "PS5 Game Audio", sizeof(s->session_name));
#endif
    s->mic_listen_port = CONFIG_BRIDGE_MIC_LISTEN_PORT;
    strlcpy(s->mic_group, CONFIG_BRIDGE_MIC_MULTICAST_GROUP, sizeof(s->mic_group));
    s->mic_channels = CONFIG_BRIDGE_MIC_RTP_CHANNELS;
    s->mic_jitter_ms = CONFIG_BRIDGE_MIC_JITTER_MS;
#if CONFIG_BRIDGE_TERMINAL_HEADSET
    s->usb_headset = true;
#else
    s->usb_headset = false;
#endif
}

static bool valid_ip(const char *ip, bool allow_empty, bool need_multicast)
{
    if (ip[0] == 0) {
        return allow_empty;
    }
    struct in_addr a;
    if (!inet_aton(ip, &a)) {
        return false;
    }
    return !need_multicast || IN_MULTICAST(ntohl(a.s_addr));
}

static const char *validate(const bridge_settings_t *s)
{
    if (!valid_ip(s->spk_dest_ip, false, false)) return "spk_dest_ip";
    if (s->spk_dest_port == 0) return "spk_dest_port";
    if (s->spk_ptime_ms < 1 || s->spk_ptime_ms > SPK_PTIME_MAX_MS) return "spk_ptime_ms";
    if (s->spk_payload_type < 96 || s->spk_payload_type > 127) return "spk_payload_type";
    if (!valid_ip(s->sap_ip, false, true)) return "sap_ip";
    if (s->sap_port == 0) return "sap_port";
    if (s->session_name[0] == 0) return "session_name";
    if (s->mic_listen_port == 0) return "mic_listen_port";
    if (!valid_ip(s->mic_group, true, true)) return "mic_group";
    if (s->mic_channels < 1 || s->mic_channels > 2) return "mic_channels";
    if (s->mic_jitter_ms < 5 || s->mic_jitter_ms > MIC_JITTER_MAX_MS) return "mic_jitter_ms";
    return NULL;
}

static esp_err_t save(const bridge_settings_t *s)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    stored_t st = { .version = CFG_VERSION, .size = sizeof(bridge_settings_t), .s = *s };
    err = nvs_set_blob(h, NVS_KEY, &st, sizeof(st));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

void settings_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    defaults(&s_cur);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        stored_t st;
        size_t len = sizeof(st);
        if (nvs_get_blob(h, NVS_KEY, &st, &len) == ESP_OK && len == sizeof(st) &&
                st.version == CFG_VERSION && st.size == sizeof(bridge_settings_t)) {
            st.s.spk_dest_ip[sizeof(st.s.spk_dest_ip) - 1] = 0;
            st.s.sap_ip[sizeof(st.s.sap_ip) - 1] = 0;
            st.s.session_name[sizeof(st.s.session_name) - 1] = 0;
            st.s.mic_group[sizeof(st.s.mic_group) - 1] = 0;
            if (validate(&st.s) == NULL) {
                s_cur = st.s;
                ESP_LOGI(TAG, "loaded settings from flash");
            } else {
                ESP_LOGW(TAG, "stored settings invalid, using defaults");
            }
        }
        nvs_close(h);
    }
    s_boot_headset = s_cur.usb_headset;
}

void settings_get(bridge_settings_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cur;
    xSemaphoreGive(s_lock);
}

uint32_t settings_generation(void)
{
    return __atomic_load_n(&s_gen, __ATOMIC_ACQUIRE);
}

esp_err_t settings_update(const bridge_settings_t *s, const char **err_msg, bool *reboot_needed)
{
    const char *bad = validate(s);
    if (bad) {
        if (err_msg) *err_msg = bad;
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cur = *s;
    xSemaphoreGive(s_lock);
    __atomic_add_fetch(&s_gen, 1, __ATOMIC_RELEASE);
    if (reboot_needed) {
        *reboot_needed = (s->usb_headset != s_boot_headset);
    }
    esp_err_t err = save(s);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving settings failed: %s", esp_err_to_name(err));
        if (err_msg) *err_msg = "flash write failed";
    } else {
        ESP_LOGI(TAG, "settings updated");
    }
    return err;
}

esp_err_t settings_reset_defaults(void)
{
    bridge_settings_t d;
    defaults(&d);
    bool reboot;
    return settings_update(&d, NULL, &reboot);
}

bool settings_boot_usb_headset(void)
{
    return s_boot_headset;
}

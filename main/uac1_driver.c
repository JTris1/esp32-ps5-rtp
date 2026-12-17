// Minimal USB Audio Class 1.0 device driver for TinyUSB.
//
// TinyUSB's built-in audio driver is UAC2-only, and the PS5 only accepts UAC1,
// so this registers an application class driver (usbd_app_driver_get_cb) that
// claims the AudioControl and both AudioStreaming interfaces and handles:
//   - SET/GET_INTERFACE on the streaming interfaces (starts/stops the iso EPs)
//   - Feature unit mute/volume  GET_CUR/MIN/MAX/RES, SET_CUR
//   - Endpoint sampling-frequency SET_CUR/GET_CUR
// Iso transfers are re-armed directly from the USB ISR (xfer_isr) so no frame
// is ever missed because the TinyUSB task was busy.
#include <string.h>
#include "esp_log.h"
#include "tusb.h"
#include "device/usbd_pvt.h"
#include "uac1.h"
#include "audio_bridge.h"

static const char *TAG = "uac1";

typedef struct {
    uint8_t alt;
    uint8_t ep_addr;
    tusb_desc_endpoint_t const *ep_desc;   // endpoint of alt setting 1
    uint32_t sample_rate;
} as_state_t;

static struct {
    as_state_t spk;
    as_state_t mic;
    int16_t spk_vol;
    uint8_t spk_mute;
    int16_t mic_vol;
    uint8_t mic_mute;
} s_uac;

CFG_TUSB_MEM_SECTION CFG_TUSB_MEM_ALIGN static uint8_t s_ctrl_buf[8];
CFG_TUSB_MEM_SECTION CFG_TUSB_MEM_ALIGN static uint8_t s_spk_buf[UAC_SPK_EP_SIZE];
CFG_TUSB_MEM_SECTION CFG_TUSB_MEM_ALIGN static int16_t s_mic_buf[UAC_FRAMES_PER_MS * UAC_MIC_CHANNELS];

// ---------------------------------------------------------------------------
static void uac1_init(void)
{
    memset(&s_uac, 0, sizeof(s_uac));
    s_uac.spk.sample_rate = UAC_SAMPLE_RATE;
    s_uac.mic.sample_rate = UAC_SAMPLE_RATE;
    s_uac.spk_vol = 0;
    s_uac.mic_vol = 0;
    audio_bridge_set_spk_volume(s_uac.spk_vol, false);
    audio_bridge_set_mic_volume(s_uac.mic_vol, false);
}

static bool uac1_deinit(void)
{
    return true;
}

static void uac1_reset(uint8_t rhport)
{
    (void) rhport;
    s_uac.spk.alt = 0;
    s_uac.mic.alt = 0;
    audio_bridge_spk_set_active(false);
    audio_bridge_mic_set_active(false);
}

// Called once per interface while processing SET_CONFIGURATION.
static uint16_t uac1_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len)
{
    TU_VERIFY(itf->bInterfaceClass == TUSB_CLASS_AUDIO, 0);
    TU_VERIFY(itf->bInterfaceProtocol == 0x00, 0);   // UAC1

    uint8_t const *start = (uint8_t const *) itf;
    uint8_t const *end = start + max_len;
    uint8_t const *p = tu_desc_next(start);

    if (itf->bInterfaceSubClass == UAC1_SUBCLASS_CONTROL) {
        // AC interface + its class-specific descriptors (no interrupt EP)
        while (p < end && tu_desc_type(p) != TUSB_DESC_INTERFACE &&
               tu_desc_type(p) != TUSB_DESC_INTERFACE_ASSOCIATION) {
            p = tu_desc_next(p);
        }
        return (uint16_t)(p - start);
    }

    if (itf->bInterfaceSubClass == UAC1_SUBCLASS_STREAMING) {
        // Consume every alternate setting of this interface number
        uint8_t const num = itf->bInterfaceNumber;
        tusb_desc_endpoint_t const *ep = NULL;
        while (p < end) {
            uint8_t const type = tu_desc_type(p);
            if (type == TUSB_DESC_INTERFACE_ASSOCIATION) {
                break;
            }
            if (type == TUSB_DESC_INTERFACE &&
                    ((tusb_desc_interface_t const *) p)->bInterfaceNumber != num) {
                break;
            }
            if (type == TUSB_DESC_ENDPOINT) {
                ep = (tusb_desc_endpoint_t const *) p;
            }
            p = tu_desc_next(p);
        }
        TU_VERIFY(ep != NULL, 0);
        TU_ASSERT(usbd_edpt_iso_alloc(rhport, ep->bEndpointAddress, tu_edpt_packet_size(ep)), 0);

        as_state_t *as = (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) ? &s_uac.mic : &s_uac.spk;
        as->alt = 0;
        as->ep_addr = ep->bEndpointAddress;
        as->ep_desc = ep;
        return (uint16_t)(p - start);
    }

    return 0;
}

static as_state_t *as_for_itf(uint8_t itf)
{
    if (itf == ITF_NUM_AS_SPK) {
        return &s_uac.spk;
    }
    if (itf == ITF_NUM_AS_MIC) {
        return &s_uac.mic;
    }
    return NULL;
}

static bool set_interface(uint8_t rhport, uint8_t itf, uint8_t alt)
{
    if (itf == ITF_NUM_AC) {
        return alt == 0;
    }
    as_state_t *as = as_for_itf(itf);
    TU_VERIFY(as && alt <= 1);

    ESP_EARLY_LOGI(TAG, "%s alt %u", itf == ITF_NUM_AS_SPK ? "speaker" : "mic", alt);

    if (alt == 0) {
        // Host stopped streaming. The pending transfer is flushed by the next
        // iso_activate; the ISR stops re-arming once alt is 0.
        as->alt = 0;
        if (as == &s_uac.spk) {
            audio_bridge_spk_set_active(false);
        } else {
            audio_bridge_mic_set_active(false);
        }
        return true;
    }

    TU_ASSERT(usbd_edpt_iso_activate(rhport, as->ep_desc));
    as->alt = 1;
    if (as == &s_uac.spk) {
        audio_bridge_spk_set_active(true);
        TU_ASSERT(usbd_edpt_xfer(rhport, EP_SPK_OUT, s_spk_buf, UAC_SPK_EP_SIZE));
    } else {
        audio_bridge_mic_set_active(true);
        memset(s_mic_buf, 0, sizeof(s_mic_buf));
        TU_ASSERT(usbd_edpt_xfer(rhport, EP_MIC_IN, (uint8_t *) s_mic_buf, UAC_MIC_EP_SIZE));
    }
    return true;
}

// Feature unit requests (interface recipient, entity in wIndex high byte)
static bool fu_request(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    uint8_t const entity = tu_u16_high(req->wIndex);
    uint8_t const cs = tu_u16_high(req->wValue);
    int16_t *vol;
    uint8_t *mute;

    if (entity == UAC_ID_SPK_FU) {
        vol = &s_uac.spk_vol;
        mute = &s_uac.spk_mute;
    } else if (entity == UAC_ID_MIC_FU) {
        vol = &s_uac.mic_vol;
        mute = &s_uac.mic_mute;
    } else {
        return false;
    }

    if (stage == CONTROL_STAGE_SETUP) {
        if (req->bmRequestType_bit.direction == TUSB_DIR_IN) {
            int16_t v;
            switch (cs) {
            case UAC1_FU_MUTE:
                TU_VERIFY(req->bRequest == UAC1_GET_CUR);
                s_ctrl_buf[0] = *mute;
                return tud_control_xfer(rhport, req, s_ctrl_buf, 1);
            case UAC1_FU_VOLUME:
                switch (req->bRequest) {
                case UAC1_GET_CUR: v = *vol; break;
                case UAC1_GET_MIN: v = UAC_VOL_MIN; break;
                case UAC1_GET_MAX: v = UAC_VOL_MAX; break;
                case UAC1_GET_RES: v = UAC_VOL_RES; break;
                default: return false;
                }
                s_ctrl_buf[0] = (uint8_t)(v & 0xFF);
                s_ctrl_buf[1] = (uint8_t)((uint16_t) v >> 8);
                return tud_control_xfer(rhport, req, s_ctrl_buf, tu_min16(req->wLength, 2));
            default:
                return false;
            }
        }
        // SET: receive the data stage first
        TU_VERIFY(req->bRequest == UAC1_SET_CUR);
        TU_VERIFY(cs == UAC1_FU_MUTE || cs == UAC1_FU_VOLUME);
        TU_VERIFY(req->wLength >= 1 && req->wLength <= sizeof(s_ctrl_buf));
        return tud_control_xfer(rhport, req, s_ctrl_buf, req->wLength);
    }

    if (stage == CONTROL_STAGE_DATA && req->bmRequestType_bit.direction == TUSB_DIR_OUT) {
        if (cs == UAC1_FU_MUTE) {
            *mute = s_ctrl_buf[0] ? 1 : 0;
        } else if (cs == UAC1_FU_VOLUME && req->wLength >= 2) {
            int16_t v = (int16_t)(s_ctrl_buf[0] | (s_ctrl_buf[1] << 8));
            if (v != (int16_t) 0x8000) {   // 0x8000 = -inf, treat as min
                v = (int16_t) TU_MAX(UAC_VOL_MIN, TU_MIN(UAC_VOL_MAX, v));
            } else {
                v = UAC_VOL_MIN;
            }
            *vol = v;
        }
        if (entity == UAC_ID_SPK_FU) {
            audio_bridge_set_spk_volume(s_uac.spk_vol, s_uac.spk_mute);
        } else {
            audio_bridge_set_mic_volume(s_uac.mic_vol, s_uac.mic_mute);
        }
        ESP_LOGI(TAG, "%s: vol %.1f dB mute %u", entity == UAC_ID_SPK_FU ? "spk" : "mic",
                 *vol / 256.0f, *mute);
    }
    return true;
}

// Endpoint requests: sampling frequency control
static bool ep_request(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    uint8_t const ep = tu_u16_low(req->wIndex);
    uint8_t const cs = tu_u16_high(req->wValue);
    as_state_t *as = (ep == EP_SPK_OUT) ? &s_uac.spk : (ep == EP_MIC_IN) ? &s_uac.mic : NULL;
    TU_VERIFY(as && cs == UAC1_EP_SAMPLING_FREQ);

    if (stage == CONTROL_STAGE_SETUP) {
        if (req->bmRequestType_bit.direction == TUSB_DIR_IN) {
            // GET_CUR/MIN/MAX/RES: there is only one rate
            uint32_t rate = (req->bRequest == UAC1_GET_RES) ? 0 : as->sample_rate;
            s_ctrl_buf[0] = rate & 0xFF;
            s_ctrl_buf[1] = (rate >> 8) & 0xFF;
            s_ctrl_buf[2] = (rate >> 16) & 0xFF;
            return tud_control_xfer(rhport, req, s_ctrl_buf, tu_min16(req->wLength, 3));
        }
        TU_VERIFY(req->bRequest == UAC1_SET_CUR);
        TU_VERIFY(req->wLength >= 1 && req->wLength <= sizeof(s_ctrl_buf));
        return tud_control_xfer(rhport, req, s_ctrl_buf, req->wLength);
    }

    if (stage == CONTROL_STAGE_DATA && req->bmRequestType_bit.direction == TUSB_DIR_OUT) {
        uint32_t rate = s_ctrl_buf[0] | (s_ctrl_buf[1] << 8) | ((uint32_t) s_ctrl_buf[2] << 16);
        if (rate != UAC_SAMPLE_RATE) {
            ESP_LOGW(TAG, "host asked for %lu Hz on EP 0x%02x; only 48000 supported",
                     (unsigned long) rate, ep);
        }
        // Only one rate exists, so keep reporting 48 kHz.
    }
    return true;
}

static bool uac1_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    uint8_t const recipient = req->bmRequestType_bit.recipient;

    if (req->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD) {
        if (recipient != TUSB_REQ_RCPT_INTERFACE) {
            return false;
        }
        uint8_t const itf = tu_u16_low(req->wIndex);
        switch (req->bRequest) {
        case TUSB_REQ_SET_INTERFACE:
            if (stage == CONTROL_STAGE_SETUP) {
                TU_VERIFY(set_interface(rhport, itf, tu_u16_low(req->wValue)));
                tud_control_status(rhport, req);
            }
            return true;
        case TUSB_REQ_GET_INTERFACE:
            if (stage == CONTROL_STAGE_SETUP) {
                as_state_t *as = as_for_itf(itf);
                s_ctrl_buf[0] = as ? as->alt : 0;
                return tud_control_xfer(rhport, req, s_ctrl_buf, 1);
            }
            return true;
        default:
            return false;
        }
    }

    if (req->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) {
        return false;
    }

    if (recipient == TUSB_REQ_RCPT_INTERFACE) {
        TU_VERIFY(tu_u16_low(req->wIndex) == ITF_NUM_AC);
        return fu_request(rhport, stage, req);
    }
    if (recipient == TUSB_REQ_RCPT_ENDPOINT) {
        return ep_request(rhport, stage, req);
    }
    return false;
}

// Runs in the USB interrupt: move audio and immediately re-arm the endpoint.
static bool uac1_xfer_isr(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    if (ep_addr == EP_SPK_OUT) {
        if (s_uac.spk.alt) {
            if (result == XFER_RESULT_SUCCESS && xferred_bytes) {
                audio_bridge_spk_rx_isr(s_spk_buf, xferred_bytes);
            }
            usbd_edpt_xfer(rhport, EP_SPK_OUT, s_spk_buf, UAC_SPK_EP_SIZE);
        }
        return true;
    }
    if (ep_addr == EP_MIC_IN) {
        if (s_uac.mic.alt) {
            audio_bridge_mic_fill_isr(s_mic_buf, UAC_FRAMES_PER_MS);
            usbd_edpt_xfer(rhport, EP_MIC_IN, (uint8_t *) s_mic_buf, UAC_MIC_EP_SIZE);
        }
        return true;
    }
    return false;
}

static bool uac1_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    // Everything is handled in uac1_xfer_isr()
    (void) rhport; (void) ep_addr; (void) result; (void) xferred_bytes;
    return true;
}

static const usbd_class_driver_t s_uac1_driver = {
    .name            = "UAC1",
    .init            = uac1_init,
    .deinit          = uac1_deinit,
    .reset           = uac1_reset,
    .open            = uac1_open,
    .control_xfer_cb = uac1_control_xfer_cb,
    .xfer_cb         = uac1_xfer_cb,
    .xfer_isr        = uac1_xfer_isr,
    .sof             = NULL,
};

// TinyUSB hook: register the UAC1 driver alongside (empty) built-in drivers.
usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count)
{
    *driver_count = 1;
    return &s_uac1_driver;
}

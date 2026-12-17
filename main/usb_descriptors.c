// USB descriptors: a plain USB Audio Class 1.0 headset, the layout the PS5
// accepts. No IAD and no UAC2. Full speed, 48 kHz / 16-bit only, adaptive iso
// OUT (no feedback endpoint) for the speaker, async iso IN for the mic.
#include "uac1.h"
#include "sdkconfig.h"

#define U16(x)  (uint8_t)((x) & 0xFF), (uint8_t)(((x) >> 8) & 0xFF)
#define U24(x)  (uint8_t)((x) & 0xFF), (uint8_t)(((x) >> 8) & 0xFF), (uint8_t)(((x) >> 16) & 0xFF)

// Terminal types are patched at boot by uac1_descriptors_set_headset();
// these are placeholders.
#define SPK_OT_TYPE   UAC1_TT_HEADSET
#define MIC_IT_TYPE   UAC1_TT_HEADSET
#define SPK_OT_ASSOC  UAC_ID_MIC_IT
#define MIC_IT_ASSOC  UAC_ID_SPK_OT

enum { STRID_LANGID = 0, STRID_MANUFACTURER, STRID_PRODUCT, STRID_SERIAL };

const tusb_desc_device_t uac1_device_descriptor = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,   // class defined per interface (classic UAC1)
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = CONFIG_BRIDGE_USB_VID,
    .idProduct          = CONFIG_BRIDGE_USB_PID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = STRID_MANUFACTURER,
    .iProduct           = STRID_PRODUCT,
    .iSerialNumber      = STRID_SERIAL,
    .bNumConfigurations = 1,
};

uint8_t uac1_config_descriptor[] = {
    // ---- Configuration ----------------------------------------------------
    9, TUSB_DESC_CONFIGURATION, U16(UAC1_CONFIG_TOTAL_LEN), ITF_NUM_TOTAL, 1, 0,
    0x80,           // bus powered
    250,            // 500 mA (Wi-Fi TX peaks need it)

    // ---- Interface 0: AudioControl ---------------------------------------
    9, TUSB_DESC_INTERFACE, ITF_NUM_AC, 0, 0, TUSB_CLASS_AUDIO, 0x01 /*AC*/, 0x00 /*UAC1*/, 0,

    // AC header: bcdADC 1.00, 2 streaming interfaces
    10, UAC1_CS_INTERFACE, UAC1_AC_HEADER, U16(0x0100), U16(UAC1_AC_CS_LEN), 2,
    ITF_NUM_AS_SPK, ITF_NUM_AS_MIC,

    // Speaker IT: USB streaming, 2 ch (L, R)
    12, UAC1_CS_INTERFACE, UAC1_AC_INPUT_TERMINAL, UAC_ID_SPK_IT, U16(UAC1_TT_USB_STREAMING),
    0, UAC_SPK_CHANNELS, U16(0x0003), 0, 0,

    // Speaker FU: master mute + volume, nothing per-channel
    10, UAC1_CS_INTERFACE, UAC1_AC_FEATURE_UNIT, UAC_ID_SPK_FU, UAC_ID_SPK_IT, 1,
    0x03, 0x00, 0x00, 0,

    // Speaker OT
    9, UAC1_CS_INTERFACE, UAC1_AC_OUTPUT_TERMINAL, UAC_ID_SPK_OT, U16(SPK_OT_TYPE),
    SPK_OT_ASSOC, UAC_ID_SPK_FU, 0,

    // Mic IT: 1 ch
    12, UAC1_CS_INTERFACE, UAC1_AC_INPUT_TERMINAL, UAC_ID_MIC_IT, U16(MIC_IT_TYPE),
    MIC_IT_ASSOC, UAC_MIC_CHANNELS, U16(0x0000), 0, 0,

    // Mic FU: master mute + volume
    9, UAC1_CS_INTERFACE, UAC1_AC_FEATURE_UNIT, UAC_ID_MIC_FU, UAC_ID_MIC_IT, 1,
    0x03, 0x00, 0,

    // Mic OT: USB streaming
    9, UAC1_CS_INTERFACE, UAC1_AC_OUTPUT_TERMINAL, UAC_ID_MIC_OT, U16(UAC1_TT_USB_STREAMING),
    0, UAC_ID_MIC_FU, 0,

    // ---- Interface 1: AudioStreaming, speaker -----------------------------
    // Alt 0: zero bandwidth
    9, TUSB_DESC_INTERFACE, ITF_NUM_AS_SPK, 0, 0, TUSB_CLASS_AUDIO, 0x02 /*AS*/, 0x00, 0,
    // Alt 1: 48 kHz / 16 bit / stereo
    9, TUSB_DESC_INTERFACE, ITF_NUM_AS_SPK, 1, 1, TUSB_CLASS_AUDIO, 0x02, 0x00, 0,
    7, UAC1_CS_INTERFACE, UAC1_AS_GENERAL, UAC_ID_SPK_IT, 1 /*bDelay*/, U16(UAC1_FORMAT_PCM),
    11, UAC1_CS_INTERFACE, UAC1_AS_FORMAT_TYPE, UAC1_FORMAT_TYPE_I,
    UAC_SPK_CHANNELS, UAC_BYTES_PER_SAMPLE, 16, 1, U24(UAC_SAMPLE_RATE),
    // Iso OUT, adaptive (0x09), 1 ms interval. UAC1 endpoints are 9 bytes.
    9, TUSB_DESC_ENDPOINT, EP_SPK_OUT, 0x09, U16(UAC_SPK_EP_SIZE), 1, 0, 0,
    // CS endpoint: sampling-frequency control supported
    7, UAC1_CS_ENDPOINT, UAC1_EP_GENERAL, 0x01, 0, U16(0),

    // ---- Interface 2: AudioStreaming, microphone --------------------------
    9, TUSB_DESC_INTERFACE, ITF_NUM_AS_MIC, 0, 0, TUSB_CLASS_AUDIO, 0x02, 0x00, 0,
    9, TUSB_DESC_INTERFACE, ITF_NUM_AS_MIC, 1, 1, TUSB_CLASS_AUDIO, 0x02, 0x00, 0,
    7, UAC1_CS_INTERFACE, UAC1_AS_GENERAL, UAC_ID_MIC_OT, 1, U16(UAC1_FORMAT_PCM),
    11, UAC1_CS_INTERFACE, UAC1_AS_FORMAT_TYPE, UAC1_FORMAT_TYPE_I,
    UAC_MIC_CHANNELS, UAC_BYTES_PER_SAMPLE, 16, 1, U24(UAC_SAMPLE_RATE),
    // Iso IN, asynchronous (0x05), 1 ms interval
    9, TUSB_DESC_ENDPOINT, EP_MIC_IN, 0x05, U16(UAC_MIC_EP_SIZE), 1, 0, 0,
    7, UAC1_CS_ENDPOINT, UAC1_EP_GENERAL, 0x01, 0, U16(0),
};

_Static_assert(sizeof(uac1_config_descriptor) == UAC1_CONFIG_TOTAL_LEN,
               "configuration descriptor length mismatch");

const char *uac1_string_descriptors[] = {
    (const char[]){0x09, 0x04},   // English (US)
    CONFIG_BRIDGE_USB_MANUFACTURER,
    CONFIG_BRIDGE_USB_PRODUCT,
    CONFIG_BRIDGE_USB_SERIAL,
};
const int uac1_string_descriptor_count =
    sizeof(uac1_string_descriptors) / sizeof(uac1_string_descriptors[0]);

// Headset (0x0402, bidirectional pair) or Speaker (0x0301) + Microphone (0x0201).
// Must be called before the USB stack starts.
void uac1_descriptors_set_headset(bool headset)
{
    uint8_t *p = uac1_config_descriptor;
    uint8_t *end = p + sizeof(uac1_config_descriptor);
    for (; p < end; p += p[0]) {
        if (p[1] != UAC1_CS_INTERFACE) {
            continue;
        }
        if (p[2] == UAC1_AC_OUTPUT_TERMINAL && p[3] == UAC_ID_SPK_OT) {
            uint16_t t = headset ? UAC1_TT_HEADSET : UAC1_TT_SPEAKER;
            p[4] = t & 0xFF;
            p[5] = t >> 8;
            p[6] = headset ? UAC_ID_MIC_IT : 0;
        } else if (p[2] == UAC1_AC_INPUT_TERMINAL && p[3] == UAC_ID_MIC_IT) {
            uint16_t t = headset ? UAC1_TT_HEADSET : UAC1_TT_MICROPHONE;
            p[4] = t & 0xFF;
            p[5] = t >> 8;
            p[6] = headset ? UAC_ID_SPK_OT : 0;
        }
    }
}

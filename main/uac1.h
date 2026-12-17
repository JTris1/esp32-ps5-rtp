// USB Audio Class 1.0 constants and the fixed audio format used for the PS5.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "tusb.h"

// ---------------------------------------------------------------------------
// The PS5 accepts USB Audio Class 1.0 only (no UAC2), at 48 kHz / 16-bit PCM.
// Speaker: 2 ch S16LE 48 kHz. Microphone: 1 ch S16LE 48 kHz.
// ---------------------------------------------------------------------------
#define UAC_SAMPLE_RATE         48000
#define UAC_SPK_CHANNELS        2
#define UAC_MIC_CHANNELS        1
#define UAC_BYTES_PER_SAMPLE    2
#define UAC_FRAMES_PER_MS       (UAC_SAMPLE_RATE / 1000)

#define UAC_SPK_EP_SIZE         (UAC_FRAMES_PER_MS * UAC_SPK_CHANNELS * UAC_BYTES_PER_SAMPLE) // 192
#define UAC_MIC_EP_SIZE         (UAC_FRAMES_PER_MS * UAC_MIC_CHANNELS * UAC_BYTES_PER_SAMPLE) // 96

// Interface numbers
#define ITF_NUM_AC              0
#define ITF_NUM_AS_SPK          1
#define ITF_NUM_AS_MIC          2
#define ITF_NUM_TOTAL           3

// Endpoints
#define EP_SPK_OUT              0x01
#define EP_MIC_IN               0x82

// Entity IDs in the audio function topology
//   Speaker:  IT(1, USB streaming) -> FU(2) -> OT(3, headphones/headset)
//   Mic:      IT(4, mic/headset)   -> FU(5) -> OT(6, USB streaming)
#define UAC_ID_SPK_IT           1
#define UAC_ID_SPK_FU           2
#define UAC_ID_SPK_OT           3
#define UAC_ID_MIC_IT           4
#define UAC_ID_MIC_FU           5
#define UAC_ID_MIC_OT           6

// Audio interface subclasses
#define UAC1_SUBCLASS_CONTROL   0x01
#define UAC1_SUBCLASS_STREAMING 0x02

// UAC1 descriptor subtypes
#define UAC1_CS_INTERFACE       0x24
#define UAC1_CS_ENDPOINT        0x25
#define UAC1_AC_HEADER          0x01
#define UAC1_AC_INPUT_TERMINAL  0x02
#define UAC1_AC_OUTPUT_TERMINAL 0x03
#define UAC1_AC_FEATURE_UNIT    0x06
#define UAC1_AS_GENERAL         0x01
#define UAC1_AS_FORMAT_TYPE     0x02
#define UAC1_EP_GENERAL         0x01
#define UAC1_FORMAT_TYPE_I      0x01
#define UAC1_FORMAT_PCM         0x0001

// UAC1 terminal types
#define UAC1_TT_USB_STREAMING   0x0101
#define UAC1_TT_SPEAKER         0x0301
#define UAC1_TT_HEADPHONES      0x0302
#define UAC1_TT_MICROPHONE      0x0201
#define UAC1_TT_HEADSET         0x0402

// UAC1 class-specific requests
#define UAC1_SET_CUR            0x01
#define UAC1_GET_CUR            0x81
#define UAC1_SET_MIN            0x02
#define UAC1_GET_MIN            0x82
#define UAC1_SET_MAX            0x03
#define UAC1_GET_MAX            0x83
#define UAC1_SET_RES            0x04
#define UAC1_GET_RES            0x84

// Feature unit control selectors
#define UAC1_FU_MUTE            0x01
#define UAC1_FU_VOLUME          0x02
// Endpoint control selectors
#define UAC1_EP_SAMPLING_FREQ   0x01

// Volume range advertised to the host, in 1/256 dB
#define UAC_VOL_MIN             ((int16_t)(-60 * 256))
#define UAC_VOL_MAX             ((int16_t)0)
#define UAC_VOL_RES             ((int16_t)256)

// Total length of the configuration descriptor (see usb_descriptors.c)
#define UAC1_AC_CS_LEN          (10 + 12 + 10 + 9 + 12 + 9 + 9)
#define UAC1_AS_ITF_LEN         (9 + 9 + 7 + 11 + 9 + 7)
#define UAC1_CONFIG_TOTAL_LEN   (9 + 9 + UAC1_AC_CS_LEN + UAC1_AS_ITF_LEN + UAC1_AS_ITF_LEN)

extern const tusb_desc_device_t uac1_device_descriptor;
extern uint8_t uac1_config_descriptor[];
void uac1_descriptors_set_headset(bool headset);
extern const char *uac1_string_descriptors[];
extern const int uac1_string_descriptor_count;

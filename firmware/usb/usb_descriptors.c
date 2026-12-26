#include <stdint.h>
#include <string.h>

#include "usbd_core.h"
#include "usbd_audio.h"
#include "adb_device.h"
#include "sys/chip_id.h"
#include "usb_device.h"

#define USB_VID         0x0483U
#define USB_PID         0x0ADBU
#define USB_BCD_DEVICE  0x0200U

#define AUDIO_MIC_IN_TERM_ID    0x01U
#define AUDIO_MIC_FU_ID         0x02U
#define AUDIO_MIC_OUT_TERM_ID   0x03U
#define AUDIO_SPK_IN_TERM_ID    0x04U
#define AUDIO_SPK_FU_ID         0x05U
#define AUDIO_SPK_OUT_TERM_ID   0x06U

#define USB_CONFIG_DESC_SIZE ( \
    9U + \
    /* ADB interface + 2 bulk endpoints */ \
    9U + 7U + 7U + \
    /* IAD for Audio (3 interfaces: AC + AS IN + AS OUT) */ \
    8U + \
    /* Audio Control interface + class-specific AC descriptors */ \
    9U + 10U + 12U + 9U + 9U + 12U + 9U + 9U + \
    /* Audio Streaming IN (Mic): Alt 0 + Alt 1 */ \
    9U + 9U + 7U + 11U + 9U + 7U + \
    /* Audio Streaming OUT (Speaker): Alt 0 + Alt 1 */ \
    9U + 9U + 7U + 11U + 9U + 7U \
)

#define AC_TOTAL_LEN (10U + 12U + 9U + 9U + 12U + 9U + 9U)

static const uint8_t s_device_descriptor[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USB_VID, USB_PID, USB_BCD_DEVICE, 0x01)
};

static const uint8_t s_device_qualifier[] = {
    0x0A, USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER,
    WBVAL(USB_2_0), 0xEF, 0x02, 0x01, 0x40, 0x01, 0x00
};

#define CONFIG_BODY_DESC(bulk_mps) \
    /* Config Descriptor */ \
    0x09, USB_DESCRIPTOR_TYPE_CONFIGURATION, \
    WBVAL(USB_CONFIG_DESC_SIZE), \
    0x04, /* bNumInterfaces: ADB + AC + AS_IN + AS_OUT */ \
    0x01, /* bConfigurationValue */ \
    0x00, /* iConfiguration */ \
    USB_CONFIG_BUS_POWERED, \
    USB_CONFIG_POWER_MA(500), \
    \
    /* Interface 0: ADB */ \
    0x09, USB_DESCRIPTOR_TYPE_INTERFACE, \
    USB_ADB_INTF_NUM, 0x00, 0x02, \
    0xFF, 0x42, 0x01, 0x04, \
    0x07, USB_DESCRIPTOR_TYPE_ENDPOINT, USB_ADB_OUT_EP, USB_ENDPOINT_TYPE_BULK, WBVAL(bulk_mps), 0x00, \
    0x07, USB_DESCRIPTOR_TYPE_ENDPOINT, USB_ADB_IN_EP,  USB_ENDPOINT_TYPE_BULK, WBVAL(bulk_mps), 0x00, \
    \
    /* IAD: Audio Function (Interfaces 1, 2, 3) */ \
    0x08, USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION, \
    USB_AUDIO_CTRL_INTF, 0x03, \
    USB_DEVICE_CLASS_AUDIO, AUDIO_SUBCLASS_AUDIOCONTROL, AUDIO_PROTOCOL_UNDEFINED, 0x05, \
    \
    /* Interface 1: Audio Control */ \
    0x09, USB_DESCRIPTOR_TYPE_INTERFACE, \
    USB_AUDIO_CTRL_INTF, 0x00, 0x00, \
    USB_DEVICE_CLASS_AUDIO, AUDIO_SUBCLASS_AUDIOCONTROL, AUDIO_PROTOCOL_UNDEFINED, 0x05, \
    \
    /* CS AC Header (2 streaming interfaces: 2 and 3) */ \
    0x0A, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_HEADER, \
    WBVAL(0x0100), WBVAL(AC_TOTAL_LEN), 0x02, USB_AUDIO_MIC_INTF, USB_AUDIO_SPK_INTF, \
    \
    /* Mic Input Terminal (ID=1, Microphone 0x0201, 1ch) */ \
    0x0C, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_INPUT_TERMINAL, \
    AUDIO_MIC_IN_TERM_ID, WBVAL(0x0201), 0x00, 0x01, WBVAL(0x0000), 0x00, 0x00, \
    \
    /* Mic Feature Unit (ID=2, Src=1) */ \
    0x09, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_FEATURE_UNIT, \
    AUDIO_MIC_FU_ID, AUDIO_MIC_IN_TERM_ID, 0x01, 0x03, 0x00, 0x00, \
    \
    /* Mic Output Terminal (ID=3, USB Streaming 0x0101, Src=2) */ \
    0x09, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_OUTPUT_TERMINAL, \
    AUDIO_MIC_OUT_TERM_ID, WBVAL(0x0101), 0x00, AUDIO_MIC_FU_ID, 0x00, \
    \
    /* Speaker Input Terminal (ID=4, USB Streaming 0x0101, 1ch) */ \
    0x0C, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_INPUT_TERMINAL, \
    AUDIO_SPK_IN_TERM_ID, WBVAL(0x0101), 0x00, 0x01, WBVAL(0x0001), 0x00, 0x00, \
    \
    /* Speaker Feature Unit (ID=5, Src=4) */ \
    0x09, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_FEATURE_UNIT, \
    AUDIO_SPK_FU_ID, AUDIO_SPK_IN_TERM_ID, 0x01, 0x03, 0x00, 0x00, \
    \
    /* Speaker Output Terminal (ID=6, Speaker 0x0301, Src=5) */ \
    0x09, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_CONTROL_OUTPUT_TERMINAL, \
    AUDIO_SPK_OUT_TERM_ID, WBVAL(0x0301), 0x00, AUDIO_SPK_FU_ID, 0x00, \
    \
    /* Interface 2: Audio Streaming IN (Mic) Alt 0 (Zero Bandwidth) */ \
    0x09, USB_DESCRIPTOR_TYPE_INTERFACE, \
    USB_AUDIO_MIC_INTF, 0x00, 0x00, \
    USB_DEVICE_CLASS_AUDIO, AUDIO_SUBCLASS_AUDIOSTREAMING, AUDIO_PROTOCOL_UNDEFINED, 0x00, \
    \
    /* Interface 2: Audio Streaming IN (Mic) Alt 1 (16kHz 16-bit 1ch) */ \
    0x09, USB_DESCRIPTOR_TYPE_INTERFACE, \
    USB_AUDIO_MIC_INTF, 0x01, 0x01, \
    USB_DEVICE_CLASS_AUDIO, AUDIO_SUBCLASS_AUDIOSTREAMING, AUDIO_PROTOCOL_UNDEFINED, 0x00, \
    0x07, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_STREAMING_GENERAL, \
    AUDIO_MIC_OUT_TERM_ID, 0x01, WBVAL(AUDIO_FORMAT_PCM), \
    0x0B, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_STREAMING_FORMAT_TYPE, \
    AUDIO_FORMAT_TYPE_I, USB_AUDIO_CHANNELS, 0x02, USB_AUDIO_BITS, 0x01, \
    AUDIO_SAMPLE_FREQ_3B(USB_AUDIO_SAMPLE_RATE), \
    0x09, USB_DESCRIPTOR_TYPE_ENDPOINT, USB_AUDIO_IN_EP, \
    (USB_ENDPOINT_TYPE_ISOCHRONOUS | USB_ENDPOINT_SYNC_ASYNCHRONOUS), \
    WBVAL(USB_AUDIO_EP_MPS), 0x04, 0x00, 0x00, \
    0x07, AUDIO_ENDPOINT_DESCRIPTOR_TYPE, AUDIO_ENDPOINT_GENERAL, \
    0x00, 0x00, WBVAL(0x0000), \
    \
    /* Interface 3: Audio Streaming OUT (Speaker) Alt 0 (Zero Bandwidth) */ \
    0x09, USB_DESCRIPTOR_TYPE_INTERFACE, \
    USB_AUDIO_SPK_INTF, 0x00, 0x00, \
    USB_DEVICE_CLASS_AUDIO, AUDIO_SUBCLASS_AUDIOSTREAMING, AUDIO_PROTOCOL_UNDEFINED, 0x00, \
    \
    /* Interface 3: Audio Streaming OUT (Speaker) Alt 1 (16kHz 16-bit 1ch) */ \
    0x09, USB_DESCRIPTOR_TYPE_INTERFACE, \
    USB_AUDIO_SPK_INTF, 0x01, 0x01, \
    USB_DEVICE_CLASS_AUDIO, AUDIO_SUBCLASS_AUDIOSTREAMING, AUDIO_PROTOCOL_UNDEFINED, 0x00, \
    0x07, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_STREAMING_GENERAL, \
    AUDIO_SPK_IN_TERM_ID, 0x01, WBVAL(AUDIO_FORMAT_PCM), \
    0x0B, AUDIO_INTERFACE_DESCRIPTOR_TYPE, AUDIO_STREAMING_FORMAT_TYPE, \
    AUDIO_FORMAT_TYPE_I, USB_AUDIO_CHANNELS, 0x02, USB_AUDIO_BITS, 0x01, \
    AUDIO_SAMPLE_FREQ_3B(USB_AUDIO_SAMPLE_RATE), \
    0x09, USB_DESCRIPTOR_TYPE_ENDPOINT, USB_AUDIO_OUT_EP, \
    (USB_ENDPOINT_TYPE_ISOCHRONOUS | USB_ENDPOINT_SYNC_ADAPTIVE), \
    WBVAL(USB_AUDIO_EP_MPS), 0x04, 0x00, 0x00, \
    0x07, AUDIO_ENDPOINT_DESCRIPTOR_TYPE, AUDIO_ENDPOINT_GENERAL, \
    0x00, 0x00, WBVAL(0x0000)

static const uint8_t s_hs_config_desc[] = { CONFIG_BODY_DESC(512) };
static const uint8_t s_fs_config_desc[] = { CONFIG_BODY_DESC(64) };

static char s_serial_str[33];

static const char *const s_strings[] = {
    (const char[]){ 0x09, 0x04 },
    "ListenAI DIY",
    "ARCS-Mini3 Herdr",
    s_serial_str,
    "ADB Interface",
    "ARCS-Mini3 Audio",
};

static const uint8_t *get_device_desc(uint8_t speed) { (void)speed; return s_device_descriptor; }
static const uint8_t *get_config_desc(uint8_t speed) { return (speed == USB_SPEED_HIGH) ? s_hs_config_desc : s_fs_config_desc; }
static const uint8_t *get_qualifier_desc(uint8_t speed) { (void)speed; return s_device_qualifier; }
static const char *get_string_desc(uint8_t speed, uint8_t index)
{
    (void)speed;
    if (index < (sizeof(s_strings) / sizeof(s_strings[0]))) {
        return s_strings[index];
    }
    return NULL;
}

static const struct usb_descriptor s_usb_descriptor = {
    .device_descriptor_callback = get_device_desc,
    .config_descriptor_callback = get_config_desc,
    .device_quality_descriptor_callback = get_qualifier_desc,
    .string_descriptor_callback = get_string_desc,
};

static struct usbd_interface s_adb_intf;
static struct usbd_interface s_ac_intf;
static struct usbd_interface s_as_mic_intf;
static struct usbd_interface s_as_spk_intf;

static struct audio_entity_info s_audio_entities[] = {
    {
        .bEntityId = AUDIO_MIC_FU_ID,
        .bDescriptorSubtype = AUDIO_CONTROL_FEATURE_UNIT,
        .ep = USB_AUDIO_IN_EP,
    },
    {
        .bEntityId = AUDIO_SPK_FU_ID,
        .bDescriptorSubtype = AUDIO_CONTROL_FEATURE_UNIT,
        .ep = USB_AUDIO_OUT_EP,
    },
};

void usb_descriptors_register(void)
{
    if (s_serial_str[0] == '\0') {
        const char *cid = sys_chip_id_get();
        if (cid && cid[0] != '\0') {
            strncpy(s_serial_str, cid, sizeof(s_serial_str) - 1);
            s_serial_str[sizeof(s_serial_str) - 1] = '\0';
        } else {
            strncpy(s_serial_str, "ARCSMINI3HERDR01", sizeof(s_serial_str) - 1);
        }
    }

    usbd_desc_register(USB_BUS_ID, &s_usb_descriptor);

    usbd_add_interface(USB_BUS_ID,
                       adb_dev_init_intf(USB_BUS_ID, &s_adb_intf, USB_ADB_IN_EP, USB_ADB_OUT_EP));
    usbd_add_interface(USB_BUS_ID,
                       usbd_audio_init_intf(USB_BUS_ID, &s_ac_intf, 0x0100,
                                            s_audio_entities,
                                            sizeof(s_audio_entities) / sizeof(s_audio_entities[0])));
    usbd_add_interface(USB_BUS_ID,
                       usbd_audio_init_intf(USB_BUS_ID, &s_as_mic_intf, 0x0100,
                                            s_audio_entities,
                                            sizeof(s_audio_entities) / sizeof(s_audio_entities[0])));
    usbd_add_interface(USB_BUS_ID,
                       usbd_audio_init_intf(USB_BUS_ID, &s_as_spk_intf, 0x0100,
                                            s_audio_entities,
                                            sizeof(s_audio_entities) / sizeof(s_audio_entities[0])));

    usb_audio_register_endpoints(USB_BUS_ID);
}

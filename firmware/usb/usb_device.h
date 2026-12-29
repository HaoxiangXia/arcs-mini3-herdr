#pragma once

#include <stdbool.h>
#include <stdint.h>

#define USB_BUS_ID            0U
#define USB_ADB_OUT_EP        0x02U
#define USB_ADB_IN_EP         0x82U
#define USB_AUDIO_IN_EP       0x83U
#define USB_AUDIO_OUT_EP      0x04U

#define USB_ADB_INTF_NUM      0U
#define USB_AUDIO_CTRL_INTF   1U
#define USB_AUDIO_MIC_INTF    2U
#define USB_AUDIO_SPK_INTF    3U

#define USB_AUDIO_SAMPLE_RATE 48000U
#define USB_AUDIO_CHANNELS    1U
#define USB_AUDIO_BITS        16U
#define USB_AUDIO_BYTES_MS    ((USB_AUDIO_SAMPLE_RATE / 1000U) * USB_AUDIO_CHANNELS * (USB_AUDIO_BITS / 8U))
#define USB_AUDIO_EP_MPS      128U

int usb_device_init(void);
void usb_device_disconnect(void);

void usb_descriptors_register(void);
void usb_audio_register_endpoints(uint8_t busid);
int usb_audio_init(void);
void usb_audio_on_disconnect(void);
bool usb_audio_is_mic_active(void);
bool usb_audio_is_spk_active(void);
void usb_audio_get_stats(uint32_t *spk_rx_pkts, uint32_t *spk_writes, int *spk_vol_db, bool *spk_muted,
                         uint32_t *mic_tx_pkts, uint32_t *mic_drops);
void usb_audio_set_mic_gate(bool enabled, int margin_db, uint16_t hold_ms, int min_open_db);
void usb_audio_get_mic_gate(bool *enabled, int *margin_db, uint16_t *hold_ms, int *min_open_db,
                            bool *is_open, uint32_t *last_rms, uint32_t *floor_rms, uint32_t *open_rms);

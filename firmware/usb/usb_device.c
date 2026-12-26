#define TAG "usb_dev"

#include "FreeRTOS.h"
#include "task.h"

#include "adb.h"
#include "adb_reboot.h"
#include "adb_shell.h"
#include "ClockManager.h"
#include "lisa_log.h"
#include "soc/chip.h"
#include "usb_device.h"
#include "usbd_core.h"

#define MUSB_POWER_OFFSET   0x01U
#define MUSB_DEVCTL_OFFSET  0x60U
#define MUSB_POWER_SOFTCONN 0x40U
#define MUSB_DEVCTL_SESSION 0x01U

static void usb_event_handler(uint8_t busid, uint8_t event)
{
    (void)busid;

    switch (event) {
    case USBD_EVENT_RESET:
    case USBD_EVENT_DISCONNECTED:
        usb_audio_on_disconnect();
        break;
    default:
        break;
    }
}

void usb_device_disconnect(void)
{
    usb_audio_on_disconnect();
    *(volatile uint8_t *)(USBC_BASE + MUSB_POWER_OFFSET) &= (uint8_t)~MUSB_POWER_SOFTCONN;
    *(volatile uint8_t *)(USBC_BASE + MUSB_DEVCTL_OFFSET) &= (uint8_t)~MUSB_DEVCTL_SESSION;
    vTaskDelay(pdMS_TO_TICKS(30));
}

int usb_device_init(void)
{
    /* Enable USB peripheral clock & PHY */
    IP_SYSCTRL->REG_PERI_CLK_CFG6.bit.ENA_USB_CLK = 0x1;
    IP_CMN_SYS->REG_USB_CTRL1.bit.USBPHY_OUTCLKSEL = 0x1;
    IP_CMN_SYS->REG_USB_CTRL1.bit.USBC_CFG_IDDIG = 0x1;
    IP_CMN_SYS->REG_USB_CTRL1.bit.UTMI_DATABUS16_8 = 0x1;

    /* Clean detach window before re-enumeration */
    *(volatile uint8_t *)(USBC_BASE + MUSB_POWER_OFFSET) &= (uint8_t)~MUSB_POWER_SOFTCONN;
    *(volatile uint8_t *)(USBC_BASE + MUSB_DEVCTL_OFFSET) &= (uint8_t)~MUSB_DEVCTL_SESSION;
    vTaskDelay(pdMS_TO_TICKS(20));

    /* MUST register descriptors & ADB interface BEFORE adb_init() */
    usb_descriptors_register();

    adb_init();
#if CONFIG_ADB_REBOOT
    adb_reboot_init();
#endif
#if CONFIG_ADB_SHELL
    adb_shell_init();
#endif

    if (usb_audio_init() != 0) {
        LISA_LOGE(TAG, "usb_audio_init failed");
        return -1;
    }

    if (usbd_initialize(USB_BUS_ID, USBC_BASE, usb_event_handler) != 0) {
        LISA_LOGE(TAG, "usbd_initialize failed");
        return -1;
    }

    vTaskDelay(pdMS_TO_TICKS(100));
    LISA_LOGI(TAG, "USB composite device started (ADB + UAC1 Mic/Spk)");
    return 0;
}

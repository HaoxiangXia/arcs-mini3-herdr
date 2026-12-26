#define TAG "main"

#include <stdbool.h>
#include "FreeRTOS.h"
#include "task.h"

#include "audio_hw.h"
#include "board.h"
#include "chip.h"
#include "esp_heap_caps.h"
#include "lisa_device.h"
#include "lisa_gpio.h"
#include "lisa_log.h"
#include "lisa_shell.h"
#include "ui_herdr.h"
#include "usb_device.h"

extern int boot_watchdog_feed(void);
extern void sys_platform_recovery(void);

#define POWER_OFF_HOLD_MS  3000U
#define RECOVERY_HOLD_MS   10000U
#define UI_DEFAULT_BRIGHT  80U

static lisa_device_t *s_gpiob;
static bool s_soft_off = false;
volatile bool g_ui_ready = false;

static void board_power_init(void)
{
    volatile uint32_t *aon_iomux =
        (volatile uint32_t *)&IP_AON_IOMUX->REG_PAD_AON_GPIOB_00.all + POWER_EN_PIN;
    *aon_iomux &= ~(0x1E00000u);

    s_gpiob = lisa_device_get("gpiob");
    if (s_gpiob && lisa_device_ready(s_gpiob)) {
        lisa_gpio_configure(s_gpiob, POWER_EN_PIN, LISA_GPIO_CONFIG_OUTPUT_HIGH);
        lisa_gpio_configure(s_gpiob, POWER_KEY_PIN, LISA_GPIO_CONFIG_INPUT_PULLUP);
    }
}

static void check_power_key(void)
{
    static bool s_key_armed = false;
    static bool s_pressing = false;
    static bool s_dimmed = false;
    static uint32_t s_press_start_ms = 0;

    if (!s_gpiob) {
        return;
    }

    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    int level = lisa_gpio_read_pin(s_gpiob, POWER_KEY_PIN);

    if (s_soft_off) {
        if (level == 0) {
            if (!s_pressing) {
                s_pressing = true;
                s_press_start_ms = now_ms;
            } else if ((uint32_t)(now_ms - s_press_start_ms) >= RECOVERY_HOLD_MS) {
                LISA_LOGI(TAG, "Power key held 10s (standby) -> entering recovery");
                sys_platform_recovery();
            }
        } else {
            if (s_pressing) {
                LISA_LOGI(TAG, "Power key released (standby) -> waking screen");
                lisa_gpio_write_pin(s_gpiob, POWER_EN_PIN, LISA_GPIO_HIGH);
                s_soft_off = false;
                s_dimmed = false;
                if (g_ui_ready) {
                    ui_herdr_set_brightness(UI_DEFAULT_BRIGHT);
                }
            }
            s_pressing = false;
            s_key_armed = true;
        }
        return;
    }

    if (level == 0) {
        if (!s_key_armed) {
            return;
        }
        if (!s_pressing) {
            s_pressing = true;
            s_dimmed = false;
            s_press_start_ms = now_ms;
            return;
        }
        uint32_t held_ms = (uint32_t)(now_ms - s_press_start_ms);
        if (held_ms >= RECOVERY_HOLD_MS) {
            LISA_LOGI(TAG, "Power key held 10s -> entering recovery");
            sys_platform_recovery();
        } else if (held_ms >= POWER_OFF_HOLD_MS && !s_dimmed) {
            s_dimmed = true;
            LISA_LOGI(TAG, "Power key held 3s -> release to power off, keep holding 10s for recovery");
            if (g_ui_ready) {
                ui_herdr_set_brightness(0);
            }
        }
    } else {
        if (s_pressing) {
            uint32_t held_ms = (uint32_t)(now_ms - s_press_start_ms);
            if (held_ms >= POWER_OFF_HOLD_MS) {
                LISA_LOGI(TAG, "Power key released after %lums -> soft power off", (unsigned long)held_ms);
                audio_hw_set_pa(false);
                if (g_ui_ready) {
                    ui_herdr_set_brightness(0);
                }
                lisa_gpio_write_pin(s_gpiob, POWER_EN_PIN, LISA_GPIO_LOW);
                s_soft_off = true;
            }
        }
        s_key_armed = true;
        s_pressing = false;
        s_dimmed = false;
    }
}

int main(void)
{
    board_power_init();
    boot_watchdog_feed();
    heap_caps_malloc_extmem_enable(16);

    LISA_LOGI(TAG, "ARCS-Mini3 Herdr DIY firmware starting...");

    /* Init shell & USB ADB+Audio FIRST so ADB is always reachable */
    lisa_shell_init();

    if (usb_device_init() != 0) {
        LISA_LOGE(TAG, "usb_device_init failed");
    }
    boot_watchdog_feed();

    if (audio_hw_init() != 0) {
        LISA_LOGE(TAG, "audio_hw_init failed");
    }
    boot_watchdog_feed();

    if (ui_herdr_init() == 0) {
        g_ui_ready = true;
    } else {
        LISA_LOGE(TAG, "ui_herdr_init failed");
    }
    boot_watchdog_feed();

    while (1) {
        boot_watchdog_feed();
        check_power_key();
        if (g_ui_ready && !s_soft_off) {
            ui_herdr_tick();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    return 0;
}

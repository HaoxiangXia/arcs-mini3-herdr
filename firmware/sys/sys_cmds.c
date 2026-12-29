#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "audio_hw.h"
#include "board.h"
#include "chip.h"
#include "lisa_device.h"
#include "shell.h"
#include "ui_herdr.h"
#include "usb_device.h"

static void sh_printf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    Shell *sh = shellGetCurrent();
    if (sh) {
        shellPrint(sh, "%s", buf);
    } else {
        printf("%s", buf);
    }
}

#define BOOT_INFO_REBOOT_CNT_MASK     0x000000FFu
#define BOOT_INFO_RECOVER_REASON_MASK 0x0000FF00u
#define BOOT_INFO_RECOVER_REASON_SOFT 0x00000100u
#define BOOT_INFO_HANDSHAKE_TIMEOUT   (1u << 29)
#define BOOT_INFO_WDT_FLAG            (1u << 30)
#define BOOT_INFO_RECOVERY_REQ        (1u << 31)
#define SYSTEM_SW_RESET_KEY           0xCAFE000Au

static void do_recovery_reset(void)
{
    uint32_t reset_cause = IP_AON_CTRL->REG_SYSRST_STATUS.all;
    IP_AON_CTRL->REG_SYSRST_STATUS.all = reset_cause;
    (void)IP_AON_CTRL->REG_SYSRST_STATUS.all;

    uint32_t boot_info = IP_AON_CTRL->REG_AON_DIG_RSVD4.all;
    boot_info &= ~(BOOT_INFO_REBOOT_CNT_MASK | BOOT_INFO_RECOVER_REASON_MASK |
                   BOOT_INFO_HANDSHAKE_TIMEOUT | BOOT_INFO_WDT_FLAG | BOOT_INFO_RECOVERY_REQ);
    boot_info |= BOOT_INFO_RECOVER_REASON_SOFT | BOOT_INFO_RECOVERY_REQ;
    IP_AON_CTRL->REG_AON_DIG_RSVD4.all = boot_info;
    (void)IP_AON_CTRL->REG_AON_DIG_RSVD4.all;
    __RWMB();

    IP_AON_IOMUX->REG_PAD_AON_GPIOB_03.all &= ~(0xFu << 21);
    IP_AON_IOMUX->REG_PAD_AON_GPIOB_03.all |= (0xEu << 21);
    (void)IP_AON_IOMUX->REG_PAD_AON_GPIOB_03.all;
    __RWMB();

    while (1) {
        IP_SYSCTRL->REG_SW_RESET_CP1.bit.CMNSW2CMN_RST_EN = 1;
        IP_SYSCTRL->REG_SW_RESET_CP1.bit.CMNSW2CP_RST_EN = 1;
        IP_SYSCTRL->REG_SW_RESET_CP1.bit.CMNSW2AP_RST_EN = 1;
        __RWMB();
        IP_SYSCTRL->REG_SW_RESET_CP0.all = SYSTEM_SW_RESET_KEY;
        __RWMB();
    }
}

void sys_platform_recovery(void)
{
    usb_device_disconnect();
    do_recovery_reset();
}

static void recovery_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(30));
    usb_device_disconnect();
    do_recovery_reset();
}

static int cmd_recovery(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    xTaskCreate(recovery_task, "rec", 1024, NULL, configMAX_PRIORITIES - 1, NULL);
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 recovery, cmd_recovery, enter recovery mode for USB flashing);

static bool parse_herdr_value(const char *arg, long limit, uint32_t *out)
{
    char *endp = NULL;
    errno = 0;
    long val = strtol(arg, &endp, 10);
    if (endp == arg || *endp != '\0' || errno == ERANGE) return false;
    if (val < 0) val = 0;
    if (val > limit) val = limit;
    *out = (uint32_t)val;
    return true;
}

/* Usage:
 *   herdr clear
 *   herdr set <idx:0..3> <working|idle|blocked|done|empty> <name> [skin] [tps_x10] [elapsed_s]
 */
static int cmd_herdr(int argc, char **argv)
{
    if (argc < 2) {
        sh_printf("Usage: herdr clear | herdr set <0..3> <working|idle|blocked|done|empty> <name> [skin] [tps_x10] [elapsed_s]\r\n");
        return -1;
    }

    if (strcmp(argv[1], "clear") == 0) {
        ui_herdr_clear();
        sh_printf("OK\r\n");
        return 0;
    }

    if (strcmp(argv[1], "set") == 0 && argc >= 5) {
        char *endp = NULL;
        errno = 0;
        long idx = strtol(argv[2], &endp, 10);
        if (argv[2][0] == '\0' || !endp || *endp != '\0' || errno == ERANGE ||
            idx < 0 || idx >= HERDR_MAX_AGENTS) {
            sh_printf("ERR: bad idx\r\n");
            return -1;
        }
        herdr_state_t st = ui_herdr_parse_state(argv[3]);
        const char *name = argv[4];
        pet_skin_t skin = (argc >= 6) ? pet_assets_parse_skin(argv[5]) : PET_SKIN_GEMINI;
        uint32_t tps_val = 0;
        uint32_t elapsed_s = 0;
        if (argc >= 7 && !parse_herdr_value(argv[6], 60000, &tps_val)) {
            sh_printf("ERR: bad tps\r\n");
            return -1;
        }
        if (argc >= 8 && !parse_herdr_value(argv[7], HERDR_MAX_ELAPSED_S, &elapsed_s)) {
            sh_printf("ERR: bad elapsed_s\r\n");
            return -1;
        }
        ui_herdr_set_agent((int)idx, st, name, skin, (uint16_t)tps_val, elapsed_s);
        sh_printf("OK\r\n");
        return 0;
    }

    sh_printf("ERR\r\n");
    return -1;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 herdr, cmd_herdr, update Herdr agent status on screen);

static int cmd_sysmon(int argc, char **argv)
{
    if (argc < 3) {
        sh_printf("Usage: sysmon <cpu_pct:0..100> <mem_pct:0..100>\r\n");
        return -1;
    }

    char *endp = NULL;
    errno = 0;
    long cpu = strtol(argv[1], &endp, 10);
    if (argv[1][0] == '\0' || !endp || *endp != '\0' || errno == ERANGE || cpu < 0 || cpu > 100) {
        sh_printf("ERR\r\n");
        return -1;
    }

    endp = NULL;
    errno = 0;
    long mem = strtol(argv[2], &endp, 10);
    if (argv[2][0] == '\0' || !endp || *endp != '\0' || errno == ERANGE || mem < 0 || mem > 100) {
        sh_printf("ERR\r\n");
        return -1;
    }

    ui_herdr_set_sysmon((uint8_t)cpu, (uint8_t)mem);
    sh_printf("OK\r\n");
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 sysmon, cmd_sysmon, update host CPU and memory percentage in header);

static int cmd_vol(int argc, char **argv)
{
    if (argc < 2) {
        sh_printf("Usage: vol <digital_db: -40..0>\r\n");
        return -1;
    }
    int db = atoi(argv[1]);
    if (db < -60) db = -60;
    if (db > 0) db = 0;
    int ret = audio_hw_set_play_gain((int8_t)db);
    sh_printf("vol=%d dB ret=%d\r\n", db, ret);
    return ret;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 vol, cmd_vol, set speaker digital gain in dB);

extern volatile bool g_ui_ready;

static int cmd_init_audio(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    int ret = audio_hw_init();
    sh_printf("audio_hw_init ret=%d\r\n", ret);
    return ret;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 init_audio, cmd_init_audio, initialize audio hardware);

static int cmd_init_ui(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    int ret = ui_herdr_init();
    if (ret == 0) {
        g_ui_ready = true;
    }
    sh_printf("ui_herdr_init ret=%d\r\n", ret);
    return ret;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 init_ui, cmd_init_ui, initialize LVGL Herdr screen);

static int cmd_bl(int argc, char **argv)
{
    if (argc < 2) {
        sh_printf("Usage: bl <0..100>\r\n");
        return -1;
    }
    int pct = atoi(argv[1]);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int ret = ui_herdr_set_brightness((uint8_t)pct);
    sh_printf("bl=%d ret=%d\r\n", pct, ret);
    return ret;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 bl, cmd_bl, set LCD backlight brightness 0..100);

static int cmd_micgain(int argc, char **argv)
{
    if (argc < 2) {
        sh_printf("Usage: micgain <analog_db: -12..36> [digital_db: -60..24]\r\n");
        return -1;
    }
    int a_db = atoi(argv[1]);
    int d_db = (argc >= 3) ? atoi(argv[2]) : 0;
    if (a_db < -12) a_db = -12;
    if (a_db > 36) a_db = 36;
    if (d_db < -60) d_db = -60;
    if (d_db > 24) d_db = 24;
    int ret = audio_hw_set_mic_gain((int8_t)a_db, (int8_t)d_db);
    sh_printf("micgain a=%d d=%d dB ret=%d\r\n", a_db, d_db, ret);
    return ret;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 micgain, cmd_micgain, set microphone analog/digital gain in dB);

static int cmd_micgate(int argc, char **argv)
{
    bool enabled = true;
    int margin_db = 11;
    uint16_t hold_ms = 450U;
    int min_open_db = -46;
    bool is_open = false;
    uint32_t last_rms = 0U;
    uint32_t floor_rms = 0U;
    uint32_t open_rms = 0U;
    usb_audio_get_mic_gate(&enabled, &margin_db, &hold_ms, &min_open_db,
                           &is_open, &last_rms, &floor_rms, &open_rms);

    if (argc < 2) {
        sh_printf("micgate en=%d margin=%d dB hold=%u ms min=%d dB state=%s rms=%lu floor=%lu open=%lu\r\n",
                  enabled ? 1 : 0, margin_db, (unsigned)hold_ms, min_open_db,
                  is_open ? "OPEN" : "CLOSED",
                  (unsigned long)last_rms, (unsigned long)floor_rms, (unsigned long)open_rms);
        return 0;
    }

    if (strcmp(argv[1], "on") == 0) {
        usb_audio_set_mic_gate(true, margin_db, hold_ms, min_open_db);
        sh_printf("micgate=ON margin=%d hold=%u min=%d\r\n", margin_db, (unsigned)hold_ms, min_open_db);
        return 0;
    }
    if (strcmp(argv[1], "off") == 0) {
        usb_audio_set_mic_gate(false, margin_db, hold_ms, min_open_db);
        sh_printf("micgate=OFF\r\n");
        return 0;
    }

    char *endp = NULL;
    errno = 0;
    long mdb = strtol(argv[1], &endp, 10);
    if (argv[1][0] == '\0' || !endp || *endp != '\0' || errno == ERANGE || mdb < 4 || mdb > 24) {
        sh_printf("Usage: micgate [on|off] | micgate <margin_db:4..24> [hold_ms:50..1000] [min_open_db:-55..-20]\r\n");
        return -1;
    }

    long hms = hold_ms;
    if (argc >= 3) {
        endp = NULL;
        errno = 0;
        hms = strtol(argv[2], &endp, 10);
        if (argv[2][0] == '\0' || !endp || *endp != '\0' || errno == ERANGE || hms < 50 || hms > 1000) {
            sh_printf("ERR: bad hold_ms (50..1000)\r\n");
            return -1;
        }
    }

    long mindb = min_open_db;
    if (argc >= 4) {
        endp = NULL;
        errno = 0;
        mindb = strtol(argv[3], &endp, 10);
        if (argv[3][0] == '\0' || !endp || *endp != '\0' || errno == ERANGE || mindb < -55 || mindb > -20) {
            sh_printf("ERR: bad min_open_db (-55..-20)\r\n");
            return -1;
        }
    }

    usb_audio_set_mic_gate(true, (int)mdb, (uint16_t)hms, (int)mindb);
    sh_printf("micgate=ON margin=%ld hold=%ld min=%ld\r\n", mdb, hms, mindb);
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 micgate, cmd_micgate, configure adaptive near-field mic noise gate);

static int cmd_diag(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    ui_herdr_diag_t d;
    ui_herdr_get_diag(&d);

    lisa_device_t *exgpioc = lisa_device_get(PA_MUTE_DEVICE_NAME);
    lisa_device_t *audio0 = lisa_device_get("audio0");
    bool exgpioc_rdy = (exgpioc && lisa_device_ready(exgpioc));
    bool audio0_rdy = (audio0 && lisa_device_ready(audio0));

    uint32_t spk_rx_pkts = 0;
    uint32_t spk_writes = 0;
    int spk_vol_db = 0;
    bool spk_muted = false;
    uint32_t mic_tx_pkts = 0;
    uint32_t mic_drops = 0;
    usb_audio_get_stats(&spk_rx_pkts, &spk_writes, &spk_vol_db, &spk_muted, &mic_tx_pkts, &mic_drops);

    sh_printf("ui_ready=%d disp=%d spi0=%d gpioa=%d gpiob=%d pwm0=%d\r\n",
              g_ui_ready ? 1 : 0, d.disp_ready ? 1 : 0, d.spi0_ready ? 1 : 0,
              d.gpioa_ready ? 1 : 0, d.gpiob_ready ? 1 : 0, d.pwm0_ready ? 1 : 0);
    sh_printf("attach_ret=%d blank_off_ret=%d bright_ret=%d caps=%ux%u ticks=%lu\r\n",
              d.attach_ret, d.blank_off_ret, d.bright_ret,
              (unsigned)d.caps_w, (unsigned)d.caps_h, (unsigned long)d.ticks);
    sh_printf("exgpioc=%d audio0=%d\r\n", exgpioc_rdy ? 1 : 0, audio0_rdy ? 1 : 0);
    sh_printf("spk_active=%d mic_active=%d spk_rx_pkts=%lu spk_writes=%lu spk_vol_db=%d spk_muted=%d mic_tx_pkts=%lu mic_drops=%lu\r\n",
              usb_audio_is_spk_active() ? 1 : 0, usb_audio_is_mic_active() ? 1 : 0,
              (unsigned long)spk_rx_pkts, (unsigned long)spk_writes,
              spk_vol_db, spk_muted ? 1 : 0,
              (unsigned long)mic_tx_pkts, (unsigned long)mic_drops);
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 diag, cmd_diag, dump UI and audio diagnostics);

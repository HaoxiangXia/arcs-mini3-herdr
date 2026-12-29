#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "pet_assets.h"

#define HERDR_MAX_AGENTS 4
#define HERDR_MAX_ELAPSED_S 359999U  /* 99h59m59s */

typedef enum {
    HERDR_STATE_EMPTY = 0,
    HERDR_STATE_IDLE,
    HERDR_STATE_WORKING,
    HERDR_STATE_BLOCKED,
    HERDR_STATE_DONE,
} herdr_state_t;

typedef struct {
    bool disp_ready;
    bool spi0_ready;
    bool gpioa_ready;
    bool gpiob_ready;
    bool pwm0_ready;
    int attach_ret;
    int blank_off_ret;
    int bright_ret;
    uint16_t caps_w;
    uint16_t caps_h;
    uint32_t ticks;
} ui_herdr_diag_t;

int ui_herdr_init(void);
void ui_herdr_tick(void);
void ui_herdr_clear(void);
void ui_herdr_set_agent(int idx, herdr_state_t state, const char *name, pet_skin_t skin,
                        uint16_t tps_x10, uint32_t elapsed_s);
void ui_herdr_set_sysmon(uint8_t cpu_pct, uint8_t mem_pct);
herdr_state_t ui_herdr_parse_state(const char *str);
void ui_herdr_get_diag(ui_herdr_diag_t *out);
int ui_herdr_set_brightness(uint8_t pct);

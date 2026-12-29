#define TAG "ui_herdr"

#include <stdio.h>
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

#include "board.h"
#include "pinmux.h"
#include "lisa_device.h"
#include "lisa_display.h"
#include "lisa_log.h"
#include "lv_port_disp.h"
#include "lvgl.h"
#include "ui_herdr.h"
#include "usb_device.h"

/* The board builds only Montserrat 14. Include LVGL's generated 12px font locally
 * for narrow cards when it isn't already enabled by the SDK configuration. */
#if !LV_FONT_MONTSERRAT_12
#undef LV_FONT_MONTSERRAT_12
#define LV_FONT_MONTSERRAT_12 1
#include "src/font/lv_font_montserrat_12.c"
#endif

typedef struct {
    uint32_t elapsed_base_s;
    uint32_t elapsed_base_ms;
    uint32_t zero_since_ms;
} herdr_timer_t;

typedef struct {
    herdr_state_t state;
    pet_skin_t skin;
    uint16_t tps_x10;
    herdr_timer_t timer;
    char name[16];
} herdr_agent_t;

typedef struct {
    herdr_state_t state;
    pet_skin_t skin;
    uint16_t tps_x10;
    uint16_t frame_idx;
    uint32_t accum_ms;
    int32_t angle_x10;
    bool is_logo;
    herdr_timer_t timer;
    uint32_t shown_elapsed_s;
    bool warned;
} slot_anim_t;

static bool s_inited = false;
static SemaphoreHandle_t s_ui_lock = NULL;
static lisa_device_t *s_disp = NULL;
static ui_herdr_diag_t s_diag = {
    .attach_ret = -999,
    .blank_off_ret = -999,
    .bright_ret = -999,
};
static herdr_agent_t s_agents[HERDR_MAX_AGENTS];
static slot_anim_t s_anim[HERDR_MAX_AGENTS];
static volatile bool s_dirty = true;
static uint8_t s_cpu_pct = 255U;
static uint8_t s_mem_pct = 255U;
static volatile bool s_sysmon_dirty = true;
static bool s_last_mic = false;
static bool s_last_spk = false;
static int s_last_active_count = -1;
static uint32_t s_last_tick_ms = 0;

static lv_obj_t *s_lbl_cpu = NULL;
static lv_obj_t *s_lbl_mem = NULL;
static lv_obj_t *s_lbl_spk = NULL;
static lv_obj_t *s_lbl_mic = NULL;
static lv_obj_t *s_lbl_empty = NULL;
static lv_obj_t *s_div_v = NULL;
static lv_obj_t *s_div_h = NULL;
static lv_obj_t *s_slot_box[HERDR_MAX_AGENTS];
static lv_obj_t *s_slot_img[HERDR_MAX_AGENTS];
static lv_obj_t *s_slot_dot[HERDR_MAX_AGENTS];
static lv_obj_t *s_slot_name[HERDR_MAX_AGENTS];
static lv_obj_t *s_slot_tps[HERDR_MAX_AGENTS];
static lv_obj_t *s_slot_stat[HERDR_MAX_AGENTS];

static const lv_coord_t s_slot_x[HERDR_MAX_AGENTS] = { 0, 121, 0, 121 };
static const lv_coord_t s_slot_y[HERDR_MAX_AGENTS] = { 22, 22, 132, 132 };

static lv_color_t state_color(herdr_state_t st)
{
    switch (st) {
    case HERDR_STATE_WORKING: return lv_color_hex(0x22D3EE); /* cyan */
    case HERDR_STATE_BLOCKED: return lv_color_hex(0xF59E0B); /* amber */
    case HERDR_STATE_DONE:    return lv_color_hex(0x22C55E); /* green */
    case HERDR_STATE_IDLE:    return lv_color_hex(0x64748B); /* slate */
    default:                  return lv_color_hex(0x334155);
    }
}

static lv_color_t skin_tps_color(pet_skin_t skin)
{
    switch (skin) {
    case PET_SKIN_GEMINI:   return lv_color_hex(0xC084FC); /* purple */
    case PET_SKIN_DEEPSEEK: return lv_color_hex(0x38BDF8); /* blue */
    case PET_SKIN_GPT:      return lv_color_hex(0xF8FAFC); /* white */
    case PET_SKIN_GLM:      return lv_color_hex(0x0F172A); /* black (on light pill) */
    default:                return lv_color_hex(0x22D3EE);
    }
}

static uint32_t ui_now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static uint32_t ui_elapsed_s(const herdr_timer_t *timer, uint32_t now_ms)
{
    uint32_t elapsed = timer->elapsed_base_s + (uint32_t)(now_ms - timer->elapsed_base_ms) / 1000U;
    return elapsed > HERDR_MAX_ELAPSED_S ? HERDR_MAX_ELAPSED_S : elapsed;
}

static float fast_sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
    float r = x > 1.0f ? x : 1.0f;
    for (int i = 0; i < 6; i++) {
        r = 0.5f * (r + x / r);
    }
    return r;
}

static float calc_speed_mult(herdr_state_t st, uint16_t tps_x10)
{
    switch (st) {
    case HERDR_STATE_BLOCKED:
        return 0.35f;
    case HERDR_STATE_IDLE:
    case HERDR_STATE_DONE:
        return 0.5f;
    case HERDR_STATE_WORKING: {
        if (tps_x10 == 0U) {
            return 1.6f;
        }
        float tps = (float)tps_x10 / 10.0f;
        float norm = (tps - 15.0f) / 245.0f;
        if (norm < 0.0f) norm = 0.0f;
        if (norm > 1.0f) norm = 1.0f;
        return 0.5f + 4.0f * fast_sqrtf(norm);
    }
    default:
        return 0.5f;
    }
}

herdr_state_t ui_herdr_parse_state(const char *str)
{
    if (!str) return HERDR_STATE_IDLE;
    if (strcmp(str, "working") == 0 || strcmp(str, "run") == 0) return HERDR_STATE_WORKING;
    if (strcmp(str, "blocked") == 0 || strcmp(str, "wait") == 0) return HERDR_STATE_BLOCKED;
    if (strcmp(str, "done") == 0) return HERDR_STATE_DONE;
    if (strcmp(str, "idle") == 0) return HERDR_STATE_IDLE;
    if (strcmp(str, "empty") == 0 || strcmp(str, "off") == 0) return HERDR_STATE_EMPTY;
    return HERDR_STATE_IDLE;
}

void ui_herdr_clear(void)
{
    if (s_ui_lock) xSemaphoreTake(s_ui_lock, portMAX_DELAY);
    memset(s_agents, 0, sizeof(s_agents));
    s_dirty = true;
    if (s_ui_lock) xSemaphoreGive(s_ui_lock);
}

static lv_color_t sysmon_color(uint8_t pct)
{
    if (pct > 100U) return lv_color_hex(0x64748B); /* slate: no data */
    if (pct >= 90U) return lv_color_hex(0xEF4444); /* red */
    if (pct >= 70U) return lv_color_hex(0xF59E0B); /* amber */
    return lv_color_hex(0xE2E8F0);                 /* light slate */
}

void ui_herdr_set_sysmon(uint8_t cpu_pct, uint8_t mem_pct)
{
    if (cpu_pct > 100U) cpu_pct = 100U;
    if (mem_pct > 100U) mem_pct = 100U;
    if (s_ui_lock) xSemaphoreTake(s_ui_lock, portMAX_DELAY);
    s_cpu_pct = cpu_pct;
    s_mem_pct = mem_pct;
    s_sysmon_dirty = true;
    if (s_ui_lock) xSemaphoreGive(s_ui_lock);
}

void ui_herdr_set_agent(int idx, herdr_state_t state, const char *name, pet_skin_t skin,
                        uint16_t tps_x10, uint32_t elapsed_s)
{
    if (idx < 0 || idx >= HERDR_MAX_AGENTS) return;
    if ((uint32_t)skin >= PET_SKIN_COUNT) skin = PET_SKIN_GEMINI;
    if (elapsed_s > HERDR_MAX_ELAPSED_S) elapsed_s = HERDR_MAX_ELAPSED_S;
    if (s_ui_lock) xSemaphoreTake(s_ui_lock, portMAX_DELAY);
    herdr_agent_t *agent = &s_agents[idx];
    uint32_t now_ms = ui_now_ms();
    if (state == HERDR_STATE_WORKING && tps_x10 == 0U) {
        /* A different run can take a working slot without passing through EMPTY.
         * Use the host's elapsed time on first sync or a jump beyond its 3s tolerance. */
        uint32_t expected = ui_elapsed_s(&agent->timer, now_ms);
        if (agent->state != HERDR_STATE_WORKING || elapsed_s > expected + 3U || expected > elapsed_s + 3U) {
            agent->timer.zero_since_ms = now_ms - elapsed_s * 1000U;
        } else if (agent->tps_x10 != 0U) {
            agent->timer.zero_since_ms = now_ms;
        }
    }
    agent->timer.elapsed_base_s = elapsed_s;
    agent->timer.elapsed_base_ms = now_ms;
    agent->state = state;
    agent->skin = skin;
    agent->tps_x10 = tps_x10;
    if (name) {
        strncpy(agent->name, name, sizeof(agent->name) - 1);
        agent->name[sizeof(agent->name) - 1] = '\0';
    } else {
        agent->name[0] = '\0';
    }
    s_dirty = true;
    if (s_ui_lock) xSemaphoreGive(s_ui_lock);
}

static void ui_build_screen(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    /* Match GIF composited background (#111827) for a completely seamless canvas */
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x111827), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Compact top header bar (240 x 22) with subtle 1px bottom hairline */
    lv_obj_t *hdr = lv_obj_create(scr);
    lv_obj_set_size(hdr, 240, 22);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x0D1320), LV_PART_MAIN);
    lv_obj_set_style_border_width(hdr, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(hdr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(hdr, 0, LV_PART_MAIN);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr_line = lv_obj_create(scr);
    lv_obj_set_size(hdr_line, 240, 1);
    lv_obj_set_pos(hdr_line, 0, 22);
    lv_obj_set_style_bg_color(hdr_line, lv_color_hex(0x263244), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(hdr_line, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(hdr_line, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(hdr_line, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(hdr_line, 0, LV_PART_MAIN);

    s_lbl_cpu = lv_label_create(hdr);
    lv_label_set_text(s_lbl_cpu, "CPU --%");
    lv_obj_set_style_text_color(s_lbl_cpu, lv_color_hex(0x64748B), LV_PART_MAIN);
    lv_obj_align(s_lbl_cpu, LV_ALIGN_LEFT_MID, 6, 0);

    s_lbl_mem = lv_label_create(hdr);
    lv_label_set_text(s_lbl_mem, "MEM --%");
    lv_obj_set_style_text_color(s_lbl_mem, lv_color_hex(0x64748B), LV_PART_MAIN);
    lv_obj_align(s_lbl_mem, LV_ALIGN_LEFT_MID, 80, 0);

    s_lbl_spk = lv_label_create(hdr);
    lv_label_set_text(s_lbl_spk, "SPK");
    lv_obj_set_style_text_color(s_lbl_spk, lv_color_hex(0x475569), LV_PART_MAIN);
    lv_obj_align(s_lbl_spk, LV_ALIGN_RIGHT_MID, -42, 0);

    s_lbl_mic = lv_label_create(hdr);
    lv_label_set_text(s_lbl_mic, "MIC");
    lv_obj_set_style_text_color(s_lbl_mic, lv_color_hex(0x475569), LV_PART_MAIN);
    lv_obj_align(s_lbl_mic, LV_ALIGN_RIGHT_MID, -8, 0);

    /* Empty placeholder */
    s_lbl_empty = lv_label_create(scr);
    lv_label_set_text(s_lbl_empty, "USB Audio Ready\nWaiting for Herdr...");
    lv_obj_set_style_text_color(s_lbl_empty, lv_color_hex(0x64748B), LV_PART_MAIN);
    lv_obj_set_style_text_align(s_lbl_empty, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(s_lbl_empty, LV_ALIGN_CENTER, 0, 10);

    /* Subtle interior hairline dividers (crosshair / vertical split, no outer box) */
    s_div_v = lv_obj_create(scr);
    lv_obj_set_size(s_div_v, 1, 206);
    lv_obj_set_pos(s_div_v, 120, 28);
    lv_obj_set_style_bg_color(s_div_v, lv_color_hex(0x263244), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_div_v, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_div_v, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_div_v, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_div_v, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_div_v, LV_OBJ_FLAG_HIDDEN);

    s_div_h = lv_obj_create(scr);
    lv_obj_set_size(s_div_h, 228, 1);
    lv_obj_set_pos(s_div_h, 6, 131);
    lv_obj_set_style_bg_color(s_div_h, lv_color_hex(0x263244), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_div_h, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_div_h, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_div_h, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_div_h, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_div_h, LV_OBJ_FLAG_HIDDEN);

    /* Frameless transparent pet cells */
    for (int i = 0; i < HERDR_MAX_AGENTS; i++) {
        lv_obj_t *cell = lv_obj_create(scr);
        lv_obj_set_size(cell, 119, 108);
        lv_obj_set_pos(cell, s_slot_x[i], s_slot_y[i]);
        lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(cell, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(cell, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(cell, 0, LV_PART_MAIN);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *img = lv_img_create(cell);
        const lv_img_dsc_t *f0 = pet_assets_get_frame(PET_SKIN_GEMINI, 0);
        if (f0) {
            lv_img_set_src(img, f0);
        }
        lv_obj_set_size(img, PET_FRAME_W, PET_FRAME_H);
        lv_img_set_pivot(img, PET_FRAME_W / 2, PET_FRAME_H / 2);
        lv_img_set_antialias(img, true);
        lv_img_set_zoom(img, 256);
        lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 2);

        lv_obj_t *dot = lv_obj_create(cell);
        lv_obj_set_size(dot, 6, 6);
        lv_obj_align(dot, LV_ALIGN_TOP_LEFT, 6, 6);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_border_width(dot, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0x64748B), LV_PART_MAIN);

        lv_obj_t *name = lv_label_create(cell);
        lv_label_set_long_mode(name, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(name, 98);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 15, 2);
        lv_obj_set_style_text_color(name, lv_color_hex(0xE2E8F0), LV_PART_MAIN);

        lv_obj_t *tps = lv_label_create(cell);
        lv_label_set_text(tps, "");
        lv_obj_align(tps, LV_ALIGN_BOTTOM_LEFT, 6, -2);
        lv_obj_set_style_radius(tps, 3, LV_PART_MAIN);
        lv_obj_set_style_bg_color(tps, lv_color_hex(0xE2E8F0), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(tps, LV_OPA_TRANSP, LV_PART_MAIN);

        lv_obj_t *stat = lv_label_create(cell);
        lv_label_set_text(stat, "");
        lv_obj_align(stat, LV_ALIGN_BOTTOM_RIGHT, -6, -2);
        lv_obj_set_style_bg_opa(stat, LV_OPA_TRANSP, LV_PART_MAIN);

        s_slot_box[i] = cell;
        s_slot_img[i] = img;
        s_slot_dot[i] = dot;
        s_slot_name[i] = name;
        s_slot_tps[i] = tps;
        s_slot_stat[i] = stat;
    }

    lv_scr_load(scr);
}

static void ui_apply_dividers(int active_count)
{
    if (active_count <= 1) {
        lv_obj_add_flag(s_div_v, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_div_h, LV_OBJ_FLAG_HIDDEN);
    } else if (active_count == 2) {
        lv_obj_set_size(s_div_v, 1, 206);
        lv_obj_set_pos(s_div_v, 120, 28);
        lv_obj_clear_flag(s_div_v, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_div_h, LV_OBJ_FLAG_HIDDEN);
    } else if (active_count == 3) {
        lv_obj_set_size(s_div_v, 1, 103);
        lv_obj_set_pos(s_div_v, 120, 28);
        lv_obj_clear_flag(s_div_v, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_div_h, 228, 1);
        lv_obj_set_pos(s_div_h, 6, 131);
        lv_obj_clear_flag(s_div_h, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_set_size(s_div_v, 1, 206);
        lv_obj_set_pos(s_div_v, 120, 28);
        lv_obj_clear_flag(s_div_v, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_div_h, 228, 1);
        lv_obj_set_pos(s_div_h, 6, 131);
        lv_obj_clear_flag(s_div_h, LV_OBJ_FLAG_HIDDEN);
    }
}

static void ui_apply_card_layout(int slot_idx, int rank, int active_count)
{
    lv_obj_t *cell = s_slot_box[slot_idx];
    lv_obj_t *img = s_slot_img[slot_idx];
    lv_obj_t *name = s_slot_name[slot_idx];

    if (active_count == 1) {
        lv_obj_set_size(cell, 240, 218);
        lv_obj_set_pos(cell, 0, 22);
        lv_img_set_zoom(img, 460); /* ~1.8x centered close-up */
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 2);
        lv_obj_set_width(name, 216);
    } else if (active_count == 2) {
        lv_obj_set_size(cell, 119, 218);
        lv_obj_set_pos(cell, (rank == 0) ? 0 : 121, 22);
        lv_img_set_zoom(img, 294); /* ~1.15x */
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 2);
        lv_obj_set_width(name, 98);
    } else if (active_count == 3) {
        if (rank == 0) {
            lv_obj_set_size(cell, 119, 108);
            lv_obj_set_pos(cell, 0, 22);
            lv_obj_set_width(name, 98);
        } else if (rank == 1) {
            lv_obj_set_size(cell, 119, 108);
            lv_obj_set_pos(cell, 121, 22);
            lv_obj_set_width(name, 98);
        } else {
            lv_obj_set_size(cell, 240, 108);
            lv_obj_set_pos(cell, 0, 132);
            lv_obj_set_width(name, 216);
        }
        lv_img_set_zoom(img, 256);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 2);
    } else {
        lv_obj_set_size(cell, 119, 108);
        lv_obj_set_pos(cell, s_slot_x[rank], s_slot_y[rank]);
        lv_img_set_zoom(img, 256);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 2);
        lv_obj_set_width(name, 98);
    }
}

static void ui_apply_tps(int i, const herdr_agent_t *agent)
{
    lv_obj_t *tps = s_slot_tps[i];
    uint16_t value = agent->state == HERDR_STATE_EMPTY ? 0U : agent->tps_x10;
    bool pill = value != 0U && agent->skin == PET_SKIN_GLM;
    char buf[12];
    const char *text = value ? "<1t/s" : "";
    if (value >= 5U) {
        snprintf(buf, sizeof(buf), "%ut/s", (unsigned)((value + 5U) / 10U));
        text = buf;
    }
    if (strcmp(lv_label_get_text(tps), text) != 0) lv_label_set_text(tps, text);
    lv_obj_set_style_text_color(tps, skin_tps_color(agent->skin), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(tps, pill ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(tps, pill ? 3 : 0, LV_PART_MAIN);

    /* Montserrat 12 fits even the widest GLM pill (47 + 6) and timer (53) in 119 - 12 px. */
    bool narrow = lv_obj_get_style_width(s_slot_box[i], LV_PART_MAIN) == 119;
    const lv_font_t *font = narrow && agent->state == HERDR_STATE_WORKING
                          ? &lv_font_montserrat_12 : LV_FONT_DEFAULT;
    if (lv_obj_get_style_text_font(tps, LV_PART_MAIN) != font) {
        lv_obj_set_style_text_font(tps, font, LV_PART_MAIN);
        lv_obj_set_style_text_font(s_slot_stat[i], font, LV_PART_MAIN);
    }
}

static void ui_update_timer(int i, uint32_t now_ms)
{
    slot_anim_t *slot = &s_anim[i];
    const herdr_timer_t *timer = &slot->timer;
    uint32_t elapsed = ui_elapsed_s(timer, now_ms);
    bool warn = slot->tps_x10 == 0U && elapsed >= 60U &&
                (uint32_t)(now_ms - timer->zero_since_ms) >= 60000U;
    if (slot->shown_elapsed_s == UINT32_MAX || slot->warned != warn) {
        lv_obj_set_style_text_color(s_slot_stat[i],
            warn ? lv_color_hex(0xFBBF24) : state_color(HERDR_STATE_WORKING), LV_PART_MAIN);
        slot->warned = warn;
    }

    /* In the hours format only the minutes are visible. */
    if (elapsed >= 3600U) elapsed -= elapsed % 60U;
    if (slot->shown_elapsed_s == elapsed) return;
    slot->shown_elapsed_s = elapsed;
    char buf[12];
    if (elapsed < 60U) {
        snprintf(buf, sizeof(buf), "%us", (unsigned)elapsed);
    } else if (elapsed < 3600U) {
        snprintf(buf, sizeof(buf), "%um%02us", (unsigned)(elapsed / 60U), (unsigned)(elapsed % 60U));
    } else {
        snprintf(buf, sizeof(buf), "%uh%02um", (unsigned)(elapsed / 3600U), (unsigned)(elapsed / 60U % 60U));
    }
    lv_label_set_text(s_slot_stat[i], buf);
}

static void ui_apply_updates(void)
{
    bool spk = usb_audio_is_spk_active();
    bool mic = usb_audio_is_mic_active();

    if (spk != s_last_spk) {
        s_last_spk = spk;
        lv_obj_set_style_text_color(s_lbl_spk,
            spk ? lv_color_hex(0x38BDF8) : lv_color_hex(0x475569), LV_PART_MAIN);
    }
    if (mic != s_last_mic) {
        s_last_mic = mic;
        lv_obj_set_style_text_color(s_lbl_mic,
            mic ? lv_color_hex(0xFB7185) : lv_color_hex(0x475569), LV_PART_MAIN);
    }

    if (s_sysmon_dirty) {
        uint8_t cpu = 255U;
        uint8_t mem = 255U;
        if (s_ui_lock) xSemaphoreTake(s_ui_lock, portMAX_DELAY);
        cpu = s_cpu_pct;
        mem = s_mem_pct;
        s_sysmon_dirty = false;
        if (s_ui_lock) xSemaphoreGive(s_ui_lock);

        char sbuf[16];
        if (cpu <= 100U) {
            snprintf(sbuf, sizeof(sbuf), "CPU %u%%", (unsigned)cpu);
        } else {
            snprintf(sbuf, sizeof(sbuf), "CPU --%%");
        }
        lv_label_set_text(s_lbl_cpu, sbuf);
        lv_obj_set_style_text_color(s_lbl_cpu, sysmon_color(cpu), LV_PART_MAIN);

        if (mem <= 100U) {
            snprintf(sbuf, sizeof(sbuf), "MEM %u%%", (unsigned)mem);
        } else {
            snprintf(sbuf, sizeof(sbuf), "MEM --%%");
        }
        lv_label_set_text(s_lbl_mem, sbuf);
        lv_obj_set_style_text_color(s_lbl_mem, sysmon_color(mem), LV_PART_MAIN);
    }

    if (!s_dirty) {
        return;
    }

    herdr_agent_t snap[HERDR_MAX_AGENTS];
    if (s_ui_lock) xSemaphoreTake(s_ui_lock, portMAX_DELAY);
    memcpy(snap, s_agents, sizeof(snap));
    s_dirty = false;
    if (s_ui_lock) xSemaphoreGive(s_ui_lock);

    int active_count = 0;
    for (int i = 0; i < HERDR_MAX_AGENTS; i++) {
        if (snap[i].state != HERDR_STATE_EMPTY) {
            active_count++;
        }
    }

    ui_apply_dividers(active_count);

    int rank = 0;
    for (int i = 0; i < HERDR_MAX_AGENTS; i++) {
        if (s_anim[i].state != snap[i].state) {
            if (snap[i].state == HERDR_STATE_WORKING) {
                s_anim[i].shown_elapsed_s = UINT32_MAX;
            } else if (snap[i].state == HERDR_STATE_BLOCKED) {
                lv_label_set_text(s_slot_stat[i], "WAIT");
                lv_obj_set_style_text_color(s_slot_stat[i], state_color(snap[i].state), LV_PART_MAIN);
            } else if (s_anim[i].state == HERDR_STATE_WORKING || s_anim[i].state == HERDR_STATE_BLOCKED) {
                lv_label_set_text(s_slot_stat[i], "");
            }
        }
        if (snap[i].state == HERDR_STATE_EMPTY) {
            if (s_anim[i].state != HERDR_STATE_EMPTY) ui_apply_tps(i, &snap[i]);
            s_anim[i].state = HERDR_STATE_EMPTY;
            lv_obj_add_flag(s_slot_box[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        lv_obj_clear_flag(s_slot_box[i], LV_OBJ_FLAG_HIDDEN);

        bool skin_changed = (s_anim[i].skin != snap[i].skin) ||
                            (s_anim[i].state == HERDR_STATE_EMPTY);
        s_anim[i].state = snap[i].state;
        s_anim[i].skin = snap[i].skin;
        s_anim[i].tps_x10 = snap[i].tps_x10;
        s_anim[i].timer = snap[i].timer;
        if (skin_changed) {
            s_anim[i].frame_idx = 0;
            s_anim[i].accum_ms = 0;
            s_anim[i].angle_x10 = 0;
            s_anim[i].is_logo = pet_assets_is_logo(snap[i].skin);
            const lv_img_dsc_t *f0 = pet_assets_get_frame(snap[i].skin, 0);
            if (f0) {
                lv_img_set_src(s_slot_img[i], f0);
                lv_obj_set_size(s_slot_img[i], f0->header.w, f0->header.h);
                lv_img_set_pivot(s_slot_img[i], f0->header.w / 2, f0->header.h / 2);
            }
            lv_img_set_angle(s_slot_img[i], 0);
        }

        ui_apply_card_layout(i, rank++, active_count);

        lv_color_t col = state_color(snap[i].state);
        lv_obj_set_style_bg_color(s_slot_dot[i], col, LV_PART_MAIN);
        lv_label_set_text(s_slot_name[i], snap[i].name[0] ? snap[i].name : "agent");

        ui_apply_tps(i, &snap[i]);
    }

    s_last_active_count = active_count;
    if (active_count == 0) {
        lv_obj_clear_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);
    }
}

static void ui_step_animations(uint32_t now_ms)
{
    uint32_t dt_ms = (s_last_tick_ms == 0U) ? 20U : (now_ms - s_last_tick_ms);
    s_last_tick_ms = now_ms;
    if (dt_ms == 0U) dt_ms = 1U;
    if (dt_ms > 200U) dt_ms = 200U;

    for (int i = 0; i < HERDR_MAX_AGENTS; i++) {
        if (s_anim[i].state == HERDR_STATE_EMPTY) {
            continue;
        }
        if (s_anim[i].is_logo) {
            uint16_t step_interval = pet_assets_base_delay_ms(s_anim[i].skin);
            if (step_interval < 20U) step_interval = 20U;
            s_anim[i].accum_ms += dt_ms;
            if (s_anim[i].accum_ms < step_interval) {
                continue;
            }
            uint32_t step_ms = s_anim[i].accum_ms;
            s_anim[i].accum_ms = 0U;

            if (s_anim[i].state == HERDR_STATE_WORKING || s_anim[i].state == HERDR_STATE_BLOCKED) {
                float mult = calc_speed_mult(s_anim[i].state, s_anim[i].tps_x10);
                /* 90 deg/s base (900 in 0.1-deg units): ~31 deg/s blocked, ~45..405 deg/s working */
                int32_t delta_x10 = (int32_t)(900.0f * mult * (float)step_ms / 1000.0f);
                if (delta_x10 < 1) delta_x10 = 1;
                s_anim[i].angle_x10 = (s_anim[i].angle_x10 + delta_x10) % 3600;
                lv_img_set_angle(s_slot_img[i], (int16_t)s_anim[i].angle_x10);
            } else if (s_anim[i].angle_x10 != 0) {
                /* IDLE / DONE: smoothly return upright to 0 deg along the shortest arc */
                int32_t step_x10 = (int32_t)(3600U * step_ms / 1000U);
                if (step_x10 < 10) step_x10 = 10;
                if (s_anim[i].angle_x10 <= 1800) {
                    s_anim[i].angle_x10 -= step_x10;
                    if (s_anim[i].angle_x10 < 0) s_anim[i].angle_x10 = 0;
                } else {
                    s_anim[i].angle_x10 += step_x10;
                    if (s_anim[i].angle_x10 >= 3600) s_anim[i].angle_x10 = 0;
                }
                lv_img_set_angle(s_slot_img[i], (int16_t)s_anim[i].angle_x10);
            }
            continue;
        }

        uint16_t count = pet_assets_frame_count(s_anim[i].skin);
        if (count <= 1U) {
            continue;
        }
        uint16_t base_delay = pet_assets_base_delay_ms(s_anim[i].skin);
        float mult = calc_speed_mult(s_anim[i].state, s_anim[i].tps_x10);
        uint32_t delay_ms = (uint32_t)((float)base_delay / mult);
        if (delay_ms < 20U) delay_ms = 20U;
        if (delay_ms > 260U) delay_ms = 260U;

        s_anim[i].accum_ms += dt_ms;
        if (s_anim[i].accum_ms >= delay_ms) {
            s_anim[i].accum_ms %= delay_ms;
            s_anim[i].frame_idx = (uint16_t)((s_anim[i].frame_idx + 1U) % count);
            const lv_img_dsc_t *f = pet_assets_get_frame(s_anim[i].skin, s_anim[i].frame_idx);
            if (f) {
                lv_img_set_src(s_slot_img[i], f);
            }
        }
    }
}

static int ui_attach_display_bus(lisa_device_t *disp)
{
    lisa_device_t *spi0 = lisa_device_get("spi0");
    lisa_device_t *gpioa = lisa_device_get("gpioa");
    lisa_device_t *gpiob = lisa_device_get("gpiob");
    lisa_device_t *pwm0 = lisa_device_get("pwm0");
    s_diag.spi0_ready = (spi0 && lisa_device_ready(spi0));
    s_diag.gpioa_ready = (gpioa && lisa_device_ready(gpioa));
    s_diag.gpiob_ready = (gpiob && lisa_device_ready(gpiob));
    s_diag.pwm0_ready = (pwm0 && lisa_device_ready(pwm0));
    if (!s_diag.spi0_ready || !s_diag.gpioa_ready || !s_diag.gpiob_ready) {
        LISA_LOGE(TAG, "display bus deps not ready");
        return -1;
    }

    lisa_display_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bus_type = LISA_DISPLAY_BUS_SPI_4WIRE;
    cfg.bus_config.spi_4wire.spi_dev = spi0;
    cfg.bus_config.spi_4wire.spi_freq = 50 * 1000 * 1000;
    cfg.bus_config.spi_4wire.cs_gpio = gpioa;
    cfg.bus_config.spi_4wire.cs_pin = LCD_CS_PIN;
    cfg.bus_config.spi_4wire.dc_gpio = gpioa;
    cfg.bus_config.spi_4wire.dc_pin = LCD_CD_PIN;
#ifdef CONFIG_LISA_DISPLAY_TE_SYNC
    cfg.te_gpio = gpioa;
    cfg.te_pin = LCD_TE_PIN;
#endif
    cfg.backlight.type = LISA_DISPLAY_BACKLIGHT_TYPE_PWM;
    cfg.backlight.blacklight_polarity = LISA_DISPLAY_BLACKLIGHT_POLARITY_HIGH;
    cfg.backlight.config.pwm.dev = pwm0;
    cfg.backlight.config.pwm.channel = 1;
    cfg.backlight.config.pwm.freq = 2000;
    cfg.rst_gpio = gpiob;
    cfg.rst_pin = LCD_RST_PIN;

    return lisa_display_attach_bus(disp, &cfg);
}

void ui_herdr_get_diag(ui_herdr_diag_t *out)
{
    if (!out) return;
    *out = s_diag;
}

int ui_herdr_set_brightness(uint8_t pct)
{
    if (!s_disp) return -1;
    if (pct > 100) pct = 100;
    int ret = lisa_display_set_brightness(s_disp, pct);
    s_diag.bright_ret = ret;
    return ret;
}

int ui_herdr_init(void)
{
    if (s_inited) {
        LISA_LOGI(TAG, "ui already initialized");
        return 0;
    }

    memset(&s_diag, 0, sizeof(s_diag));
    s_diag.attach_ret = -999;
    s_diag.blank_off_ret = -999;
    s_diag.bright_ret = -999;
    memset(s_anim, 0, sizeof(s_anim));
    s_last_tick_ms = 0;
    s_last_active_count = -1;

    if (!s_ui_lock) {
        s_ui_lock = xSemaphoreCreateMutex();
    }
    memset(s_agents, 0, sizeof(s_agents));

    lisa_device_t *disp = lisa_device_get("display");
    s_diag.disp_ready = (disp && lisa_device_ready(disp));
    if (!s_diag.disp_ready) {
        LISA_LOGE(TAG, "display device not ready");
        return -1;
    }

    s_diag.attach_ret = ui_attach_display_bus(disp);
    if (s_diag.attach_ret != 0) {
        LISA_LOGE(TAG, "lisa_display_attach_bus failed: %d", s_diag.attach_ret);
        return -1;
    }
    s_disp = disp;

    lisa_display_capabilities_t caps = {0};
    if (lisa_display_get_capabilities(disp, &caps) == 0) {
        s_diag.caps_w = caps.width;
        s_diag.caps_h = caps.height;
    }

    lv_init();
    lv_port_disp_init(disp);
    lisa_display_blanking_on(disp);
    ui_build_screen();
    ui_apply_updates();
    lv_task_handler();
    s_diag.blank_off_ret = lisa_display_blanking_off(disp);
    s_diag.bright_ret = lisa_display_set_brightness(disp, 80);

    s_inited = true;
    LISA_LOGI(TAG, "LVGL Herdr 2x2 pet UI ready (%ux%u)", s_diag.caps_w, s_diag.caps_h);
    return 0;
}

void ui_herdr_tick(void)
{
    s_diag.ticks++;
    ui_apply_updates();
    uint32_t now_ms = ui_now_ms();
    for (int i = 0; i < HERDR_MAX_AGENTS; i++) {
        if (s_anim[i].state == HERDR_STATE_WORKING) ui_update_timer(i, now_ms);
    }
    ui_step_animations(now_ms);
    lv_task_handler();
}

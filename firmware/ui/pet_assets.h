#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#define PET_FRAME_W 92U
#define PET_FRAME_H 86U
#define PET_LOGO_SIZE 86U

typedef enum {
    PET_SKIN_GEMINI = 0,
    PET_SKIN_DEEPSEEK = 1,
    PET_SKIN_GPT = 2,
    PET_SKIN_GLM = 3,
    PET_SKIN_CLAUDE = 4,
    PET_SKIN_QWEN = 5,
    PET_SKIN_KIMI = 6,
    PET_SKIN_MINIMAX = 7,
    PET_SKIN_GROK = 8,
    PET_SKIN_DOUBAO = 9,
    PET_SKIN_MISTRAL = 10,
    PET_SKIN_LLAMA = 11,
    PET_SKIN_COUNT = 12,
} pet_skin_t;

const lv_img_dsc_t *pet_assets_get_frame(pet_skin_t skin, uint16_t frame_idx);
uint16_t pet_assets_frame_count(pet_skin_t skin);
uint16_t pet_assets_base_delay_ms(pet_skin_t skin);
bool pet_assets_is_logo(pet_skin_t skin);
pet_skin_t pet_assets_parse_skin(const char *str);

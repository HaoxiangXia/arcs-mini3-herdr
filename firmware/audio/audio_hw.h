#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef void (*audio_mic_cb_t)(const int16_t *mono_pcm, uint32_t samples);

int audio_hw_init(void);
void audio_hw_set_mic_cb(audio_mic_cb_t cb);
void audio_hw_set_pa(bool enable);
int audio_hw_play_write(const int16_t *mono_pcm, uint32_t samples);
int audio_hw_set_play_gain(int8_t digital_db);
int audio_hw_set_mic_gain(int8_t analog_db, int8_t digital_db);

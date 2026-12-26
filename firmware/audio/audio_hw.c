#define TAG "audio_hw"

#include <stddef.h>
#include "audio_hw.h"
#include "board.h"
#include "lisa_audio.h"
#include "lisa_device.h"
#include "lisa_gpio.h"
#include "lisa_log.h"

#define AUDIO_SAMPLE_RATE   LISA_AUDIO_RATE_48K
#define AUDIO_PLAY_BUFS     8U
#define AUDIO_PLAY_SAMPLES  480U

static lisa_device_t *s_audio_dev = NULL;
static lisa_device_t *s_pa_gpio = NULL;
static bool s_pa_enabled = false;
static audio_mic_cb_t s_mic_cb = NULL;

static int16_t s_mono_scratch[512];

static void audio_record_callback(const lisa_audio_event_t *event, void *user_data)
{
    (void)user_data;

    if (!event || !event->record_buffer || event->record_samples == 0 || !s_mic_cb) {
        return;
    }

    /* Stereo ADC DMA frame: event->record_samples is total int16_t samples across L+R.
     * L = physical mic (ch0), R = ref (ch1). Extract L. */
    const int16_t *stereo = (const int16_t *)event->record_buffer;
    uint32_t frames = event->record_samples / 2U;
    if (frames > (sizeof(s_mono_scratch) / sizeof(s_mono_scratch[0]))) {
        frames = sizeof(s_mono_scratch) / sizeof(s_mono_scratch[0]);
    }

    for (uint32_t i = 0; i < frames; i++) {
        s_mono_scratch[i] = stereo[i * 2U];
    }

    s_mic_cb(s_mono_scratch, frames);
}

void audio_hw_set_mic_cb(audio_mic_cb_t cb)
{
    s_mic_cb = cb;
}

void audio_hw_set_pa(bool enable)
{
    if (!s_pa_gpio) {
        s_pa_gpio = lisa_device_get(PA_MUTE_DEVICE_NAME);
        if (s_pa_gpio && lisa_device_ready(s_pa_gpio)) {
            lisa_gpio_configure(s_pa_gpio, PA_MUTE_PIN, LISA_GPIO_CONFIG_OUTPUT_LOW);
        } else {
            s_pa_gpio = NULL;
            return;
        }
    }

    if (s_pa_enabled == enable) {
        return;
    }

    /* PA_MUTE_ACTIVE_LEVEL is 0 (LOW = mute, HIGH = unmute). */
    int level = enable ? (PA_MUTE_ACTIVE_LEVEL ? 0 : 1) : PA_MUTE_ACTIVE_LEVEL;
    lisa_gpio_write_pin(s_pa_gpio, PA_MUTE_PIN, level);
    s_pa_enabled = enable;
}

int audio_hw_play_write(const int16_t *mono_pcm, uint32_t samples)
{
    if (!s_audio_dev || !mono_pcm || samples == 0) {
        return -1;
    }
    return lisa_audio_play_write(s_audio_dev, mono_pcm, samples);
}

int audio_hw_set_play_gain(int8_t digital_db)
{
    if (!s_audio_dev) {
        return -1;
    }
    lisa_audio_gain_t gain = {
        .analog_gain = -2,
        .digital_gain = digital_db,
    };
    return lisa_audio_play_set_gain(s_audio_dev, &gain);
}

int audio_hw_set_mic_gain(int8_t analog_db, int8_t digital_db)
{
    if (!s_audio_dev) {
        return -1;
    }
    lisa_audio_gain_t gain = {
        .analog_gain = analog_db,
        .digital_gain = digital_db,
    };
    return lisa_audio_record_set_gain(s_audio_dev, &gain);
}

int audio_hw_init(void)
{
    s_audio_dev = lisa_device_get("audio0");
    if (!s_audio_dev) {
        LISA_LOGE(TAG, "audio0 device not found");
        return -1;
    }

    audio_hw_set_pa(false);

    int ret = lisa_audio_register_callback(s_audio_dev, audio_record_callback, NULL);
    if (ret != LISA_DEVICE_OK) {
        LISA_LOGE(TAG, "register callback failed: %d", ret);
        return ret;
    }

    lisa_audio_record_config_t rec_cfg = {
        .format = {
            .sample_rate = AUDIO_SAMPLE_RATE,
            .channels = LISA_AUDIO_CH_STEREO,
            .sample_bits = LISA_AUDIO_BIT_16,
        },
        .gain_l = {
            .analog_gain = 22,
            .digital_gain = 0,
        },
        .gain_r = {
            .analog_gain = 26,
            .digital_gain = 0,
        },
        .enable_hpf = true,
        .differential_input = true,
    };

    ret = lisa_audio_record_config(s_audio_dev, &rec_cfg);
    if (ret != LISA_DEVICE_OK) {
        LISA_LOGE(TAG, "record config failed: %d", ret);
        return ret;
    }

    ret = lisa_audio_record_start(s_audio_dev);
    if (ret != LISA_DEVICE_OK) {
        LISA_LOGE(TAG, "record start failed: %d", ret);
        return ret;
    }

    lisa_audio_play_config_t play_cfg = {
        .format = {
            .sample_rate = AUDIO_SAMPLE_RATE,
            .channels = LISA_AUDIO_CH_LEFT,
            .sample_bits = LISA_AUDIO_BIT_16,
        },
        .gain = {
            .analog_gain = -2,
            .digital_gain = -16,
        },
        .buffer_count = AUDIO_PLAY_BUFS,
        .buffer_samples = AUDIO_PLAY_SAMPLES,
    };

    ret = lisa_audio_play_config(s_audio_dev, &play_cfg);
    if (ret != LISA_DEVICE_OK) {
        LISA_LOGE(TAG, "play config failed: %d", ret);
        return ret;
    }

    ret = lisa_audio_play_start(s_audio_dev);
    if (ret != LISA_DEVICE_OK) {
        LISA_LOGE(TAG, "play start failed: %d", ret);
        return ret;
    }

    LISA_LOGI(TAG, "audio0 ready (48kHz 16-bit full-duplex)");
    return 0;
}

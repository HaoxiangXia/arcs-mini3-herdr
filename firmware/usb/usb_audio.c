#define TAG "usb_audio"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

#include "audio_hw.h"
#include "lisa_log.h"
#include "lisa_mem.h"
#include "usb_device.h"
#include "usbd_core.h"
#include "usbd_audio.h"

/* Ring buffers (PSRAM) - 48kHz 16-bit mono = 96 bytes/ms */
#define MIC_RB_SIZE         (32U * 1024U)
#define SPK_RB_SIZE         (32U * 1024U)
#define MIC_PREBUF_BYTES    2880U  /* 30 ms @ 48kHz 16-bit mono */
#define SPK_PREBUF_BYTES    4800U  /* 50 ms @ 48kHz 16-bit mono */
#define SPK_CHUNK_BYTES     960U   /* 480 samples = 10 ms */
#define SPK_TASK_STACK      2048U
#define MIC_TASK_STACK      1536U

/* DMA-aligned USB ISO buffers */
USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX static uint8_t s_mic_tx_buf[USB_AUDIO_BYTES_MS];
USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX static uint8_t s_spk_rx_buf[USB_AUDIO_EP_MPS];

static const uint8_t s_freq_table[] = {
    AUDIO_SAMPLE_FREQ_NUM(1),
    AUDIO_SAMPLE_FREQ_4B(USB_AUDIO_SAMPLE_RATE),
    AUDIO_SAMPLE_FREQ_4B(USB_AUDIO_SAMPLE_RATE),
    AUDIO_SAMPLE_FREQ_4B(0U),
};

typedef struct {
    uint8_t *buf;
    uint32_t size;
    volatile uint32_t head;
    volatile uint32_t tail;
} spsc_rb_t;

static spsc_rb_t s_mic_rb;
static spsc_rb_t s_spk_rb;

static volatile bool s_mic_streaming = false;
static volatile bool s_mic_ep_busy = false;
static volatile bool s_mic_reset_req = false;
static volatile bool s_spk_streaming = false;
static volatile bool s_spk_reset_req = false;
static volatile bool s_mic_muted = false;
static volatile bool s_spk_muted = false;
static volatile int s_spk_vol_db = -6;
static volatile uint32_t s_spk_rx_pkts = 0;
static volatile uint32_t s_spk_write_cnt = 0;
static volatile uint32_t s_mic_tx_pkts = 0;
static volatile uint32_t s_mic_drops = 0;
static uint32_t s_sample_rate = USB_AUDIO_SAMPLE_RATE;

/* Mic adaptive near-field noise gate + 20 ms look-ahead (1 ms frames @ 48 kHz) */
#define MIC_LOOKAHEAD_MS    20U
#define MIC_LA_SAMPLES      ((USB_AUDIO_SAMPLE_RATE / 1000U) * MIC_LOOKAHEAD_MS) /* 960 samples = 1920 B */
#define MIC_GATE_FLOOR_Q15  1305  /* ~ -28 dB soft attenuation floor */
#define MIC_NOISE_MIN_DB    (-56)
#define MIC_NOISE_MAX_DB    (-34)
#define MIC_OPEN_MAX_DB     (-24)

static volatile bool s_gate_enabled = true;
static volatile int s_gate_margin_db = 11;
static volatile uint16_t s_gate_hold_ms = 450U;
static volatile int s_gate_min_open_db = -46;
static volatile uint32_t s_gate_open_mult_q8 = 3223U;  /* +11 dB power ratio */
static volatile uint32_t s_gate_close_mult_q8 = 1019U; /* +6 dB power ratio */
static volatile uint32_t s_gate_min_open_sq = 26975U;  /* -46 dBFS */
static volatile uint32_t s_gate_min_close_sq = 8530U;  /* -51 dBFS */
static volatile uint32_t s_gate_max_open_sq = 4274627U;/* -24 dBFS */
static volatile uint32_t s_noise_min_sq = 2697U;       /* -56 dBFS */
static volatile uint32_t s_noise_max_sq = 427463U;     /* -34 dBFS */

static volatile bool s_gate_open = false;
static volatile uint32_t s_mic_last_rms = 0U;
static volatile uint32_t s_noise_floor_sq = 10737U;    /* -50 dBFS init */
static volatile uint32_t s_gate_last_open_rms = 0U;

static uint16_t s_gate_hold_left = 0U;
static int32_t s_gate_hp_prev_x = 0;
static int32_t s_gate_hp_prev_y = 0;
static int32_t s_gate_gain_q15 = MIC_GATE_FLOOR_Q15;
static int16_t s_gate_la_buf[MIC_LA_SAMPLES];
static uint32_t s_gate_la_pos = 0U;

static uint32_t db_to_mean_sq(int db)
{
    if (db > 0) db = 0;
    if (db < -60) db = -60;
    float p = 1073741824.0f; /* 32768^2 (0 dBFS mean square) */
    for (int i = 0; i < -db; i++) {
        p *= 0.79432823f; /* 10^(-1/10) */
    }
    if (p < 1.0f) return 1U;
    if (p > 1073741824.0f) return 1073741824U;
    return (uint32_t)(p + 0.5f);
}

static uint32_t db_to_power_mult_q8(int db)
{
    if (db < 0) db = 0;
    if (db > 30) db = 30;
    float m = 256.0f;
    for (int i = 0; i < db; i++) {
        m *= 1.2589254f; /* 10^(1/10) */
    }
    return (uint32_t)(m + 0.5f);
}

static uint32_t isqrt_u32(uint32_t n)
{
    if (n == 0U) return 0U;
    uint32_t x = n;
    uint32_t y = (x + 1U) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

static void mic_gate_update_constants(void)
{
    int margin = s_gate_margin_db;
    int close_margin = margin - 5;
    if (close_margin < 2) close_margin = 2;
    int min_open = s_gate_min_open_db;
    int min_close = min_open - 5;
    if (min_close < -60) min_close = -60;

    s_gate_open_mult_q8 = db_to_power_mult_q8(margin);
    s_gate_close_mult_q8 = db_to_power_mult_q8(close_margin);
    s_gate_min_open_sq = db_to_mean_sq(min_open);
    s_gate_min_close_sq = db_to_mean_sq(min_close);
    s_gate_max_open_sq = db_to_mean_sq(MIC_OPEN_MAX_DB);
    s_noise_min_sq = db_to_mean_sq(MIC_NOISE_MIN_DB);
    s_noise_max_sq = db_to_mean_sq(MIC_NOISE_MAX_DB);
}

static void mic_gate_reset(void)
{
    s_gate_open = false;
    s_gate_hold_left = 0U;
    s_gate_hp_prev_x = 0;
    s_gate_hp_prev_y = 0;
    s_gate_gain_q15 = MIC_GATE_FLOOR_Q15;
    s_mic_last_rms = 0U;
    s_noise_floor_sq = db_to_mean_sq(-50);
    s_gate_last_open_rms = isqrt_u32(s_gate_min_open_sq);
    memset(s_gate_la_buf, 0, sizeof(s_gate_la_buf));
    s_gate_la_pos = 0U;
}

static void mic_gate_process(int16_t *pcm, uint32_t samples)
{
    if (!pcm || samples == 0U) {
        return;
    }

    uint64_t sum_sq = 0U;
    for (uint32_t i = 0; i < samples; i++) {
        int32_t x = pcm[i];
        /* 1-pole ~120 Hz HPF sidechain (alpha = 32256 / 32768 @ 48 kHz) */
        int32_t y = (int32_t)(((int64_t)(s_gate_hp_prev_y + x - s_gate_hp_prev_x) * 32256) >> 15);
        s_gate_hp_prev_x = x;
        s_gate_hp_prev_y = y;
        sum_sq += (uint64_t)((int64_t)y * (int64_t)y);
    }

    uint32_t mean_sq = (uint32_t)(sum_sq / samples);
    s_mic_last_rms = isqrt_u32(mean_sq);

    uint32_t floor_sq = s_noise_floor_sq;
    uint64_t dyn_open64 = ((uint64_t)floor_sq * (uint64_t)s_gate_open_mult_q8) >> 8;
    if (dyn_open64 < s_gate_min_open_sq) dyn_open64 = s_gate_min_open_sq;
    if (dyn_open64 > s_gate_max_open_sq) dyn_open64 = s_gate_max_open_sq;
    uint32_t dyn_open_sq = (uint32_t)dyn_open64;

    uint64_t dyn_close64 = ((uint64_t)floor_sq * (uint64_t)s_gate_close_mult_q8) >> 8;
    if (dyn_close64 < s_gate_min_close_sq) dyn_close64 = s_gate_min_close_sq;
    if (dyn_close64 > dyn_open_sq) dyn_close64 = dyn_open_sq;
    uint32_t dyn_close_sq = (uint32_t)dyn_close64;

    s_gate_last_open_rms = isqrt_u32(dyn_open_sq);

    /* Asymmetric noise floor tracking: fast down, slow up only when gate closed & below open threshold */
    if (mean_sq < floor_sq) {
        uint32_t step = (floor_sq - mean_sq + 31U) >> 5;
        floor_sq = (step >= floor_sq) ? 0U : (floor_sq - step);
    } else if (!s_gate_open && mean_sq < dyn_open_sq) {
        uint32_t step = (mean_sq - floor_sq + 1023U) >> 10;
        floor_sq += step;
    }
    if (floor_sq < s_noise_min_sq) floor_sq = s_noise_min_sq;
    if (floor_sq > s_noise_max_sq) floor_sq = s_noise_max_sq;
    s_noise_floor_sq = floor_sq;

    if (!s_gate_enabled) {
        s_gate_open = true;
        s_gate_gain_q15 = 32768;
        return;
    }

    if (mean_sq >= dyn_open_sq) {
        s_gate_open = true;
        s_gate_hold_left = s_gate_hold_ms;
    } else if (mean_sq < dyn_close_sq) {
        if (s_gate_hold_left > 0U) {
            s_gate_hold_left--;
        } else {
            s_gate_open = false;
        }
    } else if (s_gate_open) {
        s_gate_hold_left = s_gate_hold_ms;
    }

    /* 20 ms look-ahead delay line + smooth envelope to preserve initial consonants */
    for (uint32_t i = 0; i < samples; i++) {
        int16_t delayed = s_gate_la_buf[s_gate_la_pos];
        s_gate_la_buf[s_gate_la_pos] = pcm[i];
        s_gate_la_pos++;
        if (s_gate_la_pos >= MIC_LA_SAMPLES) {
            s_gate_la_pos = 0U;
        }

        if (s_gate_open) {
            s_gate_gain_q15 += 320; /* ~2.1 ms attack @ 48 kHz */
            if (s_gate_gain_q15 > 32768) s_gate_gain_q15 = 32768;
        } else {
            s_gate_gain_q15 -= 5; /* ~136 ms release to soft floor @ 48 kHz */
            if (s_gate_gain_q15 < MIC_GATE_FLOOR_Q15) s_gate_gain_q15 = MIC_GATE_FLOOR_Q15;
        }
        pcm[i] = (int16_t)(((int32_t)delayed * s_gate_gain_q15) >> 15);
    }
}

static SemaphoreHandle_t s_spk_sem = NULL;
static TaskHandle_t s_mic_task = NULL;
static int16_t s_spk_chunk[SPK_CHUNK_BYTES / 2U];

static inline uint32_t rb_avail(const spsc_rb_t *rb)
{
    return (rb->head - rb->tail + rb->size) % rb->size;
}

static inline uint32_t rb_space(const spsc_rb_t *rb)
{
    return (rb->size - 1U) - rb_avail(rb);
}

static void rb_reset(spsc_rb_t *rb)
{
    rb->head = 0;
    rb->tail = 0;
}

static uint32_t rb_write(spsc_rb_t *rb, const uint8_t *data, uint32_t len)
{
    if (!rb->buf || len == 0) {
        return 0;
    }
    len &= ~1U;
    uint32_t sp = rb_space(rb) & ~1U;
    if (len > sp) {
        len = sp;
    }
    if (len == 0) {
        return 0;
    }
    uint32_t first = rb->size - rb->head;
    if (first > len) {
        first = len;
    }
    memcpy(&rb->buf[rb->head], data, first);
    if (len > first) {
        memcpy(&rb->buf[0], data + first, len - first);
    }
    rb->head = (rb->head + len) % rb->size;
    return len;
}

static uint32_t rb_read(spsc_rb_t *rb, uint8_t *out, uint32_t len)
{
    if (!rb->buf || len == 0) {
        return 0;
    }
    len &= ~1U;
    uint32_t av = rb_avail(rb) & ~1U;
    if (len > av) {
        len = av;
    }
    if (len == 0) {
        return 0;
    }
    uint32_t first = rb->size - rb->tail;
    if (first > len) {
        first = len;
    }
    memcpy(out, &rb->buf[rb->tail], first);
    if (len > first) {
        memcpy(out + first, &rb->buf[0], len - first);
    }
    rb->tail = (rb->tail + len) % rb->size;
    return len;
}

static void rb_drop_even(spsc_rb_t *rb, uint32_t target_avail)
{
    uint32_t av = rb_avail(rb);
    if (av <= target_avail) {
        return;
    }
    uint32_t drop = (av - target_avail) & ~1U;
    rb->tail = (rb->tail + drop) % rb->size;
}

/* Called from audio_hw record callback (DMA ISR context) */
static void on_hw_mic_data(const int16_t *mono_pcm, uint32_t samples)
{
    if (!s_mic_streaming || s_mic_reset_req || !mono_pcm || samples == 0) {
        return;
    }
    rb_write(&s_mic_rb, (const uint8_t *)mono_pcm, samples * sizeof(int16_t));
}

static void usb_mic_iso_in_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    BaseType_t woken = pdFALSE;
    (void)busid;
    (void)ep;
    (void)nbytes;

    s_mic_ep_busy = false;
    if (s_mic_task) {
        vTaskNotifyGiveFromISR(s_mic_task, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

static void usb_spk_iso_out_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    if (!s_spk_streaming) {
        return;
    }

    if (!s_spk_reset_req && nbytes > 0 && nbytes <= USB_AUDIO_EP_MPS) {
        s_spk_rx_pkts++;
        rb_write(&s_spk_rb, s_spk_rx_buf, nbytes & ~1U);
        if (s_spk_sem) {
            BaseType_t woken = pdFALSE;
            xSemaphoreGiveFromISR(s_spk_sem, &woken);
            portYIELD_FROM_ISR(woken);
        }
    }

    usbd_ep_start_read(busid, ep, s_spk_rx_buf, USB_AUDIO_EP_MPS);
}

static struct usbd_endpoint s_mic_ep = {
    .ep_cb = usb_mic_iso_in_cb,
    .ep_addr = USB_AUDIO_IN_EP,
};

static struct usbd_endpoint s_spk_ep = {
    .ep_cb = usb_spk_iso_out_cb,
    .ep_addr = USB_AUDIO_OUT_EP,
};

void usb_audio_register_endpoints(uint8_t busid)
{
    usbd_add_endpoint(busid, &s_mic_ep);
    usbd_add_endpoint(busid, &s_spk_ep);
}

void usbd_audio_open(uint8_t busid, uint8_t intf)
{
    if (intf == USB_AUDIO_MIC_INTF) {
        s_mic_reset_req = true;
        s_mic_ep_busy = false;
        s_mic_streaming = true;
        if (s_mic_task) {
            BaseType_t woken = pdFALSE;
            vTaskNotifyGiveFromISR(s_mic_task, &woken);
            portYIELD_FROM_ISR(woken);
        }
    } else if (intf == USB_AUDIO_SPK_INTF) {
        s_spk_reset_req = true;
        s_spk_streaming = true;
        usbd_ep_start_read(busid, USB_AUDIO_OUT_EP, s_spk_rx_buf, USB_AUDIO_EP_MPS);
        if (s_spk_sem) {
            BaseType_t woken = pdFALSE;
            xSemaphoreGiveFromISR(s_spk_sem, &woken);
            portYIELD_FROM_ISR(woken);
        }
    }
}

void usbd_audio_close(uint8_t busid, uint8_t intf)
{
    (void)busid;
    if (intf == USB_AUDIO_MIC_INTF) {
        s_mic_streaming = false;
        s_mic_ep_busy = false;
        s_mic_reset_req = true;
    } else if (intf == USB_AUDIO_SPK_INTF) {
        s_spk_streaming = false;
        s_spk_reset_req = true;
        if (s_spk_sem) {
            BaseType_t woken = pdFALSE;
            xSemaphoreGiveFromISR(s_spk_sem, &woken);
            portYIELD_FROM_ISR(woken);
        }
    }
}

void usbd_audio_set_volume(uint8_t busid, uint8_t ep, uint8_t ch, int volume_db)
{
    (void)busid;
    (void)ch;
    if (ep == USB_AUDIO_OUT_EP) {
        if (volume_db < -60) volume_db = -60;
        if (volume_db > 0) volume_db = 0;
        s_spk_vol_db = volume_db;
    }
}

int usbd_audio_get_volume(uint8_t busid, uint8_t ep, uint8_t ch)
{
    (void)busid;
    (void)ch;
    return (ep == USB_AUDIO_OUT_EP) ? s_spk_vol_db : 0;
}

void usbd_audio_set_mute(uint8_t busid, uint8_t ep, uint8_t ch, bool mute)
{
    (void)busid;
    (void)ch;
    if (ep == USB_AUDIO_OUT_EP) {
        s_spk_muted = mute;
    } else if (ep == USB_AUDIO_IN_EP) {
        s_mic_muted = mute;
    }
}

bool usbd_audio_get_mute(uint8_t busid, uint8_t ep, uint8_t ch)
{
    (void)busid;
    (void)ch;
    return (ep == USB_AUDIO_OUT_EP) ? s_spk_muted : s_mic_muted;
}

void usbd_audio_set_sampling_freq(uint8_t busid, uint8_t ep, uint32_t value)
{
    (void)busid;
    (void)ep;
    if (value == USB_AUDIO_SAMPLE_RATE) {
        s_sample_rate = value;
    }
}

uint32_t usbd_audio_get_sampling_freq(uint8_t busid, uint8_t ep)
{
    (void)busid;
    (void)ep;
    return s_sample_rate;
}

void usbd_audio_get_sampling_freq_table(uint8_t busid, uint8_t ep, uint8_t **table)
{
    (void)busid;
    (void)ep;
    *table = (uint8_t *)s_freq_table;
}

void usb_audio_on_disconnect(void)
{
    s_mic_streaming = false;
    s_mic_ep_busy = false;
    s_mic_reset_req = true;
    s_spk_streaming = false;
    s_spk_reset_req = true;
    if (s_spk_sem) {
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(s_spk_sem, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

bool usb_audio_is_mic_active(void) { return s_mic_streaming; }
bool usb_audio_is_spk_active(void) { return s_spk_streaming; }

void usb_audio_get_stats(uint32_t *spk_rx_pkts, uint32_t *spk_writes, int *spk_vol_db, bool *spk_muted,
                         uint32_t *mic_tx_pkts, uint32_t *mic_drops)
{
    if (spk_rx_pkts) *spk_rx_pkts = s_spk_rx_pkts;
    if (spk_writes) *spk_writes = s_spk_write_cnt;
    if (spk_vol_db) *spk_vol_db = s_spk_vol_db;
    if (spk_muted) *spk_muted = s_spk_muted;
    if (mic_tx_pkts) *mic_tx_pkts = s_mic_tx_pkts;
    if (mic_drops) *mic_drops = s_mic_drops;
}

void usb_audio_set_mic_gate(bool enabled, int margin_db, uint16_t hold_ms, int min_open_db)
{
    if (margin_db < 4) margin_db = 4;
    if (margin_db > 24) margin_db = 24;
    if (hold_ms < 50U) hold_ms = 50U;
    if (hold_ms > 1000U) hold_ms = 1000U;
    if (min_open_db < -55) min_open_db = -55;
    if (min_open_db > -20) min_open_db = -20;

    s_gate_margin_db = margin_db;
    s_gate_hold_ms = hold_ms;
    s_gate_min_open_db = min_open_db;
    mic_gate_update_constants();
    s_gate_enabled = enabled;
}

void usb_audio_get_mic_gate(bool *enabled, int *margin_db, uint16_t *hold_ms, int *min_open_db,
                            bool *is_open, uint32_t *last_rms, uint32_t *floor_rms, uint32_t *open_rms)
{
    if (enabled) *enabled = s_gate_enabled;
    if (margin_db) *margin_db = s_gate_margin_db;
    if (hold_ms) *hold_ms = s_gate_hold_ms;
    if (min_open_db) *min_open_db = s_gate_min_open_db;
    if (is_open) *is_open = s_gate_open;
    if (last_rms) *last_rms = s_mic_last_rms;
    if (floor_rms) *floor_rms = isqrt_u32(s_noise_floor_sq);
    if (open_rms) *open_rms = s_gate_last_open_rms;
}

static void usb_mic_task(void *arg)
{
    (void)arg;
    bool primed = false;

    while (1) {
        if (s_mic_reset_req) {
            taskENTER_CRITICAL();
            rb_reset(&s_mic_rb);
            s_mic_reset_req = false;
            taskEXIT_CRITICAL();
            primed = false;
            mic_gate_reset();
            ulTaskNotifyTake(pdTRUE, 0);
        }

        if (!s_mic_streaming) {
            primed = false;
            mic_gate_reset();
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        taskENTER_CRITICAL();
        bool busy = s_mic_ep_busy;
        taskEXIT_CRITICAL();
        if (busy) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
            continue;
        }

        if (!primed) {
            mic_gate_reset();
            if (rb_avail(&s_mic_rb) < MIC_PREBUF_BYTES) {
                memset(s_mic_tx_buf, 0, USB_AUDIO_BYTES_MS);
            } else {
                primed = true;
            }
        }

        if (primed) {
            if (rb_avail(&s_mic_rb) > MIC_PREBUF_BYTES * 3U) {
                rb_drop_even(&s_mic_rb, MIC_PREBUF_BYTES);
                s_mic_drops++;
            }
            uint32_t got = rb_read(&s_mic_rb, s_mic_tx_buf, USB_AUDIO_BYTES_MS);
            if (got < USB_AUDIO_BYTES_MS) {
                memset(s_mic_tx_buf + got, 0, USB_AUDIO_BYTES_MS - got);
            }
            mic_gate_process((int16_t *)s_mic_tx_buf, USB_AUDIO_BYTES_MS / sizeof(int16_t));
        }

        if (s_mic_muted) {
            memset(s_mic_tx_buf, 0, USB_AUDIO_BYTES_MS);
        }

        bool can_send = false;
        taskENTER_CRITICAL();
        if (s_mic_streaming && !s_mic_reset_req && !s_mic_ep_busy) {
            s_mic_ep_busy = true;
            can_send = true;
        }
        taskEXIT_CRITICAL();
        if (!can_send) {
            continue;
        }

        if (usbd_ep_start_write(USB_BUS_ID, USB_AUDIO_IN_EP, s_mic_tx_buf, USB_AUDIO_BYTES_MS) < 0) {
            taskENTER_CRITICAL();
            s_mic_ep_busy = false;
            taskEXIT_CRITICAL();
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            s_mic_tx_pkts++;
        }
    }
}

static void usb_spk_task(void *arg)
{
    (void)arg;
    bool primed = false;
    int last_vol_db = 1;

    while (1) {
        if (s_spk_reset_req) {
            taskENTER_CRITICAL();
            rb_reset(&s_spk_rb);
            s_spk_reset_req = false;
            taskEXIT_CRITICAL();
            if (primed) {
                audio_hw_set_pa(false);
                primed = false;
            }
        }

        int vol_db = s_spk_vol_db;
        if (vol_db != last_vol_db) {
            int8_t hw_db = (vol_db <= -55) ? -60 : (int8_t)((vol_db - 10 < -60) ? -60 : (vol_db - 10));
            audio_hw_set_play_gain(hw_db);
            last_vol_db = vol_db;
        }

        if (!s_spk_streaming) {
            if (primed) {
                audio_hw_set_pa(false);
                primed = false;
            }
            xSemaphoreTake(s_spk_sem, pdMS_TO_TICKS(50));
            continue;
        }

        if (!primed) {
            if (rb_avail(&s_spk_rb) < SPK_PREBUF_BYTES) {
                xSemaphoreTake(s_spk_sem, pdMS_TO_TICKS(10));
                continue;
            }
            audio_hw_set_pa(true);
            primed = true;
        }

        if (rb_avail(&s_spk_rb) > SPK_PREBUF_BYTES * 3U) {
            rb_drop_even(&s_spk_rb, SPK_PREBUF_BYTES);
        }

        if (rb_avail(&s_spk_rb) >= SPK_CHUNK_BYTES) {
            rb_read(&s_spk_rb, (uint8_t *)s_spk_chunk, SPK_CHUNK_BYTES);
            if (s_spk_muted) {
                memset(s_spk_chunk, 0, SPK_CHUNK_BYTES);
            }
            audio_hw_play_write(s_spk_chunk, SPK_CHUNK_BYTES / sizeof(int16_t));
            s_spk_write_cnt++;
        } else {
            xSemaphoreTake(s_spk_sem, pdMS_TO_TICKS(5));
        }
    }
}

int usb_audio_init(void)
{
    s_mic_rb.buf = (uint8_t *)lisa_mem_alloc(MIC_RB_SIZE);
    s_mic_rb.size = s_mic_rb.buf ? MIC_RB_SIZE : 0U;
    rb_reset(&s_mic_rb);

    s_spk_rb.buf = (uint8_t *)lisa_mem_alloc(SPK_RB_SIZE);
    s_spk_rb.size = s_spk_rb.buf ? SPK_RB_SIZE : 0U;
    rb_reset(&s_spk_rb);

    if (!s_mic_rb.buf || !s_spk_rb.buf) {
        LISA_LOGE(TAG, "ring buffer alloc failed");
        goto fail;
    }

    s_spk_sem = xSemaphoreCreateBinary();
    if (!s_spk_sem) {
        goto fail;
    }

    mic_gate_update_constants();
    mic_gate_reset();

    audio_hw_set_mic_cb(on_hw_mic_data);

    if (xTaskCreate(usb_mic_task, "usb_mic", MIC_TASK_STACK, NULL,
                    configMAX_PRIORITIES - 2, &s_mic_task) != pdPASS) {
        LISA_LOGE(TAG, "create usb_mic task failed");
        goto fail;
    }

    if (xTaskCreate(usb_spk_task, "usb_spk", SPK_TASK_STACK, NULL,
                    configMAX_PRIORITIES - 3, NULL) != pdPASS) {
        LISA_LOGE(TAG, "create usb_spk task failed");
        goto fail;
    }

    return 0;

fail:
    audio_hw_set_mic_cb(NULL);
    if (s_mic_task) {
        vTaskDelete(s_mic_task);
        s_mic_task = NULL;
    }
    if (s_spk_sem) {
        vSemaphoreDelete(s_spk_sem);
        s_spk_sem = NULL;
    }
    if (s_mic_rb.buf) {
        lisa_mem_free(s_mic_rb.buf);
        s_mic_rb.buf = NULL;
    }
    s_mic_rb.size = 0U;
    rb_reset(&s_mic_rb);
    if (s_spk_rb.buf) {
        lisa_mem_free(s_spk_rb.buf);
        s_spk_rb.buf = NULL;
    }
    s_spk_rb.size = 0U;
    rb_reset(&s_spk_rb);
    return -1;
}

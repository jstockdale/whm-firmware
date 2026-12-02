/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the board's parts (see inc/vf_drv.h): GPIO, the
 * general-purpose timer, the I2C bus and its chips, I2S and the codecs. */
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdbool.h>
#include "esp_log.h"
#include "vf.h"
#include "vf_drv.h"
#include "vf_sys.h"

/* ------------------------------------------------------------ GPIO */

esp_err_t gpio_config(const gpio_config_t *cfg) { return cfg ? ESP_OK : ESP_ERR_INVALID_ARG; }
esp_err_t gpio_reset_pin(gpio_num_t pin) { (void)pin; return ESP_OK; }
int gpio_get_level(gpio_num_t pin)
{
    (void)pin;
    return 1;                   /* BOOT (and every input): released, pulled up */
}
esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level) { (void)pin; (void)level; return ESP_OK; }
esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode) { (void)pin; (void)mode; return ESP_OK; }
esp_err_t gpio_pullup_en(gpio_num_t pin) { (void)pin; return ESP_OK; }
esp_err_t gpio_pullup_dis(gpio_num_t pin) { (void)pin; return ESP_OK; }
esp_err_t gpio_pulldown_en(gpio_num_t pin) { (void)pin; return ESP_OK; }
esp_err_t gpio_pulldown_dis(gpio_num_t pin) { (void)pin; return ESP_OK; }
esp_err_t gpio_set_pull_mode(gpio_num_t pin, gpio_pull_mode_t pull) { (void)pin; (void)pull; return ESP_OK; }

/* ------------------------------------------------------------ gptimer */

struct gptimer_t {
    pthread_mutex_t m;
    pthread_cond_t c;
    uint32_t res_hz;
    int64_t start_us;           /* uptime at count 0 */
    bool running, enabled;
    bool armed;
    uint64_t alarm;
    gptimer_alarm_cb_t cb;
    void *user;
    pthread_t th;
};

static uint64_t gpt_count(struct gptimer_t *t)
{
    int64_t d = vf_uptime_us() - t->start_us;
    return (uint64_t)(d * (int64_t)t->res_hz / 1000000LL);
}

static void *gpt_thread(void *arg)
{
    struct gptimer_t *t = arg;
    pthread_setname_np(pthread_self(), "gptimer_isr");
    pthread_mutex_lock(&t->m);
    for (;;) {
        while (!(t->armed && t->running)) pthread_cond_wait(&t->c, &t->m);
        int64_t at_up = t->start_us + (int64_t)(t->alarm * 1000000ULL / t->res_hz);
        int64_t at_ns = vf_uptime_to_mono_ns(at_up);
        struct timespec ts = { .tv_sec = (time_t)(at_ns / 1000000000LL),
                               .tv_nsec = (long)(at_ns % 1000000000LL) };
        if (pthread_cond_timedwait(&t->c, &t->m, &ts) == 0) continue;   /* re-armed */
        if (!(t->armed && t->running) || gpt_count(t) < t->alarm) continue;
        t->armed = false;       /* one alarm per set_alarm_action (no auto-reload asked) */
        gptimer_alarm_event_data_t e = { .count_value = gpt_count(t), .alarm_value = t->alarm };
        gptimer_alarm_cb_t cb = t->cb;
        void *u = t->user;
        pthread_mutex_unlock(&t->m);
        if (cb) {
            vf_isr_enter();
            cb(t, &e, u);
            vf_isr_exit();
        }
        pthread_mutex_lock(&t->m);
    }
    return NULL;
}

esp_err_t gptimer_new_timer(const gptimer_config_t *cfg, gptimer_handle_t *out)
{
    if (!cfg || !out || !cfg->resolution_hz) return ESP_ERR_INVALID_ARG;
    struct gptimer_t *t = calloc(1, sizeof(*t));
    if (!t) return ESP_ERR_NO_MEM;
    pthread_mutex_init(&t->m, NULL);
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&t->c, &a);
    pthread_condattr_destroy(&a);
    t->res_hz = cfg->resolution_hz;
    t->start_us = vf_uptime_us();
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    pthread_create(&t->th, NULL, gpt_thread, t);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    pthread_detach(t->th);
    *out = t;
    return ESP_OK;
}

esp_err_t gptimer_del_timer(gptimer_handle_t t) { (void)t; return ESP_OK; }
esp_err_t gptimer_register_event_callbacks(gptimer_handle_t t, const gptimer_event_callbacks_t *cbs, void *u)
{
    if (!t || !cbs) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&t->m);
    if (t->enabled) {
        pthread_mutex_unlock(&t->m);
        return ESP_ERR_INVALID_STATE;
    }
    t->cb = cbs->on_alarm;
    t->user = u;
    pthread_mutex_unlock(&t->m);
    return ESP_OK;
}
esp_err_t gptimer_enable(gptimer_handle_t t)
{
    pthread_mutex_lock(&t->m);
    esp_err_t r = t->enabled ? ESP_ERR_INVALID_STATE : ESP_OK;
    t->enabled = true;
    pthread_mutex_unlock(&t->m);
    return r;
}
esp_err_t gptimer_disable(gptimer_handle_t t)
{
    pthread_mutex_lock(&t->m);
    esp_err_t r = !t->enabled || t->running ? ESP_ERR_INVALID_STATE : ESP_OK;
    t->enabled = false;
    pthread_mutex_unlock(&t->m);
    return r;
}
esp_err_t gptimer_start(gptimer_handle_t t)
{
    pthread_mutex_lock(&t->m);
    esp_err_t r = (!t->enabled || t->running) ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (r == ESP_OK) t->running = true;
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    return r;
}
esp_err_t gptimer_stop(gptimer_handle_t t)
{
    pthread_mutex_lock(&t->m);
    esp_err_t r = !t->running ? ESP_ERR_INVALID_STATE : ESP_OK;
    t->running = false;
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    return r;
}
esp_err_t gptimer_get_raw_count(gptimer_handle_t t, uint64_t *v)
{
    if (!t || !v) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&t->m);
    *v = gpt_count(t);
    pthread_mutex_unlock(&t->m);
    return ESP_OK;
}
esp_err_t gptimer_set_raw_count(gptimer_handle_t t, uint64_t v)
{
    pthread_mutex_lock(&t->m);
    t->start_us = vf_uptime_us() - (int64_t)(v * 1000000ULL / t->res_hz);
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    return ESP_OK;
}
esp_err_t gptimer_set_alarm_action(gptimer_handle_t t, const gptimer_alarm_config_t *cfg)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&t->m);
    if (cfg) {
        t->alarm = cfg->alarm_count;
        t->armed = true;
    } else {
        t->armed = false;
    }
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    return ESP_OK;
}

/* ------------------------------------------------------------ I2C and its chips */

struct i2c_master_bus_t { int port; };
struct i2c_master_dev_t { uint16_t addr; };
static struct i2c_master_bus_t s_bus;
static const uint8_t k_present[] = { 0x18, 0x40, 0x51, 0x6B, 0x70 };

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *out)
{
    if (!cfg || !out) return ESP_ERR_INVALID_ARG;
    s_bus.port = cfg->i2c_port;
    *out = &s_bus;
    return ESP_OK;
}
esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus) { (void)bus; return ESP_OK; }

static bool present(uint16_t a)
{
    for (size_t i = 0; i < sizeof(k_present); i++)
        if (k_present[i] == a) return true;
    return false;
}

esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t addr, int timeout_ms)
{
    (void)bus; (void)timeout_ms;
    esp_rom_delay_us(100);
    return present(addr) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg,
                                    i2c_master_dev_handle_t *out)
{
    (void)bus;
    if (!cfg || !out) return ESP_ERR_INVALID_ARG;
    struct i2c_master_dev_t *d = calloc(1, sizeof(*d));
    if (!d) return ESP_ERR_NO_MEM;
    d->addr = cfg->device_address;
    *out = d;
    return ESP_OK;
}
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev) { free(dev); return ESP_OK; }
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t d, const uint8_t *w, size_t n, int ms)
{
    (void)w; (void)n; (void)ms;
    return d && present(d->addr) ? ESP_OK : ESP_FAIL;
}
esp_err_t i2c_master_receive(i2c_master_dev_handle_t d, uint8_t *r, size_t n, int ms)
{
    (void)ms;
    if (!d || !present(d->addr)) return ESP_FAIL;
    memset(r, 0, n);
    return ESP_OK;
}
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t d, const uint8_t *w, size_t wn, uint8_t *r,
                                      size_t rn, int ms)
{
    (void)w; (void)wn; (void)ms;
    if (!d || !present(d->addr)) return ESP_FAIL;
    memset(r, 0, rn);
    return ESP_OK;
}

/* small, repeatable noise: each panel its own */
static float noise(unsigned *seed, float amp)
{
    *seed = *seed * 1103515245u + 12345u;
    return ((float)((*seed >> 9) & 0xFFFF) / 65535.0f - 0.5f) * 2.0f * amp;
}

/* QMI8658: flat and still - gravity on +Z, a gyro bias like the bench
   unit's (-0.004, -0.197, -0.012 rad/s), a little noise */
esp_err_t qmi8658_init(qmi8658_dev_t *dev, i2c_master_bus_handle_t bus, uint8_t addr)
{
    if (!dev) return ESP_ERR_INVALID_ARG;
    memset(dev, 0, sizeof(*dev));
    dev->bus_handle = bus;
    printf("I (%u) QMI8658: QMI8658 initialized successfully\n", (unsigned)esp_log_timestamp());
    return present(addr) ? ESP_OK : ESP_ERR_NOT_FOUND;
}
esp_err_t qmi8658_set_accel_unit_mps2(qmi8658_dev_t *dev, bool on) { dev->accel_unit_mps2 = on; return ESP_OK; }
esp_err_t qmi8658_set_gyro_unit_rads(qmi8658_dev_t *dev, bool on) { dev->gyro_unit_rads = on; return ESP_OK; }
esp_err_t qmi8658_enable_sensors(qmi8658_dev_t *dev, uint8_t f) { dev->enabled = f; return ESP_OK; }
esp_err_t qmi8658_read_sensor_data(qmi8658_dev_t *dev, qmi8658_data_t *out)
{
    static unsigned seed;
    if (!seed) seed = 0x51u + (unsigned)vf_panel.index * 977u;
    const float g = 9.80665f;
    float ax = noise(&seed, 0.03f), ay = noise(&seed, 0.03f), az = g + noise(&seed, 0.03f);
    float gx = -0.004f + noise(&seed, 0.002f), gy = -0.197f + noise(&seed, 0.002f),
          gz = -0.012f + noise(&seed, 0.002f);
    if (!dev->accel_unit_mps2) { ax = ax / g * 1000.0f; ay = ay / g * 1000.0f; az = az / g * 1000.0f; }
    if (!dev->gyro_unit_rads) {
        gx *= 57.29578f; gy *= 57.29578f; gz *= 57.29578f;
    }
    memset(out, 0, sizeof(*out));
    out->accelX = ax; out->accelY = ay; out->accelZ = az;
    out->gyroX = gx; out->gyroY = gy; out->gyroZ = gz;
    out->temperature = 31.5f + noise(&seed, 0.1f);
    out->timestamp = (uint32_t)(vf_uptime_us() / 1000);
    return ESP_OK;
}

/* SHTC3: a room at 22.5 C and 45 % RH, drifting slowly */
esp_err_t shtc3_get_th(i2c_master_dev_handle_t dev, shtc3_register_rw_t reg, float *d1, float *d2)
{
    if (!dev || !present(dev->addr)) return ESP_FAIL;
    static unsigned seed = 0x70u;
    double t = (double)vf_uptime_us() / 1e6;
    float temp = 22.5f + 0.4f * (float)sin(t / 600.0 + vf_panel.index) + noise(&seed, 0.02f);
    float rh = 45.0f + 2.0f * (float)sin(t / 900.0 + 1.0 + vf_panel.index) + noise(&seed, 0.1f);
    bool t_first = reg == SHTC3_REG_T_CSE_NM || reg == SHTC3_REG_T_CSE_LM ||
                   reg == SHTC3_REG_T_CSD_NM || reg == SHTC3_REG_T_CSD_LM;
    vTaskDelay(pdMS_TO_TICKS(13));             /* a normal-mode measurement */
    *d1 = t_first ? temp : rh;
    *d2 = t_first ? rh : temp;
    return ESP_OK;
}
esp_err_t shtc3_get_id(i2c_master_dev_handle_t dev, uint8_t *id)
{
    (void)dev;
    id[0] = 0x08;
    id[1] = 0x87;
    return ESP_OK;
}

/* PCF85063A: local time as last set, kept in the panel's folder (rtc.txt:
   the offset from the host's clock, in seconds), as its battery keeps it.
   Never set: the host's local time (a set RTC, as the bench's are). */
static pthread_mutex_t s_rtc_m = PTHREAD_MUTEX_INITIALIZER;
static bool s_rtc_loaded;
static int64_t s_rtc_off;            /* RTC local seconds - host UTC seconds */

static void rtc_load(void)
{
    if (s_rtc_loaded) return;
    s_rtc_loaded = true;
    char b[64] = "";
    size_t n = 0;
    if (vf_read_file("rtc.txt", b, sizeof(b) - 1, &n)) {
        b[n] = 0;
        s_rtc_off = strtoll(b, NULL, 10);
    } else {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        s_rtc_off = lt.tm_gmtoff;
    }
}

esp_err_t pcf85063a_init(pcf85063a_dev_t *dev, i2c_master_bus_handle_t bus, uint8_t addr)
{
    if (!dev) return ESP_ERR_INVALID_ARG;
    dev->bus_handle = bus;
    printf("I (%u) PCF85063A: PCF85063A initialized successfully\n", (unsigned)esp_log_timestamp());
    return present(addr) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t pcf85063a_get_time_date(pcf85063a_dev_t *dev, pcf85063a_datetime_t *t)
{
    (void)dev;
    pthread_mutex_lock(&s_rtc_m);
    rtc_load();
    time_t now = time(NULL) + (time_t)s_rtc_off;
    pthread_mutex_unlock(&s_rtc_m);
    struct tm tm;
    gmtime_r(&now, &tm);
    t->year = (uint16_t)(tm.tm_year + 1900);
    t->month = (uint8_t)(tm.tm_mon + 1);
    t->day = (uint8_t)tm.tm_mday;
    t->dotw = (uint8_t)tm.tm_wday;
    t->hour = (uint8_t)tm.tm_hour;
    t->min = (uint8_t)tm.tm_min;
    t->sec = (uint8_t)tm.tm_sec;
    return ESP_OK;
}

esp_err_t pcf85063a_set_time_date(pcf85063a_dev_t *dev, pcf85063a_datetime_t t)
{
    (void)dev;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = t.year - 1900;
    tm.tm_mon = t.month - 1;
    tm.tm_mday = t.day;
    tm.tm_hour = t.hour;
    tm.tm_min = t.min;
    tm.tm_sec = t.sec;
    time_t as_utc = timegm(&tm);
    pthread_mutex_lock(&s_rtc_m);
    rtc_load();
    s_rtc_off = (int64_t)as_utc - (int64_t)time(NULL);
    char b[32];
    int n = snprintf(b, sizeof(b), "%lld\n", (long long)s_rtc_off);
    vf_write_file("rtc.txt", b, (size_t)n);
    pthread_mutex_unlock(&s_rtc_m);
    return ESP_OK;
}

/* ------------------------------------------------------------ I2S and the codecs */

struct i2s_channel_obj_t { bool tx; bool enabled; uint32_t rate; uint32_t frames, descs; };
static struct i2s_channel_obj_t s_tx = { .tx = true }, s_rx = { .tx = false };

esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    if (tx) { s_tx.frames = cfg->dma_frame_num; s_tx.descs = cfg->dma_desc_num; *tx = &s_tx; }
    if (rx) { s_rx.frames = cfg->dma_frame_num; s_rx.descs = cfg->dma_desc_num; *rx = &s_rx; }
    /* the DMA buffers: internal RAM, 4 bytes a stereo 16-bit frame */
    vf_heap_reserve("i2s dma", (size_t)cfg->dma_desc_num * cfg->dma_frame_num * 4 * ((tx ? 1 : 0) + (rx ? 1 : 0)), 0);
    return ESP_OK;
}
esp_err_t i2s_del_channel(i2s_chan_handle_t h) { (void)h; return ESP_OK; }
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t h, const i2s_std_config_t *cfg)
{
    if (!h || !cfg) return ESP_ERR_INVALID_ARG;
    h->rate = cfg->clk_cfg.sample_rate_hz;
    return ESP_OK;
}
esp_err_t i2s_channel_reconfig_std_clock(i2s_chan_handle_t h, const i2s_std_clk_config_t *cfg)
{
    h->rate = cfg->sample_rate_hz;
    return ESP_OK;
}
esp_err_t i2s_channel_reconfig_std_slot(i2s_chan_handle_t h, const i2s_std_slot_config_t *cfg)
{
    (void)h; (void)cfg;
    return ESP_OK;
}
esp_err_t i2s_channel_register_event_callback(i2s_chan_handle_t h, const i2s_event_callbacks_t *cbs,
                                              void *user)
{
    (void)user;                       /* (rc6) kept, never called: vf_drv.h */
    if (!h || !cbs) return ESP_ERR_INVALID_ARG;
    if (h->enabled) return ESP_ERR_INVALID_STATE;   /* as IDF: only while disabled */
    return ESP_OK;
}
esp_err_t i2s_channel_enable(i2s_chan_handle_t h) { h->enabled = true; return ESP_OK; }
esp_err_t i2s_channel_disable(i2s_chan_handle_t h) { h->enabled = false; return ESP_OK; }

/* the speaker's clock: samples leave at the I2S rate; a write that would
   put more than the DMA ring ahead of "now" waits, as the DMA would */
static pthread_mutex_t s_aud_m = PTHREAD_MUTEX_INITIALIZER;
static int64_t s_play_end_ns;        /* when the last sample written will have played */
static uint64_t s_frames_played;
static double s_sum_sq;
static uint64_t s_sum_n;
static int s_peak;

/* (0.76.0-rc15) THE SPEAKER, RECORDED - slice 2's first step: while the
   runner's <dir>/speaker.on is there, what the firmware writes to the codec
   goes to <dir>/speaker.s16 as it is (two slots, 16 bits; the codec's own
   volume is the codec's - not applied here), 32 MB at most. Looked for
   every 50 ms of writes; flushed at every write, so the runner reads it
   once the music has stopped too. */
static FILE *s_rec;
static size_t s_rec_bytes;
static int64_t s_rec_looked;
static void speaker_rec(const int16_t *s, size_t frames, unsigned ch)
{
    int64_t now = vf_mono_ns();
    if (now - s_rec_looked > 50000000LL) {
        char p[512];
        s_rec_looked = now;
        bool want = access(vf_path("speaker.on", p, sizeof(p)), F_OK) == 0;
        if (want && !s_rec) {
            s_rec = fopen(vf_path("speaker.s16", p, sizeof(p)), "wb");
            s_rec_bytes = 0;
        } else if (!want && s_rec) {
            fclose(s_rec);
            s_rec = NULL;
        }
    }
    if (s_rec && ch == 2 && s_rec_bytes < (32u << 20)) {
        s_rec_bytes += 4 * fwrite(s, 4, frames, s_rec);
        fflush(s_rec);
    }
}

static void speaker_take(const int16_t *s, size_t frames, unsigned ch, uint32_t rate)
{
    if (!rate) rate = 48000;
    speaker_rec(s, frames, ch);
    int64_t dur = (int64_t)frames * 1000000000LL / rate;
    int64_t ring = (int64_t)(s_tx.frames ? s_tx.frames : 240) * (s_tx.descs ? s_tx.descs : 6) *
                   1000000000LL / rate;
    pthread_mutex_lock(&s_aud_m);
    int64_t now = vf_mono_ns();
    if (s_play_end_ns < now) s_play_end_ns = now;
    s_play_end_ns += dur;
    int64_t wait_until = s_play_end_ns - ring;
    s_frames_played += frames;
    for (size_t i = 0; i < frames * ch; i++) {
        int v = s[i];
        s_sum_sq += (double)v * v;
        if (abs(v) > s_peak) s_peak = abs(v);
    }
    s_sum_n += frames * ch;
    pthread_mutex_unlock(&s_aud_m);
    if (wait_until > now) vf_sleep_until_ns(wait_until);
}

esp_err_t i2s_channel_write(i2s_chan_handle_t h, const void *src, size_t n, size_t *done, uint32_t ms)
{
    (void)ms;
    if (!h || !h->tx || !h->enabled) return ESP_ERR_INVALID_STATE;
    speaker_take(src, n / 4, 2, h->rate);
    if (done) *done = n;
    return ESP_OK;
}

esp_err_t i2s_channel_read(i2s_chan_handle_t h, void *dst, size_t n, size_t *done, uint32_t ms)
{
    (void)ms;
    if (!h || h->tx || !h->enabled) return ESP_ERR_INVALID_STATE;
    memset(dst, 0, n);
    vf_sleep_until_ns(vf_mono_ns() + (int64_t)(n / 4) * 1000000000LL / (h->rate ? h->rate : 48000));
    if (done) *done = n;
    return ESP_OK;
}

struct vf_codec_if { int kind; };            /* 1: ES8311 (DAC), 2: ES7210 (mics) */
struct vf_codec_data_if { int port; };
struct vf_codec_ctrl_if { uint8_t addr; };
struct vf_codec_gpio_if { int unused; };
struct vf_codec_dev {
    esp_codec_dev_type_t type;
    bool open;
    esp_codec_dev_sample_info_t fs;
    int vol;
    float gain;
    unsigned seed;
};
static struct vf_codec_data_if s_data;
static struct vf_codec_gpio_if s_gpio;
static struct vf_codec_if s_es8311 = { 1 }, s_es7210 = { 2 };

const audio_codec_data_if_t *audio_codec_new_i2s_data(audio_codec_i2s_cfg_t *cfg)
{
    s_data.port = cfg ? cfg->port : 0;
    return &s_data;
}
const audio_codec_gpio_if_t *audio_codec_new_gpio(void) { return &s_gpio; }
const audio_codec_ctrl_if_t *audio_codec_new_i2c_ctrl(audio_codec_i2c_cfg_t *cfg)
{
    struct vf_codec_ctrl_if *c = calloc(1, sizeof(*c));
    if (c && cfg) c->addr = cfg->addr;
    return c;
}
const audio_codec_if_t *es8311_codec_new(es8311_codec_cfg_t *cfg)
{
    (void)cfg;
    printf("I (%u) ES8311: Work in Slave mode\n", (unsigned)esp_log_timestamp());
    return &s_es8311;
}
const audio_codec_if_t *es7210_codec_new(es7210_codec_cfg_t *cfg)
{
    (void)cfg;
    printf("I (%u) ES7210: Work in Slave mode\n", (unsigned)esp_log_timestamp());
    return &s_es7210;
}
esp_codec_dev_handle_t esp_codec_dev_new(esp_codec_dev_cfg_t *cfg)
{
    if (!cfg) return NULL;
    struct vf_codec_dev *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->type = cfg->dev_type;
    d->vol = 60;
    d->seed = 0x7210u + (unsigned)vf_panel.index;
    return d;
}
int esp_codec_dev_open(esp_codec_dev_handle_t h, esp_codec_dev_sample_info_t *fs)
{
    if (!h || !fs) return ESP_CODEC_DEV_INVALID_ARG;
    h->fs = *fs;
    h->open = true;
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_close(esp_codec_dev_handle_t h)
{
    if (!h) return ESP_CODEC_DEV_INVALID_ARG;
    h->open = false;
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_write(esp_codec_dev_handle_t h, void *data, int len)
{
    if (!h || !data) return ESP_CODEC_DEV_INVALID_ARG;
    if (!h->open) return ESP_CODEC_DEV_WRONG_STATE;
    unsigned ch = h->fs.channel ? h->fs.channel : 2;
    unsigned bps = h->fs.bits_per_sample ? h->fs.bits_per_sample / 8 : 2;
    speaker_take(data, (size_t)len / (ch * bps), ch, h->fs.sample_rate);
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_read(esp_codec_dev_handle_t h, void *data, int len)
{
    if (!h || !data) return ESP_CODEC_DEV_INVALID_ARG;
    if (!h->open) return ESP_CODEC_DEV_WRONG_STATE;
    /* a quiet room: a few LSBs of noise */
    int16_t *s = data;
    for (int i = 0; i < len / 2; i++) s[i] = (int16_t)noise(&h->seed, 12.0f);
    unsigned ch = h->fs.channel ? h->fs.channel : 2;
    uint32_t rate = h->fs.sample_rate ? h->fs.sample_rate : 48000;
    vf_sleep_until_ns(vf_mono_ns() + (int64_t)(len / (2 * (int)ch)) * 1000000000LL / rate);
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t h, int volume)
{
    if (!h) return ESP_CODEC_DEV_INVALID_ARG;
    h->vol = volume;
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_set_out_mute(esp_codec_dev_handle_t h, bool mute)
{
    (void)h; (void)mute;
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_set_in_gain(esp_codec_dev_handle_t h, float db)
{
    if (!h) return ESP_CODEC_DEV_INVALID_ARG;
    h->gain = db;
    return ESP_CODEC_DEV_OK;
}
void esp_codec_dev_delete(esp_codec_dev_handle_t h) { free(h); }

/* what the speaker played, for the runner (slice 2 grows this into a
   recording) */
void vf_speaker_stats(uint64_t *frames, double *rms, int *peak)
{
    pthread_mutex_lock(&s_aud_m);
    *frames = s_frames_played;
    *rms = s_sum_n ? sqrt(s_sum_sq / (double)s_sum_n) : 0.0;
    *peak = s_peak;
    pthread_mutex_unlock(&s_aud_m);
}

void vf_board_shutdown(void) { }

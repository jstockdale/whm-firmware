/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the clocks.
 *
 * Uptime (esp_timer_get_time) is this boot's microseconds on the panel's
 * own crystal: the host's monotonic clock, scaled by the panel's ppm (each
 * panel's crystal is a few ppm off, as real ones are - the drift 'tsf'
 * reports). The RTOS tick is 10 ms of uptime. The TSF is the fleet's one
 * clock - the host's monotonic clock from an epoch the runner chose,
 * identical on every panel, as on stations of one access point. The
 * system clock (gettimeofday/time/settimeofday in the firmware's objects -
 * the build renames their calls here) is this panel's own: it starts where
 * the RTC left it and moves with uptime; settimeofday() moves this panel's
 * clock only, never the host's. esp_timer callbacks run in an
 * "esp_timer" task, one at a time, as IDF's dispatch does. */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "vf.h"
#include "vf_rtos.h"
#include "vf_sys.h"

/* ------------------------------------------------------------ clocks */

int64_t vf_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static double s_rate = 1.0;         /* crystal: uptime per host second */

int64_t vf_uptime_us(void)
{
    int64_t d = vf_mono_ns() - vf_panel.boot_ns;
    return (int64_t)((double)d * s_rate / 1000.0);
}

int64_t vf_uptime_to_mono_ns(int64_t up_us)
{
    return vf_panel.boot_ns + (int64_t)((double)up_us * 1000.0 / s_rate);
}

int64_t vf_tick_ns(void) { return 1000000000LL / CONFIG_FREERTOS_HZ; }

uint32_t vf_ticks(void)
{
    return (uint32_t)(vf_uptime_us() * CONFIG_FREERTOS_HZ / 1000000LL);
}

int64_t vf_tick_deadline_ns(uint32_t ticks)
{
    int64_t now_tick = vf_uptime_us() * CONFIG_FREERTOS_HZ / 1000000LL;
    int64_t up = (now_tick + (int64_t)ticks) * 1000000LL / CONFIG_FREERTOS_HZ;
    return vf_uptime_to_mono_ns(up);
}

void vf_sleep_until_ns(int64_t ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

int64_t vf_tsf_us(void)
{
    /* (rc16) the access point it is on: the second one's TSF began later */
    return (vf_mono_ns() - vf_panel.tsf_epoch_ns - (vf_panel.ap == 1 ? VF_AP1_LATE_NS : 0)) / 1000;
}

/* the system clock: wall = base + uptime */
static pthread_mutex_t s_wall_m = PTHREAD_MUTEX_INITIALIZER;
static int64_t s_wall_base_us;      /* the wall clock at uptime 0 */

int64_t vf_wall_us(void)
{
    pthread_mutex_lock(&s_wall_m);
    int64_t b = s_wall_base_us;
    pthread_mutex_unlock(&s_wall_m);
    return b + vf_uptime_us();
}

void vf_wall_set_us(int64_t unix_us)
{
    pthread_mutex_lock(&s_wall_m);
    s_wall_base_us = unix_us - vf_uptime_us();
    pthread_mutex_unlock(&s_wall_m);
}

/* the system clock across resets: 0 (1970) after a power-on; across a
   software reset, a panic or a watchdog the RTC timer keeps it
   (CONFIG_ESP_TIME_FUNCS_USE_RTC_TIMER) - so the panel leaves it in its
   folder as it ends (wall.txt: the clock and the host's real time then) */
void vf_time_init(void)
{
    s_rate = 1.0 + vf_panel.ppm / 1e6;
    s_wall_base_us = vf_panel.rtc_unix_us;
    if (vf_panel.reset != 1 /* POWERON */) {
        char b[96] = "";
        size_t n = 0;
        long long wall = 0, real = 0;
        if (vf_read_file("wall.txt", b, sizeof(b) - 1, &n)) {
            b[n] = 0;
            if (sscanf(b, "%lld %lld", &wall, &real) == 2) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                int64_t now_real = (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
                s_wall_base_us = (int64_t)wall + (now_real - (int64_t)real);
            }
        }
    }
}

void vf_time_save(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    char b[96];
    int n = snprintf(b, sizeof(b), "%lld %lld\n", (long long)vf_wall_us(),
                     (long long)((int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000));
    vf_write_file("wall.txt", b, (size_t)n);
}

/* the firmware's calls (renamed at build time) */
int vf_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    if (tv) {
        int64_t w = vf_wall_us();
        tv->tv_sec = (time_t)(w / 1000000LL);
        tv->tv_usec = (suseconds_t)(w % 1000000LL);
        if (tv->tv_usec < 0) { tv->tv_usec += 1000000; tv->tv_sec--; }
    }
    return 0;
}

int vf_settimeofday(const struct timeval *tv, const void *tz)
{
    (void)tz;
    if (!tv) { errno = EINVAL; return -1; }
    vf_wall_set_us((int64_t)tv->tv_sec * 1000000LL + tv->tv_usec);
    return 0;
}

time_t vf_time(time_t *t)
{
    time_t v = (time_t)(vf_wall_us() / 1000000LL);
    if (t) *t = v;
    return v;
}

int vf_clock_gettime(clockid_t id, struct timespec *ts)
{
    int64_t us;
    if (id == CLOCK_REALTIME) us = vf_wall_us();
    else us = vf_uptime_us();          /* CLOCK_MONOTONIC: newlib's is uptime */
    ts->tv_sec = (time_t)(us / 1000000LL);
    ts->tv_nsec = (long)(us % 1000000LL) * 1000L;
    return 0;
}

int vf_usleep(unsigned us)
{
    /* newlib's usleep on IDF: vTaskDelay for whole ticks, esp_rom_delay_us
       for the rest */
    vf_sleep_until_ns(vf_mono_ns() + (int64_t)us * 1000);
    return 0;
}

unsigned vf_sleep(unsigned s)
{
    vf_sleep_until_ns(vf_mono_ns() + (int64_t)s * 1000000000LL);
    return 0;
}

/* ------------------------------------------------------------ esp_timer */

int64_t esp_timer_get_time(void) { return vf_uptime_us(); }

struct esp_timer {
    esp_timer_cb_t cb;
    void *arg;
    char name[24];
    int64_t at_us;           /* uptime of the next fire; <0: idle */
    int64_t period_us;       /* 0: once */
    struct esp_timer *next;
};

static pthread_mutex_t s_tm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_tc;
static struct esp_timer *s_timers;
static bool s_timer_task_up;

static void timer_task(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_tm);
    for (;;) {
        struct esp_timer *due = NULL;
        int64_t soonest = -1;
        int64_t now = vf_uptime_us();
        for (struct esp_timer *t = s_timers; t; t = t->next) {
            if (t->at_us < 0) continue;
            if (t->at_us <= now && (!due || t->at_us < due->at_us)) due = t;
            if (soonest < 0 || t->at_us < soonest) soonest = t->at_us;
        }
        if (due) {
            esp_timer_cb_t cb = due->cb;
            void *a = due->arg;
            if (due->period_us > 0) {
                due->at_us += due->period_us;
                if (due->at_us <= now) due->at_us = now + due->period_us;
            } else {
                due->at_us = -1;
            }
            pthread_mutex_unlock(&s_tm);
            cb(a);
            pthread_mutex_lock(&s_tm);
            continue;
        }
        if (soonest < 0) {
            pthread_cond_wait(&s_tc, &s_tm);
        } else {
            int64_t ns = vf_uptime_to_mono_ns(soonest);
            struct timespec ts = { .tv_sec = (time_t)(ns / 1000000000LL),
                                   .tv_nsec = (long)(ns % 1000000000LL) };
            pthread_cond_timedwait(&s_tc, &s_tm, &ts);
        }
    }
}

esp_err_t esp_timer_init(void)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&s_tc, &a);
    pthread_condattr_destroy(&a);
    if (!s_timer_task_up) {
        s_timer_task_up = true;
        xTaskCreatePinnedToCore(timer_task, "esp_timer", CONFIG_ESP_TIMER_TASK_STACK_SIZE, NULL,
                                22, NULL, 0);
    }
    return ESP_OK;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    if (!args || !args->callback || !out) return ESP_ERR_INVALID_ARG;
    struct esp_timer *t = calloc(1, sizeof(*t));
    if (!t) return ESP_ERR_NO_MEM;
    t->cb = args->callback;
    t->arg = args->arg;
    snprintf(t->name, sizeof(t->name), "%s", args->name ? args->name : "");
    t->at_us = -1;
    vf_heap_stack(sizeof(*t) + 16, MALLOC_CAP_INTERNAL, true);
    pthread_mutex_lock(&s_tm);
    t->next = s_timers;
    s_timers = t;
    pthread_mutex_unlock(&s_tm);
    *out = t;
    return ESP_OK;
}

static esp_err_t timer_arm(esp_timer_handle_t t, uint64_t us, bool periodic, bool restart)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_tm);
    if (!restart && t->at_us >= 0) {
        pthread_mutex_unlock(&s_tm);
        return ESP_ERR_INVALID_STATE;
    }
    if (restart && t->at_us < 0) {
        pthread_mutex_unlock(&s_tm);
        return ESP_ERR_INVALID_STATE;
    }
    t->at_us = vf_uptime_us() + (int64_t)us;
    t->period_us = periodic ? (int64_t)us : 0;
    pthread_cond_broadcast(&s_tc);
    pthread_mutex_unlock(&s_tm);
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us) { return timer_arm(t, us, false, false); }
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t us) { return timer_arm(t, us, true, false); }
esp_err_t esp_timer_restart(esp_timer_handle_t t, uint64_t us)
{
    bool per;
    pthread_mutex_lock(&s_tm);
    per = t && t->period_us > 0;
    pthread_mutex_unlock(&s_tm);
    return timer_arm(t, us, per, true);
}

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_tm);
    esp_err_t r = t->at_us < 0 ? ESP_ERR_INVALID_STATE : ESP_OK;
    t->at_us = -1;
    pthread_mutex_unlock(&s_tm);
    return r;
}

esp_err_t esp_timer_delete(esp_timer_handle_t t)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&s_tm);
    if (t->at_us >= 0) {
        pthread_mutex_unlock(&s_tm);
        return ESP_ERR_INVALID_STATE;
    }
    for (struct esp_timer **p = &s_timers; *p; p = &(*p)->next)
        if (*p == t) { *p = t->next; break; }
    pthread_mutex_unlock(&s_tm);
    vf_heap_stack(sizeof(*t) + 16, MALLOC_CAP_INTERNAL, false);
    free(t);
    return ESP_OK;
}

bool esp_timer_is_active(esp_timer_handle_t t)
{
    pthread_mutex_lock(&s_tm);
    bool r = t && t->at_us >= 0;
    pthread_mutex_unlock(&s_tm);
    return r;
}

int64_t esp_timer_get_next_alarm(void)
{
    int64_t r = INT64_MAX;
    pthread_mutex_lock(&s_tm);
    for (struct esp_timer *t = s_timers; t; t = t->next)
        if (t->at_us >= 0 && t->at_us < r) r = t->at_us;
    pthread_mutex_unlock(&s_tm);
    return r;
}

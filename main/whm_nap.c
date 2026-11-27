/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* whm_nap.c - a sub-tick wait that blocks (whm_nap.h). */
#include "whm_nap.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static esp_timer_handle_t s_tmr;
static SemaphoreHandle_t s_done;       /* the timer's wake */
static SemaphoreHandle_t s_one;        /* one napper at a time */

static void nap_cb(void *arg)
{
    (void)arg;
    xSemaphoreGive(s_done);
}

void whm_nap_init(void)
{
    if (s_tmr) return;
    s_done = xSemaphoreCreateBinary();
    s_one = xSemaphoreCreateMutex();
    if (!s_done || !s_one) return;
    const esp_timer_create_args_t a = { .callback = nap_cb, .name = "whm_nap" };
    esp_timer_handle_t t = NULL;
    if (esp_timer_create(&a, &t) == ESP_OK) s_tmr = t;
}

void whm_nap_us(uint32_t us)
{
    if (us < 50 || !s_tmr || xSemaphoreTake(s_one, pdMS_TO_TICKS(20)) != pdTRUE) {
        esp_rom_delay_us(us);
        return;
    }
    xSemaphoreTake(s_done, 0);                 /* a stale wake from before */
    if (esp_timer_start_once(s_tmr, us) == ESP_OK) {
        if (xSemaphoreTake(s_done, pdMS_TO_TICKS(20) + 1) != pdTRUE)
            esp_timer_stop(s_tmr);             /* never late into the next */
    } else {
        esp_rom_delay_us(us);
    }
    xSemaphoreGive(s_one);
}

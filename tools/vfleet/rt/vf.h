/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the runtime's own shared state (not the firmware's).
 *
 * One process is one panel. tools/vfleet/vfleet.py starts it inside the
 * panel's network namespace with its folder, its name and the fleet's
 * clock; the panel's stdin/stdout are its USB console. A process exit is a
 * reset: 0 when the fleet powers it off, VF_EXIT_SW for esp_restart(),
 * VF_EXIT_PANIC for a crash, an abort or a failed assert - the runner
 * starts it again and tells the next boot why (esp_reset_reason()). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>

#define VF_EXIT_OFF 0
#define VF_EXIT_SW 75
#define VF_EXIT_PANIC 76
#define VF_EXIT_TASK_WDT 77
#define VF_EXIT_INT_WDT 78
#define VF_EXIT_FATAL 79        /* the runtime itself could not go on */

#define VF_AP1_LATE_NS 37000000000LL   /* the second access point's TSF 0, after the first's */

typedef struct {
    char name[17];              /* the fleet name it is provisioned as (logs only) */
    int index;
    char dir[512];              /* the panel's folder: nvs, sd/, flash.bin, rtc, glass */
    uint8_t mac[6];
    int reset;                  /* esp_reset_reason_t of this boot */
    int64_t tsf_epoch_ns;       /* CLOCK_MONOTONIC ns at TSF 0: the fleet's, shared */
    /* (0.76.0-rc16) TWO ACCESS POINTS: one network, two radios, two TSFs
       (the second started VF_AP1_LATE_NS later). aps: how many the network
       has (1: as ever); ap_boot: the one this panel hears strongest - what
       an unpinned join takes; ap_hear: a bit for each it hears at all; ap:
       the one it is on now (vf_net.c's association) */
    int aps, ap_boot, ap_hear;
    volatile int ap;
    int64_t boot_ns;            /* CLOCK_MONOTONIC ns at this boot */
    double ppm;                 /* this panel's crystal: its uptime runs (1 + ppm/1e6) fast */
    int64_t rtc_unix_us;        /* the system clock at boot (the RTC kept it), 0: none */
    unsigned boots;             /* this panel's boots so far, this one included */
    char fw_image[512];         /* the release's ESP image: the running slot */
    char version[32];
    bool quiet_boot;
} vf_panel_t;
extern vf_panel_t vf_panel;

/* clocks */
int64_t vf_mono_ns(void);                 /* the host's CLOCK_MONOTONIC */
int64_t vf_uptime_us(void);               /* esp_timer_get_time(): this panel's crystal */
int64_t vf_uptime_to_mono_ns(int64_t up_us);
int64_t vf_tick_ns(void);                 /* one RTOS tick */
uint32_t vf_ticks(void);                  /* xTaskGetTickCount() */
int64_t vf_tick_deadline_ns(uint32_t ticks); /* CLOCK_MONOTONIC ns of the tick boundary n from now */
void vf_sleep_until_ns(int64_t mono_ns);
int64_t vf_tsf_us(void);                  /* the fleet's TSF */
int64_t vf_wall_us(void);                 /* the system clock (gettimeofday) */
void vf_wall_set_us(int64_t unix_us);

/* the runtime's own messages: to the console like IDF's, and to the runner */
void vf_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vf_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
void vf_may_block(const char *what);     /* (rc2) fatal inside a critical section */
int64_t vf_wifi_tsf_raw(int ifx);        /* the TSF, unchecked (the runtime's own) */
FILE **vf_task_stdout(void);        /* the running task's stdout (inc/stdio.h) */
void vf_panic(const char *reason, const char *detail) __attribute__((noreturn));
void vf_exit(int code) __attribute__((noreturn));

/* the panel's files */
const char *vf_path(const char *rel, char *buf, size_t n);   /* <dir>/<rel> */
bool vf_read_file(const char *rel, void *buf, size_t n, size_t *got);
bool vf_write_file(const char *rel, const void *buf, size_t n);
const char *vf_sd_dir(void);              /* the SD card's root on the host */

/* the heap model (vf_heap.c) */
void vf_heap_reserve(const char *what, int64_t internal, int64_t psram);   /* < 0: given back */
void vf_heap_calibrate(void);
void vf_heap_init(void);
void *vf_heap_alloc(size_t n, uint32_t caps, bool zero);
void vf_heap_free(void *p);
void *vf_heap_realloc(void *p, size_t n, uint32_t caps);
void vf_heap_stack(size_t bytes, uint32_t caps, bool take);

/* the tasks' registry for the runtime's own threads */
void vf_rtos_init(void);
void vf_rtos_adopt(const char *name, unsigned prio);   /* this thread is a task now */
void vf_rtos_dump(FILE *f);
const char *vf_task_name_self(void);

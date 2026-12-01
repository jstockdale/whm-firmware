/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the heap - a model of the device's, not a measure.
 *
 * Two pools, internal RAM and PSRAM, sized so a panel starts app_main with
 * what the bench's boards print there (internal 276 KB, PSRAM 16242 KB
 * free - the 0.74.2-rc7 bench log). Every allocation the firmware makes -
 * malloc and friends in its objects and in IDF's HTTP server, cJSON and
 * console (the build renames their calls here), heap_caps_*, task stacks,
 * queues, timers - is charged to the pool IDF would take it from:
 * heap_caps by its caps; malloc() under 8 KB from internal RAM, larger
 * from PSRAM (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL), never into the last
 * 64 KB of internal RAM (CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL). What runs
 * on the device but not here - the Wi-Fi driver and lwIP, the HUB75 DMA
 * buffers, the I2S DMA, mDNS - is charged once, where it is started
 * (vf_heap_reserve), sized to the drops the bench log shows.
 *
 * So 'mem', 'status brief' and the boot audit print numbers near the
 * device's, and what the firmware leaks shows as it would. No
 * fragmentation: the largest free block is the free total. An allocation
 * the device's pool could not hold is still made (a warning to the runner's
 * log says it would have failed). */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vf.h"
#include "vf_sys.h"

#define KB 1024
#define INT_AT_APP_MAIN (276 * KB + 512)
#define EXT_AT_APP_MAIN (16242 * KB + 512)
#define ALWAYS_INTERNAL CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
#define RESERVE_INTERNAL CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL
#define MAGIC_A 0x56464850u   /* "VFHP" */
#define MAGIC_B 0x41434f4cu

enum { P_INT, P_EXT };

typedef struct {
    uint32_t a;
    uint32_t size;
    uint32_t pool;
    uint32_t site;              /* who allocated it (the caller's address) */
    uint32_t pad[3];
    uint32_t b;
} hdr_t;                        /* 32 bytes: the payload stays 16-aligned */

/* where the heap is held: outstanding bytes by call site, for 'vfleet.py
   heap <panel>' (the dump at exit and on request) */
#define SITES 512
static struct { uint32_t site; int64_t bytes; int64_t blocks; } s_sites[SITES];

static void site_add(uint32_t site, int64_t bytes, int64_t blocks)
{
    unsigned h = (site >> 2) % SITES;
    for (unsigned i = 0; i < SITES; i++) {
        unsigned k = (h + i) % SITES;
        if (s_sites[k].site == site || s_sites[k].site == 0) {
            s_sites[k].site = site;
            s_sites[k].bytes += bytes;
            s_sites[k].blocks += blocks;
            return;
        }
    }
}

static pthread_mutex_t s_hm = PTHREAD_MUTEX_INITIALIZER;
static int64_t s_cap[2], s_used[2], s_min_free[2];
static uint32_t s_blocks[2];
static bool s_calibrated;
static unsigned s_overdraws;

static int64_t pool_free(int p) { return s_cap[p] - s_used[p]; }

static void charge(int p, int64_t n)
{
    s_used[p] += n;
    int64_t f = pool_free(p);
    if (f < s_min_free[p]) s_min_free[p] = f;
    if (f < 0 && n > 0 && s_overdraws++ < 20)
        fprintf(stderr, "vfleet: heap model: %s RAM overdrawn by %lld bytes (the device would "
                        "have refused an allocation of %lld)\n",
                p == P_INT ? "internal" : "PSRAM", (long long)-f, (long long)n);
}

void vf_heap_init(void)
{
    /* before app_main the runtime's own tasks are charged; the pools are
       sized when app_main starts (vf_heap_calibrate) */
    s_cap[P_INT] = INT_AT_APP_MAIN;
    s_cap[P_EXT] = EXT_AT_APP_MAIN;
    s_min_free[P_INT] = s_cap[P_INT];
    s_min_free[P_EXT] = s_cap[P_EXT];
}

void vf_heap_calibrate(void)
{
    pthread_mutex_lock(&s_hm);
    if (!s_calibrated) {
        s_calibrated = true;
        s_cap[P_INT] = INT_AT_APP_MAIN + s_used[P_INT];
        s_cap[P_EXT] = EXT_AT_APP_MAIN + s_used[P_EXT];
        s_min_free[P_INT] = pool_free(P_INT);
        s_min_free[P_EXT] = pool_free(P_EXT);
    }
    pthread_mutex_unlock(&s_hm);
}

void vf_heap_reserve(const char *what, int64_t internal, int64_t psram)
{
    (void)what;
    pthread_mutex_lock(&s_hm);
    charge(P_INT, internal);
    charge(P_EXT, psram);
    site_add((uint32_t)(uintptr_t)__builtin_return_address(0), internal + psram, internal + psram > 0 ? 1 : -1);
    pthread_mutex_unlock(&s_hm);
}

void vf_heap_stack(size_t bytes, uint32_t caps, bool take)
{
    if (!caps) return;
    int p = (caps & MALLOC_CAP_SPIRAM) ? P_EXT : P_INT;
    int64_t n = (int64_t)bytes + 352;        /* + the TCB, from internal on the device */
    pthread_mutex_lock(&s_hm);
    site_add((uint32_t)(uintptr_t)__builtin_return_address(0), take ? n : -n, take ? 1 : -1);
    if (p == P_EXT) {
        charge(P_EXT, take ? (int64_t)bytes : -(int64_t)bytes);
        charge(P_INT, take ? 352 : -352);
    } else {
        charge(P_INT, take ? n : -n);
    }
    pthread_mutex_unlock(&s_hm);
}

/* the pool IDF's allocator would use (heap_caps_malloc / malloc) */
static int pick(size_t n, uint32_t caps, bool is_malloc)
{
    if (caps & MALLOC_CAP_SPIRAM) return P_EXT;
    if (caps & (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_IRAM_8BIT | MALLOC_CAP_EXEC |
                MALLOC_CAP_RETENTION | MALLOC_CAP_RTCRAM))
        return P_INT;
    /* default caps (malloc, 8BIT, 32BIT, DEFAULT): PSRAM may serve */
    if (n >= ALWAYS_INTERNAL) return pool_free(P_EXT) >= (int64_t)n ? P_EXT : P_INT;
    int64_t floor = is_malloc ? RESERVE_INTERNAL : 0;
    if (pool_free(P_INT) - (int64_t)n >= floor) return P_INT;
    return pool_free(P_EXT) >= (int64_t)n ? P_EXT : P_INT;
}

static void *take(size_t n, uint32_t caps, bool zero, bool is_malloc, void *site)
{
    if (n > 0x7FFFFFF0u) return NULL;
    hdr_t *h = zero ? calloc(1, sizeof(hdr_t) + n) : malloc(sizeof(hdr_t) + n);
    if (!h) return NULL;
    pthread_mutex_lock(&s_hm);
    int p = pick(n, caps, is_malloc);
    charge(p, (int64_t)n + 8);               /* + the allocator's own header */
    s_blocks[p]++;
    site_add((uint32_t)(uintptr_t)site, (int64_t)n + 8, 1);
    pthread_mutex_unlock(&s_hm);
    h->a = MAGIC_A;
    h->size = (uint32_t)n;
    h->pool = (uint32_t)p;
    h->site = (uint32_t)(uintptr_t)site;
    h->b = MAGIC_B;
    return h + 1;
}

static hdr_t *ours(void *p)
{
    if (!p) return NULL;
    hdr_t *h = (hdr_t *)p - 1;
    return (h->a == MAGIC_A && h->b == MAGIC_B) ? h : NULL;
}

#define CALLER __builtin_return_address(0)
void *vf_heap_alloc(size_t n, uint32_t caps, bool zero) { return take(n, caps, zero, false, CALLER); }

void vf_heap_free(void *p)
{
    if (!p) return;
    hdr_t *h = ours(p);
    if (!h) {                     /* glibc's own (asprintf, realpath, ...) */
        free(p);
        return;
    }
    pthread_mutex_lock(&s_hm);
    charge((int)h->pool, -((int64_t)h->size + 8));
    s_blocks[h->pool]--;
    site_add(h->site, -((int64_t)h->size + 8), -1);
    pthread_mutex_unlock(&s_hm);
    h->a = 0;
    h->b = 0;
    free(h);
}

void *vf_heap_realloc(void *p, size_t n, uint32_t caps)
{
    if (!p) return take(n, caps, false, true, CALLER);
    if (!n) {
        vf_heap_free(p);
        return NULL;
    }
    hdr_t *h = ours(p);
    if (!h) return realloc(p, n);
    size_t old = h->size;
    void *q = take(n, caps ? caps : (h->pool == P_EXT ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL), false, false,
                   (void *)(uintptr_t)h->site);
    if (!q) return NULL;
    memcpy(q, p, old < n ? old : n);
    vf_heap_free(p);
    return q;
}

/* ---- the firmware's malloc family (renamed at build time) */
void *vf_malloc(size_t n) { return take(n, MALLOC_CAP_DEFAULT, false, true, CALLER); }
void *vf_calloc(size_t k, size_t n)
{
    if (n && k > SIZE_MAX / n) return NULL;
    return take(k * n, MALLOC_CAP_DEFAULT, true, true, CALLER);
}
void *vf_realloc(void *p, size_t n) { return vf_heap_realloc(p, n, 0); }
void vf_free(void *p) { vf_heap_free(p); }
char *vf_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = take(n, MALLOC_CAP_DEFAULT, false, true, CALLER);
    if (d) memcpy(d, s, n);
    return d;
}
char *vf_strndup(const char *s, size_t m)
{
    size_t n = strnlen(s, m);
    char *d = take(n + 1, MALLOC_CAP_DEFAULT, false, true, CALLER);
    if (d) {
        memcpy(d, s, n);
        d[n] = 0;
    }
    return d;
}

/* ---- heap_caps */
void *heap_caps_malloc(size_t n, uint32_t caps) { return take(n, caps, false, false, CALLER); }
void *heap_caps_calloc(size_t k, size_t n, uint32_t caps)
{
    if (n && k > SIZE_MAX / n) return NULL;
    return take(k * n, caps, true, false, CALLER);
}
void *heap_caps_realloc(void *p, size_t n, uint32_t caps) { return vf_heap_realloc(p, n, caps); }
void *heap_caps_aligned_alloc(size_t al, size_t n, uint32_t caps)
{
    (void)al;                     /* 16-aligned already; larger alignments: not asked */
    return take(n, caps, false, false, CALLER);
}
void *heap_caps_aligned_calloc(size_t al, size_t k, size_t n, uint32_t caps)
{
    (void)al;
    return heap_caps_calloc(k, n, caps);
}
void heap_caps_aligned_free(void *p) { vf_heap_free(p); }
void heap_caps_free(void *p) { vf_heap_free(p); }
void *heap_caps_malloc_prefer(size_t size, size_t num, ...)
{
    va_list ap;
    va_start(ap, num);
    uint32_t caps = num ? va_arg(ap, uint32_t) : MALLOC_CAP_DEFAULT;
    va_end(ap);
    return take(size, caps, false, false, CALLER);
}

static int pool_of_caps(uint32_t caps)
{
    return (caps & MALLOC_CAP_SPIRAM) ? P_EXT : P_INT;
}

size_t heap_caps_get_free_size(uint32_t caps)
{
    pthread_mutex_lock(&s_hm);
    int64_t f;
    if ((caps & ~(MALLOC_CAP_8BIT | MALLOC_CAP_32BIT | MALLOC_CAP_DEFAULT)) == 0)
        f = (pool_free(P_INT) > 0 ? pool_free(P_INT) : 0) + (pool_free(P_EXT) > 0 ? pool_free(P_EXT) : 0);
    else
        f = pool_free(pool_of_caps(caps));
    pthread_mutex_unlock(&s_hm);
    return f > 0 ? (size_t)f : 0;
}

size_t heap_caps_get_total_size(uint32_t caps)
{
    pthread_mutex_lock(&s_hm);
    int64_t t = s_cap[pool_of_caps(caps)];
    pthread_mutex_unlock(&s_hm);
    return (size_t)t;
}

size_t heap_caps_get_minimum_free_size(uint32_t caps)
{
    pthread_mutex_lock(&s_hm);
    int64_t m = s_min_free[pool_of_caps(caps)];
    pthread_mutex_unlock(&s_hm);
    return m > 0 ? (size_t)m : 0;
}

/* (0.76.0-rc9) the panels' failed-allocation counters ('media status'):
   the virtual heap's failures are its own; the hook is kept, not called */
static esp_alloc_failed_hook_t s_failed_hook;
esp_err_t heap_caps_register_failed_alloc_callback(esp_alloc_failed_hook_t cb)
{
    s_failed_hook = cb;
    (void)s_failed_hook;
    return ESP_OK;
}

size_t heap_caps_get_largest_free_block(uint32_t caps)
{
    size_t f = heap_caps_get_free_size(caps & (MALLOC_CAP_SPIRAM | MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)
                                           ? caps : MALLOC_CAP_INTERNAL);
    return f;
}

void heap_caps_get_info(multi_heap_info_t *info, uint32_t caps)
{
    int p = pool_of_caps(caps);
    pthread_mutex_lock(&s_hm);
    int64_t f = pool_free(p), m = s_min_free[p];
    memset(info, 0, sizeof(*info));
    info->total_free_bytes = f > 0 ? (size_t)f : 0;
    info->total_allocated_bytes = (size_t)s_used[p];
    info->largest_free_block = info->total_free_bytes;
    info->minimum_free_bytes = m > 0 ? (size_t)m : 0;
    info->allocated_blocks = s_blocks[p];
    info->free_blocks = 1;
    info->total_blocks = s_blocks[p] + 1;
    pthread_mutex_unlock(&s_hm);
}

bool heap_caps_check_integrity_all(bool print_errors) { (void)print_errors; return true; }
bool heap_caps_check_integrity(uint32_t caps, bool print_errors) { (void)caps; (void)print_errors; return true; }
void heap_caps_print_heap_info(uint32_t caps)
{
    multi_heap_info_t i;
    heap_caps_get_info(&i, caps);
    printf("Heap summary for capabilities 0x%08X:\n  free %u, allocated %u, min free %u, largest %u\n",
           (unsigned)caps, (unsigned)i.total_free_bytes, (unsigned)i.total_allocated_bytes,
           (unsigned)i.minimum_free_bytes, (unsigned)i.largest_free_block);
}
void heap_caps_malloc_extmem_enable(size_t limit) { (void)limit; }

uint32_t esp_get_free_heap_size(void) { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_DEFAULT); }
uint32_t esp_get_free_internal_heap_size(void) { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL); }
uint32_t esp_get_minimum_free_heap_size(void)
{
    return (uint32_t)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) +
                      heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}

/* the heap's holders, largest first (vfleet.py symbolises the addresses) */
void vf_heap_dump(FILE *f)
{
    static bool picked[SITES];
    pthread_mutex_lock(&s_hm);
    fprintf(f, "vfleet: heap model: internal free %lld (min %lld), psram free %lld (min %lld)\n",
            (long long)pool_free(P_INT), (long long)s_min_free[P_INT], (long long)pool_free(P_EXT),
            (long long)s_min_free[P_EXT]);
    memset(picked, 0, sizeof(picked));
    {
        int64_t pos = 0, neg = 0;
        int n = 0;
        for (int i = 0; i < SITES; i++)
            if (s_sites[i].site) {
                n++;
                if (s_sites[i].bytes > 0) pos += s_sites[i].bytes;
                else neg += s_sites[i].bytes;
            }
        fprintf(f, "vfleet: heap model: used int %lld ext %lld cap int %lld ext %lld; %d sites, +%lld %lld\n",
                (long long)s_used[P_INT], (long long)s_used[P_EXT], (long long)s_cap[P_INT],
                (long long)s_cap[P_EXT], n, (long long)pos, (long long)neg);
        for (int i = 0; i < SITES; i++)
            if (s_sites[i].site && s_sites[i].bytes < 0)
                fprintf(f, "vfleet: heap giver 0x%08x %8lld bytes in %lld blocks\n", s_sites[i].site,
                        (long long)s_sites[i].bytes, (long long)s_sites[i].blocks);
    }
    for (int k = 0; k < 25; k++) {
        int best = -1;
        for (int i = 0; i < SITES; i++)
            if (!picked[i] && s_sites[i].site && s_sites[i].bytes > 0 &&
                (best < 0 || s_sites[i].bytes > s_sites[best].bytes))
                best = i;
        if (best < 0) break;
        picked[best] = true;
        fprintf(f, "vfleet: heap holder 0x%08x %8lld bytes in %lld blocks\n", s_sites[best].site,
                (long long)s_sites[best].bytes, (long long)s_sites[best].blocks);
    }
    pthread_mutex_unlock(&s_hm);
}

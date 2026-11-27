/* the drain task as a real thread; a task notification as a counted
   condition (one notifier, one waiter - as on the panel) */
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_timer.h"
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static uint32_t note;
static struct { TaskFunction_t f; void *a; } g_t;
static void *tramp(void *p) { (void)p; g_t.f(g_t.a); return 0; }
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t f, const char *n, uint32_t st,
                                   void *a, int pr, TaskHandle_t *h, int core)
{
    (void)n; (void)st; (void)pr; (void)core;
    g_t.f = f; g_t.a = a;
    pthread_t th;
    if (pthread_create(&th, 0, tramp, 0)) return 0;
    if (h) *h = (TaskHandle_t)&g_t;
    return pdPASS;
}
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    pthread_mutex_lock(&m);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long ns = ts.tv_nsec + (long)ticks * 10000000L;
    ts.tv_sec += ns / 1000000000L;
    ts.tv_nsec = ns % 1000000000L;
    while (!note && pthread_cond_timedwait(&cv, &m, &ts) != ETIMEDOUT) { }
    uint32_t r = note;
    if (clear) note = 0; else if (note) note--;
    pthread_mutex_unlock(&m);
    return r;
}
BaseType_t xTaskCreateWithCaps(TaskFunction_t f, const char *n, uint32_t st,
                               void *a, int pr, TaskHandle_t *h, uint32_t caps)
{
    (void)caps;
    return xTaskCreatePinnedToCore(f, n, st, a, pr, h, tskNO_AFFINITY);
}
int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
void xTaskNotifyGive(TaskHandle_t h)
{
    (void)h;
    pthread_mutex_lock(&m);
    note++;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&m);
}

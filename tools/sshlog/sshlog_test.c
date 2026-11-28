/* SSH LOG TEE (0.74.2-rc7; the 0.74.1 review's #17): the display task's
   log lines never wait for the tee's lock. components/whssh/whssh_log.c,
   unmodified, against a lock this test holds or frees and a task it names.
   While an SSH session is live, a line the display task logs with the lock
   held skips the SSH copy at once (counted) and still reaches USB; any
   other task still waits up to 20 ms; a free lock takes every line.
   usage (repo root): sh tools/sshlog/run.sh [srcdir: components/whssh] */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "esp_log.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "whssh.h"

static int g_held, g_lock, g_fail;
static TickType_t g_wait = 12345;
static void *g_cur;
static char g_usb[256];
static vprintf_like_t g_tee;
static int DISPLAY, OTHER;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &g_lock; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t)
{
    (void)s;
    g_wait = t;
    return g_held ? pdFALSE : pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return g_cur; }
static int usb(const char *fmt, va_list ap) { return vsnprintf(g_usb, sizeof g_usb, fmt, ap); }
vprintf_like_t esp_log_set_vprintf(vprintf_like_t f) { g_tee = f; return usb; }
static void logl(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_tee(fmt, ap);
    va_end(ap);
}
#define CHECK(c, ...) do { printf("  %s  ", (c) ? "ok  " : "FAIL"); printf(__VA_ARGS__); \
    printf("\n"); if (!(c)) g_fail = 1; } while (0)

int main(void)
{
    printf("SSH LOG TEE (rc7): components/whssh/whssh_log.c\n");
    whssh_log_hook_init();
    whssh_log_set_active(true);
    whssh_log_nowait(&DISPLAY);
    char got[200];
    while (whssh_log_take(got, sizeof got)) { }
    whssh_log_dropped_take();
    g_held = 1; g_cur = &DISPLAY; g_usb[0] = 0;
    logl("frame %d\n", 1);
    unsigned d = whssh_log_dropped_take();
    CHECK(g_wait == 0 && d == 1 && !strcmp(g_usb, "frame 1\n"),
          "the display task, the lock held: no wait (%u ticks), the SSH copy skipped "
          "and counted (%u), USB still has it ('%.7s')", (unsigned)g_wait, d, g_usb);
    g_cur = &OTHER; g_usb[0] = 0;
    logl("other %d\n", 2);
    CHECK(g_wait == pdMS_TO_TICKS(20) && !strcmp(g_usb, "other 2\n"),
          "any other task still waits up to 20 ms (%u ticks), USB has it", (unsigned)g_wait);
    whssh_log_dropped_take();
    g_held = 0; g_cur = &DISPLAY;
    logl("frame %d\n", 3);
    bool took = whssh_log_take(got, sizeof got);
    CHECK(took && !strcmp(got, "frame 3\n"), "the lock free: the display task's line is in the "
          "SSH copy ('%.7s')", took ? got : "");
    printf("SSH LOG TEE: %s\n", g_fail ? "FAILURES" : "ALL PASS");
    return g_fail;
}

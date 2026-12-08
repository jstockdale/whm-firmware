/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the panel's boot, its resets and its end; the chip.
 *
 *   vpanel --dir <folder> --name One --mac 02:57:48:4d:00:01
 *          --tsf-epoch-ns N [--reset POWERON|SW|PANIC|TASK_WDT|INT_WDT]
 *          [--ppm 12.5] [--rtc-us U] [--boots N] [--fw-image <bin>]
 *
 * What the device prints before app_main (ROM, bootloader, IDF's start)
 * is not printed - one line says which virtual panel this is and why it
 * started. A crash prints what IDF's panic handler prints (the first line
 * the bench and a person look for - "Guru Meditation Error", "abort() was
 * called", "assert failed" - the host's backtrace, "Rebooting...") and the
 * process ends with the code the runner restarts it on. */
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include "vf.h"
#include "vf_rtos.h"
#include "vf_sys.h"
#include "esp_log.h"

vf_panel_t vf_panel;

void app_main(void);
void vf_time_init(void);
void vf_heap_init(void);
void vf_console_io_init(void);
void vf_display_off(void);
void vf_board_shutdown(void);
void vf_part_init(const char *csv, const char *fw_image);
void vf_time_save(void);
void vf_heap_dump(FILE *f);
void vf_nvs_dump(FILE *f);

/* the firmware's coverage counters, written out before the process
   ends (_exit runs no atexit handler). A strong reference: a weak one
   does not pull libgcov's dump out of the archive, and was NULL */
extern void __gcov_dump(void);

static pthread_mutex_t s_end_m = PTHREAD_MUTEX_INITIALIZER;
static shutdown_handler_t s_shutdown[8];
static int s_nshutdown;

/* ------------------------------------------------------------ the end */

static void flush_all(void)
{
    fflush(stdout);
    fflush(stderr);
}

void vf_exit(int code)
{
    pthread_mutex_lock(&s_end_m);       /* one ending: the first wins */
    flush_all();
    vf_board_shutdown();
    vf_time_save();
    __gcov_dump();
    _exit(code);
}

void vf_note(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    printf("vfleet: %s\n", b);
    fflush(stdout);
}

void vf_fatal(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    fprintf(stderr, "vfleet: FATAL (the runtime, not the firmware): %s\n", b);
    printf("vfleet: FATAL (the runtime, not the firmware): %s\n", b);
    vf_exit(VF_EXIT_FATAL);
}

static void backtrace_out(void)
{
    void *pcs[48];
    int n = backtrace(pcs, 48);
    char line[48 * 24 + 32];
    int k = snprintf(line, sizeof(line), "\nBacktrace:");
    for (int i = 0; i < n && k < (int)sizeof(line) - 24; i++)
        k += snprintf(line + k, sizeof(line) - k, " %p:0x0", pcs[i]);
    printf("%s\n", line);
    fflush(stdout);
    /* the same with symbols, for the runner's log (the host's, not Xtensa) */
    fprintf(stderr, "vfleet: host backtrace of task '%s':\n", vf_task_name_self());
    backtrace_symbols_fd(pcs, n, 2);
}

void vf_panic(const char *reason, const char *detail)
{
    static volatile int in_panic;
    if (__atomic_exchange_n(&in_panic, 1, __ATOMIC_SEQ_CST)) {
        /* a second panic while printing the first: end now */
        for (;;) pause();
    }
    fflush(stdout);
    if (!strcmp(reason, "abort")) {
        printf("\nabort() was called at PC %p on core %d\n", __builtin_return_address(0),
               vf_core_id());
        if (detail && *detail) printf("(%s)\n", detail);
    } else if (!strcmp(reason, "assert")) {
        printf("\n%s\n", detail);
    } else if (!strcmp(reason, "stack overflow")) {
        printf("\n***ERROR*** A stack overflow in task %s has been detected.\n", detail);
    } else {
        printf("\nGuru Meditation Error: Core  %d panic'ed (%s). Exception was unhandled.\n",
               vf_core_id(), reason);
        if (detail && *detail) printf("(%s)\n", detail);
    }
    printf("(virtual panel %s, task '%s')\n", vf_panel.name, vf_task_name_self());
    backtrace_out();
    printf("\nELF file SHA256: (host build)\n\nRebooting...\n");
    flush_all();
    vf_exit(VF_EXIT_PANIC);
}

void esp_restart(void)
{
    for (int i = s_nshutdown - 1; i >= 0; i--) s_shutdown[i]();
    flush_all();
    vf_exit(VF_EXIT_SW);
}

void esp_system_abort(const char *details) { vf_panic("abort", details); }

esp_err_t esp_register_shutdown_handler(shutdown_handler_t h)
{
    if (s_nshutdown >= 8) return ESP_ERR_NO_MEM;
    s_shutdown[s_nshutdown++] = h;
    return ESP_OK;
}

esp_err_t esp_unregister_shutdown_handler(shutdown_handler_t h)
{
    for (int i = 0; i < s_nshutdown; i++)
        if (s_shutdown[i] == h) {
            memmove(&s_shutdown[i], &s_shutdown[i + 1], (size_t)(s_nshutdown - i - 1) * sizeof(h));
            s_nshutdown--;
            return ESP_OK;
        }
    return ESP_ERR_INVALID_STATE;
}

esp_reset_reason_t esp_reset_reason(void) { return (esp_reset_reason_t)vf_panel.reset; }

/* the firmware's abort() and assert() (renamed at build time) */
void vf_abort(void) { vf_panic("abort", ""); }
void vf_exit_called(int code)
{
    char d[48];
    snprintf(d, sizeof(d), "exit(%d) called", code);
    vf_panic("abort", d);        /* IDF: exit() aborts */
}

void vf___assert_fail(const char *expr, const char *file, unsigned line, const char *func)
{
    const char *b = strrchr(file, '/');
    char d[320];
    snprintf(d, sizeof(d), "assert failed: %s %s:%u (%s)", func, b ? b + 1 : file, line, expr);
    vf_panic("assert", d);
}

static void on_signal(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    char d[96];
    switch (sig) {
    case SIGSEGV:
    case SIGBUS:
        snprintf(d, sizeof(d), "%s at address %p", sig == SIGSEGV ? "SIGSEGV" : "SIGBUS", si->si_addr);
        vf_panic(si->si_addr && (uintptr_t)si->si_addr < 0x1000 ? "LoadProhibited" : "StoreProhibited", d);
        break;
    case SIGFPE:
        vf_panic("IntegerDivideByZero", "SIGFPE");
        break;
    case SIGILL:
        vf_panic("IllegalInstruction", "SIGILL");
        break;
    case SIGABRT:
        vf_panic("abort", "SIGABRT (the host's abort)");
        break;
    }
}

static void signals_init(void)
{
    static uint8_t altstack[64 * 1024];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack), .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) sigaction(sigs[i], &sa, NULL);
    signal(SIGPIPE, SIG_IGN);    /* lwIP returns EPIPE; it never signals */
    void *warm[2];
    backtrace(warm, 2);          /* libgcc loaded now, not in a handler */
}

/* ------------------------------------------------------------ files */

const char *vf_path(const char *rel, char *buf, size_t n)
{
    snprintf(buf, n, "%s/%s", vf_panel.dir, rel);
    return buf;
}

static __thread char t_p[600], t_t[620];

bool vf_read_file(const char *rel, void *buf, size_t n, size_t *got)
{
    FILE *f = fopen(vf_path(rel, t_p, sizeof(t_p)), "rb");
    if (!f) return false;
    size_t k = fread(buf, 1, n, f);
    fclose(f);
    if (got) *got = k;
    return true;
}

bool vf_write_file(const char *rel, const void *buf, size_t n)
{
    char *p = t_p, *t = t_t;
    vf_path(rel, p, sizeof(t_p));
    snprintf(t, sizeof(t_t), "%s.tmp", p);
    FILE *f = fopen(t, "wb");
    if (!f) return false;
    bool ok = fwrite(buf, 1, n, f) == n;
    ok = (fflush(f) == 0) && ok;
    fsync(fileno(f));
    fclose(f);
    if (!ok || rename(t, p)) {
        unlink(t);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ the chip */

void esp_chip_info(esp_chip_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->model = CHIP_ESP32S3;
    out->features = CHIP_FEATURE_WIFI_BGN | CHIP_FEATURE_BLE;
    out->revision = 2;           /* v0.2, as the bench's boards */
    out->cores = 2;
}

esp_flash_t *esp_flash_default_chip;
esp_err_t esp_flash_get_size(esp_flash_t *chip, uint32_t *out)
{
    (void)chip;
    *out = 32u * 1024u * 1024u;
    return ESP_OK;
}
esp_err_t esp_flash_read_id(esp_flash_t *chip, uint32_t *out)
{
    (void)chip;
    *out = 0xC2853A;             /* an MXIC octal part, as the boards' */
    return ESP_OK;
}

size_t esp_psram_get_size(void) { return 16u * 1024u * 1024u; }
bool esp_psram_is_initialized(void) { return true; }

esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type)
{
    if (!mac) return ESP_ERR_INVALID_ARG;
    memcpy(mac, vf_panel.mac, 6);
    /* IDF: STA = base, AP = base + 1, BT = base + 2 */
    if (type == ESP_MAC_WIFI_SOFTAP) mac[5] += 1;
    else if (type == ESP_MAC_BT) mac[5] += 2;
    else if (type == ESP_MAC_ETH) mac[5] += 3;
    return ESP_OK;
}
esp_err_t esp_efuse_mac_get_default(uint8_t *mac) { memcpy(mac, vf_panel.mac, 6); return ESP_OK; }
esp_err_t esp_base_mac_addr_get(uint8_t *mac) { memcpy(mac, vf_panel.mac, 6); return ESP_OK; }

uint32_t esp_random(void)
{
    uint32_t v;
    while (getrandom(&v, sizeof(v), 0) != (ssize_t)sizeof(v)) {
    }
    return v;
}

void esp_fill_random(void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t k = getrandom(p, len > 256 ? 256 : len, 0);
        if (k > 0) { p += k; len -= (size_t)k; }
    }
}

void esp_rom_delay_us(uint32_t us)
{
    /* a busy wait on the device: the task holds its core */
    int64_t end = vf_mono_ns() + (int64_t)us * 1000;
    if (us >= 2000) {
        vf_sleep_until_ns(end);
        return;
    }
    while (vf_mono_ns() < end) {
    }
}

int esp_rom_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vprintf(fmt, ap);
    va_end(ap);
    return r;
}
void esp_rom_install_uart_printf(void) { }

static esp_app_desc_t s_app;
const esp_app_desc_t *esp_app_get_description(void) { return &s_app; }
int esp_app_get_elf_sha256(char *dst, size_t size)
{
    snprintf(dst, size, "%s", "0000000000000000");
    return (int)strlen(dst);
}

/* ------------------------------------------------------------ boot */

static char s_partitions[512];

static const char *k_resets[] = { "UNKNOWN", "POWERON", "EXT", "SW", "PANIC", "INT_WDT", "TASK_WDT",
                                  "WDT", "DEEPSLEEP", "BROWNOUT", "SDIO", "USB", "JTAG", "EFUSE",
                                  "PWR_GLITCH", "CPU_LOCKUP" };

static int parse_reset(const char *s)
{
    for (size_t i = 0; i < sizeof(k_resets) / sizeof(k_resets[0]); i++)
        if (!strcasecmp(s, k_resets[i])) return (int)i;
    return 1;
}

static bool parse_mac(const char *s, uint8_t *m)
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) m[i] = (uint8_t)v[i];
    return true;
}

static void usage(void)
{
    fprintf(stderr, "vpanel --dir <folder> --name <name> --mac <aa:bb:..> --tsf-epoch-ns <n> "
                    "[--reset POWERON|SW|PANIC|...] [--ppm <x>] [--rtc-us <unix us>] "
                    "[--boots <n>] [--fw-image <file>] --partitions <csv> [--quiet-boot]\n");
    exit(2);
}

static void main_task(void *arg)
{
    (void)arg;
    if (!vf_panel.quiet_boot) {
        printf("I (%u) main_task: Started on CPU0\n", (unsigned)esp_log_timestamp());
        printf("I (%u) main_task: Calling app_main()\n", (unsigned)esp_log_timestamp());
    }
    vf_heap_calibrate();         /* the pools as the board has them at app_main */
    app_main();
    printf("I (%u) main_task: Returned from app_main()\n", (unsigned)esp_log_timestamp());
    vTaskDelete(NULL);
}

int main(int argc, char **argv)
{
    vf_panel.boot_ns = vf_mono_ns();
    vf_panel.reset = 1;
    vf_panel.boots = 1;
    snprintf(vf_panel.version, sizeof(vf_panel.version), "%s", WHM_VERSION_STR);
    bool have_dir = false, have_epoch = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--quiet-boot")) { vf_panel.quiet_boot = true; continue; }
        if (!v) usage();
        if (!strcmp(a, "--dir")) { snprintf(vf_panel.dir, sizeof(vf_panel.dir), "%s", v); have_dir = true; }
        else if (!strcmp(a, "--name")) snprintf(vf_panel.name, sizeof(vf_panel.name), "%s", v);
        else if (!strcmp(a, "--index")) vf_panel.index = atoi(v);
        else if (!strcmp(a, "--mac")) { if (!parse_mac(v, vf_panel.mac)) usage(); }
        else if (!strcmp(a, "--tsf-epoch-ns")) { vf_panel.tsf_epoch_ns = strtoll(v, NULL, 10); have_epoch = true; }
        else if (!strcmp(a, "--reset")) vf_panel.reset = parse_reset(v);
        else if (!strcmp(a, "--aps")) vf_panel.aps = atoi(v);            /* (rc16) */
        else if (!strcmp(a, "--ap")) vf_panel.ap_boot = atoi(v);
        else if (!strcmp(a, "--ap-hear")) vf_panel.ap_hear = atoi(v);
        else if (!strcmp(a, "--ppm")) vf_panel.ppm = strtod(v, NULL);
        else if (!strcmp(a, "--rtc-us")) vf_panel.rtc_unix_us = strtoll(v, NULL, 10);
        else if (!strcmp(a, "--boots")) vf_panel.boots = (unsigned)atoi(v);
        else if (!strcmp(a, "--fw-image")) snprintf(vf_panel.fw_image, sizeof(vf_panel.fw_image), "%s", v);
        else if (!strcmp(a, "--partitions")) snprintf(s_partitions, sizeof(s_partitions), "%s", v);
        else usage();
        i++;
    }
    if (!have_dir || !have_epoch || !s_partitions[0]) usage();
    if (vf_panel.aps < 1 || vf_panel.aps > 2) vf_panel.aps = 1;
    if (vf_panel.ap_boot < 0 || vf_panel.ap_boot >= vf_panel.aps) vf_panel.ap_boot = 0;
    if (!vf_panel.ap_hear) vf_panel.ap_hear = (1 << vf_panel.aps) - 1;
    vf_panel.ap_hear |= 1 << vf_panel.ap_boot;
    vf_panel.ap = vf_panel.ap_boot;
    mkdir(vf_panel.dir, 0755);

    /* the fleet powers the panel off with SIGTERM: taken here, in this
       thread, by sigwait - every task thread is created with it blocked */
    sigset_t off;
    sigemptyset(&off);
    sigaddset(&off, SIGTERM);
    sigaddset(&off, SIGINT);
    sigaddset(&off, SIGUSR1);           /* the runner asks: heap holders, tasks */
    pthread_sigmask(SIG_BLOCK, &off, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    signals_init();
    vf_rtos_init();
    vf_time_init();
    vf_heap_init();
    vf_console_io_init();
    vf_part_init(s_partitions, vf_panel.fw_image);

    memset(&s_app, 0, sizeof(s_app));
    s_app.magic_word = ESP_APP_DESC_MAGIC_WORD;
    snprintf(s_app.version, sizeof(s_app.version), "%s", WHM_VERSION_STR);
    snprintf(s_app.project_name, sizeof(s_app.project_name), "%s", "whm_bringup");
    snprintf(s_app.time, sizeof(s_app.time), "%s", __TIME__);
    snprintf(s_app.date, sizeof(s_app.date), "%s", __DATE__);
    snprintf(s_app.idf_ver, sizeof(s_app.idf_ver), "%s", "v5.5.2");

    printf("vfleet: virtual panel %s (host build of %s, boot %u) - reset %s\n",
           vf_panel.name[0] ? vf_panel.name : "?", WHM_VERSION_STR, vf_panel.boots,
           vf_panel.reset >= 0 && vf_panel.reset < 16 ? k_resets[vf_panel.reset] : "?");
    fflush(stdout);
    esp_timer_init();
    TaskHandle_t h;
    xTaskCreatePinnedToCore(main_task, "main", CONFIG_ESP_MAIN_TASK_STACK_SIZE, NULL, 1, &h, 0);
    for (;;) {
        int sig = 0;
        if (sigwait(&off, &sig)) continue;
        if (sig == SIGTERM || sig == SIGINT) vf_exit(VF_EXIT_OFF);
        if (sig == SIGUSR1) {
            vf_heap_dump(stderr);
            vf_nvs_dump(stderr);
            fprintf(stderr, "vfleet: tasks:\n");
            vf_rtos_dump(stderr);
        }
    }
}

const char *esp_get_idf_version(void) { return "v5.5.2"; }

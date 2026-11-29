/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: esp_log and esp_err (IDF 5.5's formats and names) */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "vf_rtos.h"
#include "vf_net.h"
#include "vf_part.h"
#include "esp_http_server.h"
#include "vf.h"

/* ------------------------------------------------------------ levels */

#define MAX_TAGS 64
static struct { char tag[24]; esp_log_level_t lvl; } s_tags[MAX_TAGS];
static int s_ntags;
static esp_log_level_t s_default = (esp_log_level_t)CONFIG_LOG_DEFAULT_LEVEL;
static pthread_mutex_t s_lm = PTHREAD_MUTEX_INITIALIZER;
/* IDF's default is newlib's vprintf: the calling task's stdout (each task
   its own - inc/stdio.h), so the display task's logs take its deferred
   console as its printf does */
static int task_vprintf(const char *fmt, va_list ap) { return vfprintf(*vf_task_stdout(), fmt, ap); }
static vprintf_like_t s_vprintf = task_vprintf;

void esp_log_level_set(const char *tag, esp_log_level_t level)
{
    pthread_mutex_lock(&s_lm);
    if (!strcmp(tag, "*")) {
        s_default = level;
        s_ntags = 0;           /* IDF: "*" resets every tag's own level */
    } else {
        int i;
        for (i = 0; i < s_ntags; i++)
            if (!strcmp(s_tags[i].tag, tag)) break;
        if (i == s_ntags && s_ntags < MAX_TAGS) {
            snprintf(s_tags[i].tag, sizeof(s_tags[i].tag), "%s", tag);
            s_ntags++;
        }
        if (i < MAX_TAGS) s_tags[i].lvl = level;
    }
    pthread_mutex_unlock(&s_lm);
}

esp_log_level_t esp_log_level_get(const char *tag)
{
    esp_log_level_t r;
    pthread_mutex_lock(&s_lm);
    r = s_default;
    for (int i = 0; i < s_ntags; i++)
        if (!strcmp(s_tags[i].tag, tag)) { r = s_tags[i].lvl; break; }
    pthread_mutex_unlock(&s_lm);
    return r;
}

vprintf_like_t esp_log_set_vprintf(vprintf_like_t func)
{
    pthread_mutex_lock(&s_lm);
    vprintf_like_t old = s_vprintf;
    s_vprintf = func ? func : task_vprintf;
    pthread_mutex_unlock(&s_lm);
    return old;
}

uint32_t esp_log_timestamp(void) { return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS); }
uint32_t esp_log_early_timestamp(void) { return (uint32_t)(vf_uptime_us() / 1000); }

char *esp_log_system_timestamp(void)
{
    static __thread char b[24];
    int64_t ms = vf_uptime_us() / 1000;
    snprintf(b, sizeof(b), "%02d:%02d:%02d.%03d", (int)(ms / 3600000 % 24), (int)(ms / 60000 % 60),
             (int)(ms / 1000 % 60), (int)(ms % 1000));
    return b;
}

void esp_log_writev(esp_log_level_t level, const char *tag, const char *format, va_list args)
{
    if (level > esp_log_level_get(tag)) return;
    vprintf_like_t f;
    pthread_mutex_lock(&s_lm);
    f = s_vprintf;
    pthread_mutex_unlock(&s_lm);
    f(format, args);
}

void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    esp_log_writev(level, tag, format, ap);
    va_end(ap);
}

static void hexdump_line(const char *tag, esp_log_level_t level, const char *line)
{
    esp_log_write(level, tag, "%c (%u) %s: %s\n", "NEWIDV"[level], (unsigned)esp_log_timestamp(), tag,
                  line);
}

void esp_log_buffer_hex_internal(const char *tag, const void *buffer, uint16_t len,
                                 esp_log_level_t level)
{
    const uint8_t *b = buffer;
    char line[16 * 3 + 1];
    for (uint16_t i = 0; i < len; i += 16) {
        int n = 0;
        for (uint16_t j = i; j < len && j < i + 16; j++) n += snprintf(line + n, sizeof(line) - n, "%02x ", b[j]);
        hexdump_line(tag, level, line);
    }
}

void esp_log_buffer_char_internal(const char *tag, const void *buffer, uint16_t len,
                                  esp_log_level_t level)
{
    const char *b = buffer;
    char line[17];
    for (uint16_t i = 0; i < len; i += 16) {
        int n = 0;
        for (uint16_t j = i; j < len && j < i + 16; j++) line[n++] = b[j];
        line[n] = 0;
        hexdump_line(tag, level, line);
    }
}

void esp_log_buffer_hexdump_internal(const char *tag, const void *buffer, uint16_t len,
                                     esp_log_level_t level)
{
    esp_log_buffer_hex_internal(tag, buffer, len, level);
}

/* ------------------------------------------------------------ esp_err */

#define E(x) { x, #x }
static const struct { esp_err_t c; const char *n; } k_errs[] = {
    E(ESP_FAIL), E(ESP_OK), E(ESP_ERR_NO_MEM), E(ESP_ERR_INVALID_ARG), E(ESP_ERR_INVALID_STATE),
    E(ESP_ERR_INVALID_SIZE), E(ESP_ERR_NOT_FOUND), E(ESP_ERR_NOT_SUPPORTED), E(ESP_ERR_TIMEOUT),
    E(ESP_ERR_INVALID_RESPONSE), E(ESP_ERR_INVALID_CRC), E(ESP_ERR_INVALID_VERSION),
    E(ESP_ERR_INVALID_MAC), E(ESP_ERR_NOT_FINISHED), E(ESP_ERR_NOT_ALLOWED),
    E(ESP_ERR_NVS_NOT_INITIALIZED), E(ESP_ERR_NVS_NOT_FOUND), E(ESP_ERR_NVS_TYPE_MISMATCH),
    E(ESP_ERR_NVS_READ_ONLY), E(ESP_ERR_NVS_NOT_ENOUGH_SPACE), E(ESP_ERR_NVS_INVALID_NAME),
    E(ESP_ERR_NVS_INVALID_HANDLE), E(ESP_ERR_NVS_REMOVE_FAILED), E(ESP_ERR_NVS_KEY_TOO_LONG),
    E(ESP_ERR_NVS_PAGE_FULL), E(ESP_ERR_NVS_INVALID_STATE), E(ESP_ERR_NVS_INVALID_LENGTH),
    E(ESP_ERR_NVS_NO_FREE_PAGES), E(ESP_ERR_NVS_VALUE_TOO_LONG), E(ESP_ERR_NVS_PART_NOT_FOUND),
    E(ESP_ERR_NVS_NEW_VERSION_FOUND), E(ESP_ERR_OTA_PARTITION_CONFLICT),
    E(ESP_ERR_OTA_SELECT_INFO_INVALID), E(ESP_ERR_OTA_VALIDATE_FAILED), E(ESP_ERR_OTA_SMALL_SEC_VER),
    E(ESP_ERR_OTA_ROLLBACK_FAILED), E(ESP_ERR_OTA_ROLLBACK_INVALID_STATE),
    E(ESP_ERR_IMAGE_FLASH_FAIL), E(ESP_ERR_IMAGE_INVALID),
    E(ESP_ERR_WIFI_NOT_INIT), E(ESP_ERR_WIFI_NOT_STARTED), E(ESP_ERR_WIFI_NOT_STOPPED),
    E(ESP_ERR_WIFI_IF), E(ESP_ERR_WIFI_MODE), E(ESP_ERR_WIFI_STATE), E(ESP_ERR_WIFI_CONN),
    E(ESP_ERR_WIFI_NVS), E(ESP_ERR_WIFI_MAC), E(ESP_ERR_WIFI_SSID), E(ESP_ERR_WIFI_PASSWORD),
    E(ESP_ERR_WIFI_TIMEOUT), E(ESP_ERR_WIFI_WAKE_FAIL), E(ESP_ERR_WIFI_WOULD_BLOCK),
    E(ESP_ERR_WIFI_NOT_CONNECT), E(ESP_ERR_WIFI_POST), E(ESP_ERR_WIFI_INIT_STATE),
    E(ESP_ERR_WIFI_STOP_STATE), E(ESP_ERR_WIFI_NOT_ASSOC), E(ESP_ERR_WIFI_TX_DISALLOW),
    E(ESP_ERR_ESP_NETIF_INVALID_PARAMS), E(ESP_ERR_ESP_NETIF_IF_NOT_READY),
    E(ESP_ERR_HTTP_MAX_REDIRECT), E(ESP_ERR_HTTP_CONNECT), E(ESP_ERR_HTTP_WRITE_DATA),
    E(ESP_ERR_HTTP_FETCH_HEADER), E(ESP_ERR_HTTP_INVALID_TRANSPORT), E(ESP_ERR_HTTP_CONNECTING),
    E(ESP_ERR_HTTP_EAGAIN), E(ESP_ERR_HTTP_CONNECTION_CLOSED),
    E(ESP_ERR_HTTPD_HANDLERS_FULL), E(ESP_ERR_HTTPD_HANDLER_EXISTS), E(ESP_ERR_HTTPD_INVALID_REQ),
    E(ESP_ERR_HTTPD_RESULT_TRUNC), E(ESP_ERR_HTTPD_RESP_HDR), E(ESP_ERR_HTTPD_RESP_SEND),
    E(ESP_ERR_HTTPD_ALLOC_MEM), E(ESP_ERR_HTTPD_TASK),
};
#undef E

const char *esp_err_to_name(esp_err_t code)
{
    for (size_t i = 0; i < sizeof(k_errs) / sizeof(k_errs[0]); i++)
        if (k_errs[i].c == code) return k_errs[i].n;
    return "UNKNOWN ERROR";
}

const char *esp_err_to_name_r(esp_err_t code, char *buf, size_t buflen)
{
    const char *n = esp_err_to_name(code);
    if (strcmp(n, "UNKNOWN ERROR")) snprintf(buf, buflen, "%s", n);
    else snprintf(buf, buflen, "Unknown error %d", code);
    return buf;
}

void _esp_error_check_failed_without_abort(esp_err_t rc, const char *file, int line,
                                           const char *function, const char *expression)
{
    printf("ESP_ERROR_CHECK_WITHOUT_ABORT failed: esp_err_t 0x%x", rc);
    printf(" (%s)", esp_err_to_name(rc));
    printf(" at %p\n", __builtin_return_address(0));
    printf("file: \"%s\" line %d\nfunc: %s\nexpression: %s\n", file, line, function, expression);
    fflush(stdout);
}

void _esp_error_check_failed(esp_err_t rc, const char *file, int line, const char *function,
                             const char *expression)
{
    printf("ESP_ERROR_CHECK failed: esp_err_t 0x%x", rc);
    printf(" (%s)", esp_err_to_name(rc));
    printf(" at %p\n", __builtin_return_address(0));
    printf("file: \"%s\" line %d\nfunc: %s\nexpression: %s\n", file, line, function, expression);
    fflush(stdout);
    vf_panic("abort", "ESP_ERROR_CHECK");
}

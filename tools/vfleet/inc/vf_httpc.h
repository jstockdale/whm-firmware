/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale
 */
/* THE VIRTUAL FLEET: esp_http_client.h - the fields the firmware sets, a
 * plain HTTP/1.1 implementation on the host's sockets (rt/vf_httpc.c). No
 * TLS: the firmware fetches only http:// from its own fleet. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_ERR_HTTP_BASE 0x7000
#define ESP_ERR_HTTP_MAX_REDIRECT (ESP_ERR_HTTP_BASE + 1)
#define ESP_ERR_HTTP_CONNECT (ESP_ERR_HTTP_BASE + 2)
#define ESP_ERR_HTTP_WRITE_DATA (ESP_ERR_HTTP_BASE + 3)
#define ESP_ERR_HTTP_FETCH_HEADER (ESP_ERR_HTTP_BASE + 4)
#define ESP_ERR_HTTP_INVALID_TRANSPORT (ESP_ERR_HTTP_BASE + 5)
#define ESP_ERR_HTTP_CONNECTING (ESP_ERR_HTTP_BASE + 6)
#define ESP_ERR_HTTP_EAGAIN (ESP_ERR_HTTP_BASE + 7)
#define ESP_ERR_HTTP_CONNECTION_CLOSED (ESP_ERR_HTTP_BASE + 8)

typedef struct vf_httpc *esp_http_client_handle_t;
typedef enum {
    HTTP_EVENT_ERROR = 0, HTTP_EVENT_ON_CONNECTED, HTTP_EVENT_HEADERS_SENT,
    HTTP_EVENT_HEADER_SENT = HTTP_EVENT_HEADERS_SENT, HTTP_EVENT_ON_HEADER, HTTP_EVENT_ON_DATA,
    HTTP_EVENT_ON_FINISH, HTTP_EVENT_DISCONNECTED, HTTP_EVENT_REDIRECT,
} esp_http_client_event_id_t;
typedef struct esp_http_client_event {
    esp_http_client_event_id_t event_id;
    esp_http_client_handle_t client;
    void *data;
    int data_len;
    void *user_data;
    char *header_key;
    char *header_value;
} esp_http_client_event_t;
typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t *evt);
typedef enum { HTTP_METHOD_GET = 0, HTTP_METHOD_POST, HTTP_METHOD_PUT, HTTP_METHOD_PATCH,
               HTTP_METHOD_DELETE, HTTP_METHOD_HEAD } esp_http_client_method_t;
typedef struct {
    const char *url;
    const char *host;
    int port;
    const char *path;
    const char *query;
    const char *user_agent;
    esp_http_client_method_t method;
    int timeout_ms;
    bool disable_auto_redirect;
    int max_redirection_count;
    http_event_handle_cb event_handler;
    int buffer_size;
    int buffer_size_tx;
    void *user_data;
    bool keep_alive_enable;
} esp_http_client_config_t;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg);
esp_err_t esp_http_client_perform(esp_http_client_handle_t h);
esp_err_t esp_http_client_set_url(esp_http_client_handle_t h, const char *url);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t h, const char *key, const char *value);
esp_err_t esp_http_client_get_header(esp_http_client_handle_t h, const char *key, char **value);
esp_err_t esp_http_client_delete_header(esp_http_client_handle_t h, const char *key);
esp_err_t esp_http_client_set_method(esp_http_client_handle_t h, esp_http_client_method_t m);
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t h, int timeout_ms);
esp_err_t esp_http_client_open(esp_http_client_handle_t h, int write_len);
int esp_http_client_write(esp_http_client_handle_t h, const char *buf, int len);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t h);
int esp_http_client_read(esp_http_client_handle_t h, char *buf, int len);
int esp_http_client_get_status_code(esp_http_client_handle_t h);
int64_t esp_http_client_get_content_length(esp_http_client_handle_t h);
bool esp_http_client_is_chunked_response(esp_http_client_handle_t h);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t h);
esp_err_t esp_http_client_close(esp_http_client_handle_t h);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h);

#ifdef __cplusplus
}
#endif

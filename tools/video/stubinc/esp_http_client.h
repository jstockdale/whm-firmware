#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct hv_hc *esp_http_client_handle_t;
typedef struct { const char *url; int timeout_ms; int buffer_size; } esp_http_client_config_t;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t h, const char *k, const char *v);
esp_err_t esp_http_client_open(esp_http_client_handle_t h, int wlen);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t h);
int esp_http_client_get_status_code(esp_http_client_handle_t h);
int esp_http_client_read(esp_http_client_handle_t h, char *buf, int n);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h);

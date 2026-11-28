/* tools/ota: the esp_http_client surface main/ota.c uses (IDF 5.5.2 names
   and semantics: get_header reads the REQUEST's headers; the response's
   arrive through the event handler as HTTP_EVENT_ON_HEADER) */
#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct esp_http_client *esp_http_client_handle_t;
typedef enum { HTTP_EVENT_ERROR = 0, HTTP_EVENT_ON_CONNECTED, HTTP_EVENT_HEADERS_SENT,
               HTTP_EVENT_ON_HEADER, HTTP_EVENT_ON_DATA, HTTP_EVENT_ON_FINISH,
               HTTP_EVENT_DISCONNECTED } esp_http_client_event_id_t;
typedef struct {
    esp_http_client_event_id_t event_id;
    esp_http_client_handle_t client;
    void *data; int data_len;
    void *user_data;
    char *header_key, *header_value;
} esp_http_client_event_t;
typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t *e);
typedef struct {
    const char *url;
    int timeout_ms;
    http_event_handle_cb event_handler;
    void *user_data;
    int buffer_size;
} esp_http_client_config_t;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t h, const char *k, const char *v);
esp_err_t esp_http_client_get_header(esp_http_client_handle_t h, const char *k, char **v);
esp_err_t esp_http_client_open(esp_http_client_handle_t h, int write_len);
int64_t   esp_http_client_fetch_headers(esp_http_client_handle_t h);
int       esp_http_client_get_status_code(esp_http_client_handle_t h);
int       esp_http_client_read(esp_http_client_handle_t h, char *b, int n);
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t h, int ms);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h);

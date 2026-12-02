/* video harness: the esp_http_server surface main/http_svc.c uses. A
 * request's aux points at the simulator's request record (sim.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
typedef void *httpd_handle_t;
typedef enum { HTTP_DELETE = 0, HTTP_GET = 1, HTTP_HEAD = 2, HTTP_POST = 3,
               HTTP_PUT = 4,
               HTTP_ANY = 0x7fffffff   /* (0.76.0-rc12) a handler for every method */
             } httpd_method_t;
typedef struct httpd_req {
    httpd_handle_t handle;
    int method;
    char uri[521];
    size_t content_len;
    void *aux;
    void *user_ctx;
    void *sess_ctx;
} httpd_req_t;
typedef struct httpd_uri {
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *r);
    void *user_ctx;
} httpd_uri_t;
typedef bool (*httpd_uri_match_func_t)(const char *tpl, const char *uri, size_t len);
typedef struct {
    uint16_t server_port, max_uri_handlers;
    size_t stack_size;
    httpd_uri_match_func_t uri_match_fn;
} httpd_config_t;
#define HTTPD_DEFAULT_CONFIG() { 80, 8, 4096, NULL }
typedef enum { HTTPD_500_INTERNAL_SERVER_ERROR = 0, HTTPD_400_BAD_REQUEST,
               HTTPD_404_NOT_FOUND, HTTPD_408_REQ_TIMEOUT } httpd_err_code_t;
#define HTTPD_RESP_USE_STRLEN -1
#define HTTPD_SOCK_ERR_FAIL -1
#define HTTPD_SOCK_ERR_INVALID -2
#define HTTPD_SOCK_ERR_TIMEOUT -3
bool httpd_uri_match_wildcard(const char *tpl, const char *uri, size_t len);
esp_err_t httpd_start(httpd_handle_t *h, const httpd_config_t *c);
esp_err_t httpd_register_uri_handler(httpd_handle_t h, const httpd_uri_t *u);
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t);
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *s);
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *f, const char *v);
esp_err_t httpd_resp_send(httpd_req_t *r, const char *b, ssize_t n);
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *s);
esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *b, ssize_t n);
esp_err_t httpd_resp_send_err(httpd_req_t *r, httpd_err_code_t e, const char *m);
esp_err_t httpd_resp_send_500(httpd_req_t *r);
int httpd_req_recv(httpd_req_t *r, char *buf, size_t n);
esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t n);
esp_err_t httpd_query_key_value(const char *q, const char *k, char *v, size_t n);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *f, char *v, size_t n);
int httpd_req_to_sockfd(httpd_req_t *r);
/* rc6: the async request /fw hands to its stream task */
esp_err_t httpd_req_async_handler_begin(httpd_req_t *r, httpd_req_t **out);
esp_err_t httpd_req_async_handler_complete(httpd_req_t *r);

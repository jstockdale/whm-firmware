/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale
 */
/* THE VIRTUAL FLEET: esp_http_client as IDF 5.5's behaves (esp_http_client.c
 * read for its semantics, not its code): the request is "<METHOD> <path>
 * HTTP/1.1", then User-Agent ("ESP32 HTTP Client/1.0") and Host (with the
 * port when it is not 80) and the headers set, in that order; a GET sends
 * Content-Length only when write_len > 0. fetch_headers answers ESP_FAIL
 * on a failed read, -ESP_ERR_HTTP_EAGAIN on a timeout, 0 when the length
 * is not positive (and the body is then read as chunked - IDF's own
 * behaviour), else the length. read fills the whole buffer unless the body
 * ends first: on a timeout it answers what it has, or -ESP_ERR_HTTP_EAGAIN;
 * at the end of the body 0. get_header reads the REQUEST's headers.
 * Events: ON_CONNECTED, HEADERS_SENT, ON_HEADER (each response header),
 * ON_DATA, ON_FINISH, DISCONNECTED. */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "vf.h"
#include "vf_httpc.h"
#include "vf_sys.h"

#define MAX_HDRS 24

struct vf_httpc {
    char host[160];
    int port;
    char path[512];
    esp_http_client_method_t method;
    int timeout_ms;
    http_event_handle_cb handler;
    void *user;
    char *hk[MAX_HDRS], *hv[MAX_HDRS];
    int nh;
    int fd;
    /* the response */
    int status;
    int64_t clen;               /* -1: not given */
    bool chunked_hdr;           /* Transfer-Encoding: chunked */
    bool as_chunked;            /* read as chunked: the header, or IDF's clen <= 0 rule */
    int64_t got;                /* body bytes delivered */
    bool done;                  /* the body is complete */
    char raw[8192];             /* bytes read past what was parsed */
    int raw_len, raw_off;
    int64_t chunk_left;         /* bytes left in the current chunk; -1: a size line next */
    bool eof;
};

static const char *TAG = "HTTP_CLIENT";

static void ev(esp_http_client_handle_t c, esp_http_client_event_id_t id, void *data, int len, char *k, char *v)
{
    if (!c->handler) return;
    esp_http_client_event_t e = { .event_id = id, .client = c, .data = data, .data_len = len,
                                  .user_data = c->user, .header_key = k, .header_value = v };
    c->handler(&e);
}

static esp_err_t set_hdr(esp_http_client_handle_t c, const char *k, const char *v)
{
    for (int i = 0; i < c->nh; i++)
        if (!strcasecmp(c->hk[i], k)) {
            free(c->hv[i]);
            c->hv[i] = strdup(v);
            return c->hv[i] ? ESP_OK : ESP_ERR_NO_MEM;
        }
    if (c->nh == MAX_HDRS) return ESP_ERR_NO_MEM;
    c->hk[c->nh] = strdup(k);
    c->hv[c->nh] = strdup(v);
    c->nh++;
    return ESP_OK;
}

static void del_hdr(esp_http_client_handle_t c, const char *k)
{
    for (int i = 0; i < c->nh; i++)
        if (!strcasecmp(c->hk[i], k)) {
            free(c->hk[i]);
            free(c->hv[i]);
            memmove(&c->hk[i], &c->hk[i + 1], (size_t)(c->nh - i - 1) * sizeof(char *));
            memmove(&c->hv[i], &c->hv[i + 1], (size_t)(c->nh - i - 1) * sizeof(char *));
            c->nh--;
            return;
        }
}

esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *url)
{
    if (!c || !url) return ESP_ERR_INVALID_ARG;
    const char *p = url;
    if (!strncasecmp(p, "http://", 7)) p += 7;
    else if (!strncasecmp(p, "https://", 8)) {
        ESP_LOGE(TAG, "https: not in the virtual fleet");
        return ESP_ERR_NOT_SUPPORTED;
    }
    const char *slash = strchr(p, '/');
    size_t hl = slash ? (size_t)(slash - p) : strlen(p);
    char hp[160];
    snprintf(hp, sizeof(hp), "%.*s", (int)hl, p);
    char *colon = strrchr(hp, ':');
    c->port = 80;
    if (colon) {
        c->port = atoi(colon + 1);
        *colon = 0;
    }
    snprintf(c->host, sizeof(c->host), "%s", hp);
    snprintf(c->path, sizeof(c->path), "%s", slash ? slash : "/");
    return ESP_OK;
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    if (!cfg || !cfg->url) return NULL;
    struct vf_httpc *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->fd = -1;
    c->method = cfg->method;
    c->timeout_ms = cfg->timeout_ms ? cfg->timeout_ms : 5000;
    c->handler = cfg->event_handler;
    c->user = cfg->user_data;
    if (esp_http_client_set_url(c, cfg->url) != ESP_OK || !c->host[0]) {
        free(c);
        return NULL;
    }
    char host[192];
    if (c->port == 80) snprintf(host, sizeof(host), "%s", c->host);
    else snprintf(host, sizeof(host), "%s:%d", c->host, c->port);
    set_hdr(c, "User-Agent", cfg->user_agent ? cfg->user_agent : "ESP32 HTTP Client/1.0");
    set_hdr(c, "Host", host);
    vf_heap_reserve("http client", 4096 + 1024, 0);     /* IDF's rx/tx buffers */
    return c;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v)
{
    if (!c || !k || !v) return ESP_ERR_INVALID_ARG;
    return set_hdr(c, k, v);
}

esp_err_t esp_http_client_get_header(esp_http_client_handle_t c, const char *k, char **v)
{
    *v = NULL;
    for (int i = 0; i < c->nh; i++)
        if (!strcasecmp(c->hk[i], k)) { *v = c->hv[i]; break; }
    return ESP_OK;
}

esp_err_t esp_http_client_delete_header(esp_http_client_handle_t c, const char *k)
{
    del_hdr(c, k);
    return ESP_OK;
}

esp_err_t esp_http_client_set_method(esp_http_client_handle_t c, esp_http_client_method_t m)
{
    c->method = m;
    return ESP_OK;
}

esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t c, int ms)
{
    c->timeout_ms = ms;
    return ESP_OK;
}

static int connect_to(const char *host, int port, int ms)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
    char ps[8];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) || !res) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r && errno != EINPROGRESS) { close(fd); return -1; }
    if (r) {
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        if (poll(&p, 1, ms) != 1) { close(fd); return -1; }
        int err = 0;
        socklen_t el = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
        if (err) { close(fd); errno = err; return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    return fd;
}

static bool send_all(int fd, const char *b, size_t n)
{
    while (n) {
        ssize_t k = send(fd, b, n, MSG_NOSIGNAL);
        if (k <= 0) {
            if (k < 0 && errno == EINTR) continue;
            return false;
        }
        b += k;
        n -= (size_t)k;
    }
    return true;
}

static const char *k_methods[] = { "GET", "POST", "PUT", "PATCH", "DELETE", "HEAD" };

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    if (!c) return ESP_ERR_INVALID_ARG;
    if (c->fd >= 0) esp_http_client_close(c);
    c->status = 0;
    c->clen = -1;
    c->chunked_hdr = c->as_chunked = c->done = c->eof = false;
    c->got = 0;
    c->raw_len = c->raw_off = 0;
    c->chunk_left = -1;
    c->fd = connect_to(c->host, c->port, c->timeout_ms);
    if (c->fd < 0) {
        ESP_LOGE(TAG, "Connection failed, sock < 0");
        return ESP_ERR_HTTP_CONNECT;
    }
    ev(c, HTTP_EVENT_ON_CONNECTED, NULL, 0, NULL, NULL);
    bool need_len = c->method != HTTP_METHOD_GET && c->method != HTTP_METHOD_HEAD &&
                    c->method != HTTP_METHOD_DELETE;
    if (write_len >= 0) {
        if (write_len || need_len) {
            char n[16];
            snprintf(n, sizeof(n), "%d", write_len);
            set_hdr(c, "Content-Length", n);
        } else {
            del_hdr(c, "Content-Length");
        }
    } else {
        set_hdr(c, "Transfer-Encoding", "chunked");
    }
    char *req = NULL;
    size_t rl = 0;
    FILE *m = open_memstream(&req, &rl);
    fprintf(m, "%s %s HTTP/1.1\r\n", k_methods[c->method <= HTTP_METHOD_HEAD ? c->method : 0], c->path);
    for (int i = 0; i < c->nh; i++) fprintf(m, "%s: %s\r\n", c->hk[i], c->hv[i]);
    fputs("\r\n", m);
    fclose(m);
    bool ok = send_all(c->fd, req, rl);
    free(req);
    if (!ok) {
        esp_http_client_close(c);
        return ESP_ERR_HTTP_WRITE_DATA;
    }
    ev(c, HTTP_EVENT_HEADERS_SENT, NULL, 0, NULL, NULL);
    return ESP_OK;
}

int esp_http_client_write(esp_http_client_handle_t c, const char *buf, int len)
{
    if (!c || c->fd < 0) return -1;
    return send_all(c->fd, buf, (size_t)len) ? len : -1;
}

/* one read from the socket into raw (after what is there): >0 bytes, 0 FIN,
   -1 an error, -2 a timeout */
static int fill(esp_http_client_handle_t c)
{
    if (c->raw_off && c->raw_off == c->raw_len) c->raw_off = c->raw_len = 0;
    if (c->raw_off) {
        memmove(c->raw, c->raw + c->raw_off, (size_t)(c->raw_len - c->raw_off));
        c->raw_len -= c->raw_off;
        c->raw_off = 0;
    }
    if (c->raw_len >= (int)sizeof(c->raw)) return -1;
    struct pollfd p = { .fd = c->fd, .events = POLLIN };
    int r = poll(&p, 1, c->timeout_ms);
    if (r == 0) return -2;
    if (r < 0) return -1;
    ssize_t k = recv(c->fd, c->raw + c->raw_len, sizeof(c->raw) - (size_t)c->raw_len, 0);
    if (k < 0) return -1;
    if (k == 0) {
        c->eof = true;
        return 0;
    }
    c->raw_len += (int)k;
    return (int)k;
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    if (!c || c->fd < 0) return ESP_FAIL;
    char *end;
    for (;;) {
        c->raw[c->raw_len < (int)sizeof(c->raw) ? c->raw_len : (int)sizeof(c->raw) - 1] = 0;
        end = memmem(c->raw, (size_t)c->raw_len, "\r\n\r\n", 4);
        if (end) break;
        int r = fill(c);
        if (r == -2) {
            ESP_LOGW(TAG, "Connection timed out before data was ready!");
            return -ESP_ERR_HTTP_EAGAIN;
        }
        if (r <= 0) return ESP_FAIL;
    }
    size_t hlen = (size_t)(end - c->raw) + 4;
    char *h = strndup(c->raw, hlen);
    c->raw_off = (int)hlen;
    char *save = NULL;
    char *line = strtok_r(h, "\r\n", &save);
    int maj = 0, min = 0;
    if (!line || sscanf(line, "HTTP/%d.%d %d", &maj, &min, &c->status) != 3) {
        free(h);
        return ESP_FAIL;
    }
    while ((line = strtok_r(NULL, "\r\n", &save))) {
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = 0;
        char *v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcasecmp(line, "Content-Length")) c->clen = strtoll(v, NULL, 10);
        else if (!strcasecmp(line, "Transfer-Encoding") && strcasestr(v, "chunked")) c->chunked_hdr = true;
        ev(c, HTTP_EVENT_ON_HEADER, NULL, 0, line, v);
    }
    free(h);
    if (c->chunked_hdr || c->clen <= 0) {
        c->as_chunked = true;
        if (!c->chunked_hdr && c->clen == 0) c->done = true;  /* an empty body: complete */
        return 0;
    }
    return c->clen;
}

/* the next body bytes into out (up to n): >0, 0 the end, -1 an error, -2 a timeout */
static int body(esp_http_client_handle_t c, char *out, int n)
{
    if (c->done) return 0;
    for (;;) {
        int have = c->raw_len - c->raw_off;
        if (c->chunked_hdr) {
            if (c->chunk_left == -2) {             /* the CRLF after a chunk's data */
                if (have >= 2) {
                    c->raw_off += 2;
                    c->chunk_left = -1;
                    continue;
                }
            } else if (c->chunk_left == -1) {      /* a size line */
                char *s = c->raw + c->raw_off;
                char *nl = have > 0 ? memmem(s, (size_t)have, "\r\n", 2) : NULL;
                if (nl) {
                    long long sz = strtoll(s, NULL, 16);
                    c->raw_off += (int)(nl - s) + 2;
                    if (sz == 0) {
                        c->done = true;
                        return 0;
                    }
                    c->chunk_left = sz;
                    continue;
                }
            } else if (have > 0) {
                int k = (int)(have < n ? have : n);
                if (k > c->chunk_left) k = (int)c->chunk_left;
                memcpy(out, c->raw + c->raw_off, (size_t)k);
                c->raw_off += k;
                c->chunk_left -= k;
                if (c->chunk_left == 0) c->chunk_left = -2;
                return k;
            }
        } else if (have > 0) {
            int k = have < n ? have : n;
            if (c->clen > 0 && c->got + k > c->clen) k = (int)(c->clen - c->got);
            memcpy(out, c->raw + c->raw_off, (size_t)k);
            c->raw_off += k;
            return k;
        } else if (c->clen > 0 && c->got >= c->clen) {
            c->done = true;
            return 0;
        }
        if (c->eof) {
            if (!c->chunked_hdr && c->clen <= 0) c->done = true;  /* a close-ended body */
            return c->done ? 0 : -1;
        }
        int r = fill(c);
        if (r == -2) return -2;
        if (r < 0) return -1;
    }
}

int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    if (!c || c->fd < 0) return ESP_FAIL;
    int idx = 0;
    while (idx < len) {
        bool remain = c->as_chunked ? !c->done : c->got < c->clen;
        if (!remain) break;
        int k = body(c, buf + idx, len - idx);
        if (k == -2) {
            return idx ? idx : -ESP_ERR_HTTP_EAGAIN;
        }
        if (k < 0) {
            if (idx == 0 && !esp_http_client_is_complete_data_received(c)) {
                ev(c, HTTP_EVENT_ERROR, NULL, 0, NULL, NULL);
                return ESP_FAIL;
            }
            return idx;
        }
        if (k == 0) {
            c->done = true;
            break;
        }
        ev(c, HTTP_EVENT_ON_DATA, buf + idx, k, NULL, NULL);
        c->got += k;
        idx += k;
    }
    if (!c->as_chunked && c->got >= c->clen) c->done = true;
    if (c->done) ev(c, HTTP_EVENT_ON_FINISH, NULL, 0, NULL, NULL);
    return idx;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c) { return c ? c->status : -1; }
int64_t esp_http_client_get_content_length(esp_http_client_handle_t c) { return c ? c->clen : -1; }
bool esp_http_client_is_chunked_response(esp_http_client_handle_t c) { return c && c->as_chunked; }
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c)
{
    if (!c) return false;
    return c->as_chunked ? c->done : c->got >= c->clen;
}

esp_err_t esp_http_client_close(esp_http_client_handle_t c)
{
    if (!c) return ESP_ERR_INVALID_ARG;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
        ev(c, HTTP_EVENT_DISCONNECTED, NULL, 0, NULL, NULL);
    }
    return ESP_OK;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c)
{
    if (!c) return ESP_FAIL;
    esp_http_client_close(c);
    for (int i = 0; i < c->nh; i++) {
        free(c->hk[i]);
        free(c->hv[i]);
    }
    vf_heap_reserve("http client", -(4096 + 1024), 0);
    free(c);
    return ESP_OK;
}

esp_err_t esp_http_client_perform(esp_http_client_handle_t c)
{
    esp_err_t e = esp_http_client_open(c, 0);
    if (e) return e;
    int64_t n = esp_http_client_fetch_headers(c);
    if (n < 0) return ESP_FAIL;
    char b[1024];
    while (esp_http_client_read(c, b, sizeof(b)) > 0) {
    }
    return ESP_OK;
}

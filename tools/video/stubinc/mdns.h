#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
typedef struct { const char *key; char *value; } mdns_txt_item_t;
typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct { struct { esp_ip4_addr_t ip4; } u_addr; } esp_ip_addr_t;
typedef struct mdns_ip_addr_s { esp_ip_addr_t addr; struct mdns_ip_addr_s *next; } mdns_ip_addr_t;
typedef struct mdns_result_s {
    struct mdns_result_s *next;
    char *instance_name, *hostname;
    uint16_t port;
    mdns_txt_item_t *txt;
    size_t txt_count;
    mdns_ip_addr_t *addr;
} mdns_result_t;
#define IPSTR "%d.%d.%d.%d"
#define IP2STR(a) (int)((a)->addr & 255), (int)(((a)->addr >> 8) & 255), \
                  (int)(((a)->addr >> 16) & 255), (int)(((a)->addr >> 24) & 255)
esp_err_t mdns_init(void);
esp_err_t mdns_hostname_set(const char *h);
esp_err_t mdns_instance_name_set(const char *n);
esp_err_t mdns_service_add(const char *inst, const char *svc, const char *proto,
                           uint16_t port, mdns_txt_item_t *txt, size_t n);
esp_err_t mdns_service_txt_item_set(const char *svc, const char *proto,
                                    const char *key, const char *val);
esp_err_t mdns_query_ptr(const char *svc, const char *proto, uint32_t tmo,
                         size_t max, mdns_result_t **res);
void mdns_query_results_free(mdns_result_t *r);

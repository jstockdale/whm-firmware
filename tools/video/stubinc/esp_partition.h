/* video harness (rc6): the esp_partition surface main/http_svc.c's /fw uses */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_ota_ops.h"
typedef enum { ESP_PARTITION_MMAP_DATA, ESP_PARTITION_MMAP_INST }
    esp_partition_mmap_memory_t;
typedef uint32_t esp_partition_mmap_handle_t;
esp_err_t esp_partition_mmap(const esp_partition_t *p, size_t off, size_t size,
                             esp_partition_mmap_memory_t m, const void **out,
                             esp_partition_mmap_handle_t *h);

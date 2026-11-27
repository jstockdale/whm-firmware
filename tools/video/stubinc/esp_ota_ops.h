#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
typedef struct { uint32_t address, size; } esp_partition_t;
const esp_partition_t *esp_ota_get_running_partition(void);
esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n);
